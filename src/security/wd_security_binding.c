#include "wd_security_binding.h"

#include "wd_security_memory.h"
#include "wd_security_udp_internal.h"

#include <errno.h>
#include <openssl/crypto.h>
#include <stdlib.h>
#include <string.h>

struct wd_security_keys {
    const struct wd_security_backend* backend;
    struct wd_security_auth*          auth;
    unsigned char                     sid[WD_SECURITY_SID_BYTES];
    unsigned char                     root[WD_SECURITY_SHA384_BYTES];
    unsigned char                     binding_key[WD_SECURITY_SHA384_BYTES];
    uint64_t                          issued[WD_SECURITY_CHANNEL_AUDIO + 1u];
    uint64_t                          committed[WD_SECURITY_CHANNEL_AUDIO + 1u];
    uint64_t                          policy_generation[WD_SECURITY_CHANNEL_AUDIO + 1u];
    unsigned int                      allowed, udp_claimed;
    uint32_t                          udp_epoch[4];
    int                               server, closed;
};
enum binding_state { SEND_REQUEST, WAIT_REQUEST, WAIT_OK, VERIFIED, SEND_OK, COMPLETE, CLOSED };
struct wd_security_binding {
    struct wd_security_keys*       keys;
    struct wd_security_tls*        tls;
    enum wd_security_channel_class channel;
    enum binding_state             state;
    uint64_t                       instance, deadline, policy_generation;
    size_t                         used, target;
    int                            error;
    unsigned char                  frame[WD_SECURITY_TCP_HEADER_WIRE_SIZE + sizeof(struct wd_security_bind_request_wire)];
};
static int auxiliary(enum wd_security_channel_class channel) {
    return channel >= WD_SECURITY_CHANNEL_INPUT && channel <= WD_SECURITY_CHANNEL_AUDIO;
}
static int live(const struct wd_security_keys* keys) {
    unsigned char sid[WD_SECURITY_SID_BYTES];
    return keys && !keys->closed && !wd_security_auth_sid(keys->auth, sid) && CRYPTO_memcmp(sid, keys->sid, sizeof(sid)) == 0;
}
int wd_security_keys_live(const struct wd_security_keys* keys) {
    return live(keys);
}
int wd_security_keys_active(const struct wd_security_keys* keys) {
    return live(keys) && wd_security_auth_state(keys->auth) == WD_SECURITY_AUTH_ACTIVE;
}
static int allowed(const struct wd_security_keys* keys, enum wd_security_channel_class channel) {
    return live(keys) && auxiliary(channel) && (keys->allowed & (1u << (unsigned int)channel));
}
int wd_security_keys_create(struct wd_security_keys** out, const struct wd_security_backend* backend, struct wd_security_auth* auth) {
    if (!out)
        return -EINVAL;
    *out = NULL;
    if (!backend)
        return -EINVAL;
    struct wd_security_keys* keys = wd_security_secret_alloc(sizeof(*keys));
    if (!keys)
        return -ENOMEM;
    keys->backend = backend;
    keys->auth    = auth;
    int rc        = wd_security_auth_sid(auth, keys->sid);
    if (!rc)
        rc = wd_security_auth_export_root(auth, keys->root, &keys->server);
    if (!rc)
        rc = wd_security_kdf_binding(backend, keys->root, keys->sid, keys->binding_key);
    if (rc)
    {
        wd_security_keys_destroy(keys);
        return rc;
    }
    *out = keys;
    return 0;
}
void wd_security_keys_close(struct wd_security_keys* keys) {
    if (!keys)
        return;
    OPENSSL_cleanse(keys->root, sizeof(keys->root));
    OPENSSL_cleanse(keys->binding_key, sizeof(keys->binding_key));
    keys->allowed = 0;
    keys->closed  = 1;
}
void wd_security_keys_destroy(struct wd_security_keys* keys) {
    if (!keys)
        return;
    wd_security_secret_free(keys, sizeof(*keys));
}
int wd_security_keys_allow(struct wd_security_keys* keys, enum wd_security_channel_class channel, int enable) {
    if (!auxiliary(channel))
        return -EINVAL;
    if (!live(keys))
        return -EACCES;
    const unsigned int mask = 1u << (unsigned int)channel;
    if (!!(keys->allowed & mask) == !!enable)
        return 0;
    if (keys->policy_generation[channel] == UINT64_MAX)
    {
        wd_security_keys_close(keys);
        return -EOVERFLOW;
    }
    ++keys->policy_generation[channel];
    if (enable)
        keys->allowed |= mask;
    else
        keys->allowed &= ~mask;
    return 0;
}
int wd_security_keys_udp(const struct wd_security_keys* keys, enum wd_security_udp_domain domain, enum wd_security_direction direction,
                         uint32_t epoch, struct wd_security_udp_material* out) {
    if (!out)
        return -EINVAL;
    if (!live(keys))
    {
        wd_security_udp_material_clear(out);
        return -EACCES;
    }
    return wd_security_kdf_udp(keys->backend, keys->root, keys->sid, domain, direction, epoch, out);
}
/* This owner is serialized with authorization and all packet operations.
 * A retired initial tuple stays claimed until the session itself is destroyed. */
int wd_security_udp_install(struct wd_security_udp** out, struct wd_security_keys* keys, enum wd_security_udp_domain domain,
                            enum wd_security_udp_operation operation, uint32_t epoch, uint64_t now) {
    if (!out)
        return -EINVAL;
    *out = NULL;
    if ((domain != WD_SECURITY_UDP_DOMAIN_MAIN && domain != WD_SECURITY_UDP_DOMAIN_MTU) ||
        (operation != WD_SECURITY_UDP_SEAL && operation != WD_SECURITY_UDP_OPEN))
        return -EINVAL;
    if (!live(keys))
        return -EACCES;
    const enum wd_security_direction direction = (keys->server == (operation == WD_SECURITY_UDP_SEAL))
                                                     ? WD_SECURITY_DIRECTION_SERVER_TO_CLIENT
                                                     : WD_SECURITY_DIRECTION_CLIENT_TO_SERVER;
    const unsigned int               index     = 2u * ((unsigned int)domain - 1u) + (unsigned int)operation;
    const unsigned int               bit       = 1u << index;
    if (keys->udp_claimed & bit)
    {
        if (keys->udp_epoch[index] == UINT32_MAX || epoch != keys->udp_epoch[index] + 1u)
            return -EALREADY;
    }
    else if (epoch)
        return -EINVAL;
    /* Burn the claim before construction. A failed installation requires a
     * new authenticated session, never a retry of the same key tuple. */
    keys->udp_claimed |= bit;
    keys->udp_epoch[index] = epoch;
    struct wd_security_udp_material material;
    int                             rc = wd_security_keys_udp(keys, domain, direction, epoch, &material);
    if (!rc)
        rc = wd_security_udp_epoch_new(out, keys->backend, keys, &material, domain, direction, operation, epoch, now);
    wd_security_udp_material_clear(&material);
    if (rc)
        wd_security_keys_close(keys);
    return rc;
}
int wd_security_udp_create(struct wd_security_udp** out, struct wd_security_keys* keys, enum wd_security_udp_domain domain,
                           enum wd_security_udp_operation operation, uint64_t now) {
    return wd_security_udp_install(out, keys, domain, operation, 0, now);
}
static void le_write(unsigned char* out, uint64_t value, size_t length) {
    for (size_t i = 0; i < length; ++i)
    {
        out[i] = (unsigned char)value;
        value >>= 8;
    }
}
static uint64_t le_read(const unsigned char* in, size_t length) {
    uint64_t value = 0;
    for (size_t i = 0; i < length; ++i)
        value |= (uint64_t)in[i] << (8u * i);
    return value;
}
static void clear_frame(struct wd_security_binding* b) {
    OPENSSL_cleanse(b->frame, sizeof(b->frame));
    b->used = b->target = 0;
}
static int terminate(struct wd_security_binding* b, int error) {
    clear_frame(b);
    b->state = CLOSED;
    b->error = error;
    return error;
}
static void header(struct wd_security_binding* b, enum wd_security_message_type type, size_t size) {
    clear_frame(b);
    le_write(b->frame, WD_SECURITY_TCP_MAGIC, 4);
    le_write(b->frame + 4, WD_SECURITY_PROTOCOL_VERSION, 2);
    le_write(b->frame + 6, (uint64_t)type, 2);
    le_write(b->frame + 8, size, 4);
    b->target = WD_SECURITY_TCP_HEADER_WIRE_SIZE + size;
}
static void tuple(const struct wd_security_binding* b, struct wd_security_bind_ok_wire* wire) {
    memcpy(wire->sid, b->keys->sid, sizeof(wire->sid));
    wire->channel_class = (unsigned char)b->channel;
    le_write(wire->instance_le, b->instance, sizeof(wire->instance_le));
}
static int proof(struct wd_security_binding* b, const struct wd_security_bind_ok_wire* wire, unsigned char out[WD_SECURITY_SHA384_BYTES]) {
    unsigned char aux[WD_SECURITY_SHA384_BYTES];
    int           rc = wd_security_tls_export_aux(b->tls, wire, aux);
    if (!rc)
        rc = wd_security_kdf_proof(b->keys->backend, b->keys->binding_key, wire, aux, out);
    OPENSSL_cleanse(aux, sizeof(aux));
    if (rc)
        OPENSSL_cleanse(out, WD_SECURITY_SHA384_BYTES);
    return rc;
}
int wd_security_binding_create(struct wd_security_binding** out, struct wd_security_keys* keys, struct wd_security_tls* tls, uint64_t now) {
    if (!out)
        return -EINVAL;
    *out                                   = NULL;
    enum wd_security_channel_class channel = wd_security_tls_channel(tls);
    if (!allowed(keys, channel))
        return -EACCES;
    struct wd_security_binding* b = wd_security_secret_alloc(sizeof(*b));
    if (!b)
        return -ENOMEM;
    b->keys              = keys;
    b->tls               = tls;
    b->channel           = channel;
    b->policy_generation = keys->policy_generation[channel];
    b->deadline          = now > UINT64_MAX - WD_SECURITY_BIND_TIMEOUT_MS ? UINT64_MAX : now + WD_SECURITY_BIND_TIMEOUT_MS;
    int rc               = wd_security_tls_claim_binding(tls, keys->server);
    if (rc)
        goto fail;
    if (keys->server)
    {
        b->state  = WAIT_REQUEST;
        b->target = WD_SECURITY_TCP_HEADER_WIRE_SIZE;
    }
    else
    {
        if (keys->issued[channel] == UINT64_MAX)
        {
            rc = -EOVERFLOW;
            goto fail;
        }
        b->instance = ++keys->issued[channel];
        struct wd_security_bind_request_wire request;
        tuple(b, &request.binding);
        rc = proof(b, &request.binding, request.proof);
        if (!rc)
        {
            header(b, WD_SECURITY_MSG_BIND_REQUEST, sizeof(request));
            memcpy(b->frame + WD_SECURITY_TCP_HEADER_WIRE_SIZE, &request, sizeof(request));
        }
        OPENSSL_cleanse(&request, sizeof(request));
        if (rc)
            goto fail;
        b->state = SEND_REQUEST;
    }
    *out = b;
    return 0;
fail:
    wd_security_binding_destroy(b);
    return rc;
}
void wd_security_binding_destroy(struct wd_security_binding* b) {
    if (!b)
        return;
    wd_security_secret_free(b, sizeof(*b));
}
uint64_t wd_security_binding_deadline(const struct wd_security_binding* b) {
    return b && b->state != COMPLETE && b->state != CLOSED ? b->deadline : 0;
}
uint64_t wd_security_binding_instance(const struct wd_security_binding* b) {
    return b ? b->instance : 0;
}
static int eligible(const struct wd_security_binding* b) {
    return allowed(b->keys, b->channel) && wd_security_tls_channel(b->tls) == b->channel &&
           b->policy_generation == b->keys->policy_generation[b->channel];
}
int wd_security_binding_current(const struct wd_security_binding* b) {
    return b && b->state == COMPLETE && eligible(b) && b->keys->committed[b->channel] == b->instance;
}
static int read_frame(struct wd_security_binding* b) {
    ssize_t n = wd_security_tls_read(b->tls, b->frame + b->used, b->target - b->used);
    if (n <= 0)
        return n == 0 ? -EPIPE : (int)n;
    b->used += (size_t)n;
    if (b->used != b->target)
        return 0;
    if (b->target == WD_SECURITY_TCP_HEADER_WIRE_SIZE)
    {
        const size_t size =
            b->state == WAIT_REQUEST ? sizeof(struct wd_security_bind_request_wire) : sizeof(struct wd_security_bind_ok_wire);
        const enum wd_security_message_type type = b->state == WAIT_REQUEST ? WD_SECURITY_MSG_BIND_REQUEST : WD_SECURITY_MSG_BIND_OK;
        if (le_read(b->frame, 4) != WD_SECURITY_TCP_MAGIC || le_read(b->frame + 4, 2) != WD_SECURITY_PROTOCOL_VERSION ||
            le_read(b->frame + 6, 2) != (uint64_t)type || le_read(b->frame + 8, 4) != size)
            return -EPROTO;
        b->target += size;
        return 0;
    }
    return 1;
}
static int verify_request(struct wd_security_binding* b) {
    struct wd_security_bind_request_wire request;
    memcpy(&request, b->frame + WD_SECURITY_TCP_HEADER_WIRE_SIZE, sizeof(request));
    uint64_t instance = le_read(request.binding.instance_le, sizeof(request.binding.instance_le));
    int      rc       = -EACCES;
    if (request.binding.channel_class == (unsigned int)b->channel &&
        CRYPTO_memcmp(request.binding.sid, b->keys->sid, sizeof(request.binding.sid)) == 0 && instance > b->keys->committed[b->channel])
    {
        unsigned char expected[WD_SECURITY_SHA384_BYTES];
        rc = proof(b, &request.binding, expected);
        if (!rc && CRYPTO_memcmp(request.proof, expected, sizeof(expected)))
            rc = -EACCES;
        OPENSSL_cleanse(expected, sizeof(expected));
        if (!rc)
            b->instance = instance;
    }
    OPENSSL_cleanse(&request, sizeof(request));
    return rc;
}
int wd_security_binding_step(struct wd_security_binding* b, uint64_t now) {
    if (!b)
        return -EINVAL;
    if (b->state == CLOSED)
        return b->error;
    if (!eligible(b))
        return terminate(b, -EACCES);
    if (b->state == COMPLETE)
        return wd_security_binding_current(b) ? 1 : terminate(b, -ESTALE);
    if (now >= b->deadline)
        return terminate(b, -ETIMEDOUT);
    if (b->state == VERIFIED)
        return 2;
    if (b->state == SEND_REQUEST || b->state == SEND_OK)
    {
        if (b->state == SEND_OK && b->keys->committed[b->channel] != b->instance)
            return terminate(b, -ESTALE);
        ssize_t n = wd_security_tls_write(b->tls, b->frame + b->used, b->target - b->used);
        if (n == -EAGAIN)
            return -EAGAIN;
        if (n <= 0)
            return terminate(b, n == 0 ? -EPIPE : (int)n);
        b->used += (size_t)n;
        if (b->used != b->target)
            return 0;
        clear_frame(b);
        if (b->state == SEND_OK)
        {
            b->state = COMPLETE;
            return 1;
        }
        b->state  = WAIT_OK;
        b->target = WD_SECURITY_TCP_HEADER_WIRE_SIZE;
        return 0;
    }
    int rc = read_frame(b);
    if (rc == -EAGAIN || rc == 0)
        return rc;
    if (rc < 0)
        return terminate(b, rc);
    if (b->state == WAIT_REQUEST)
        rc = verify_request(b);
    else
    {
        struct wd_security_bind_ok_wire expected;
        tuple(b, &expected);
        rc = CRYPTO_memcmp(&expected, b->frame + WD_SECURITY_TCP_HEADER_WIRE_SIZE, sizeof(expected)) ? -EACCES : 0;
    }
    if (rc)
        return terminate(b, rc);
    clear_frame(b);
    b->state = VERIFIED;
    return 2;
}
int wd_security_binding_commit(struct wd_security_binding* b, uint64_t now) {
    if (!b || b->state != VERIFIED)
        return -EINVAL;
    if (now >= b->deadline)
        return terminate(b, -ETIMEDOUT);
    if (!eligible(b))
        return terminate(b, -EACCES);
    if (b->instance <= b->keys->committed[b->channel])
        return terminate(b, -ESTALE);
    b->keys->committed[b->channel] = b->instance;
    if (b->keys->server)
    {
        struct wd_security_bind_ok_wire wire;
        tuple(b, &wire);
        header(b, WD_SECURITY_MSG_BIND_OK, sizeof(wire));
        memcpy(b->frame + WD_SECURITY_TCP_HEADER_WIRE_SIZE, &wire, sizeof(wire));
        b->state = SEND_OK;
    }
    else
        b->state = COMPLETE;
    return 0;
}
