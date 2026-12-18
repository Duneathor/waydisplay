#include "wd_security_auth.h"

#include "wd_security_memory.h"

#include <errno.h>
#include <openssl/crypto.h>
#include <openssl/rand.h>
#include <stdlib.h>
#include <string.h>

struct wd_security_auth {
    struct wd_security_tls*       tls;
    struct wd_security_auth_pool* pool;
    enum wd_security_auth_state   state;
    uint32_t                      peer;
    uint64_t                      deadline, ticket;
    int                           terminal_error, accepted, failure_queued, server;
    size_t                        used, target;
    unsigned char                 sid[WD_SECURITY_SID_BYTES];
    unsigned char                 frame[WD_SECURITY_TCP_HEADER_WIRE_SIZE + WD_SECURITY_TCP_PAYLOAD_WIRE_MAX];
};
static uint64_t deadline_after(uint64_t now, uint64_t duration) {
    return now > UINT64_MAX - duration ? UINT64_MAX : now + duration;
}
static void le_write(unsigned char* out, uint32_t value, size_t size) {
    for (size_t i = 0; i < size; ++i)
    {
        out[i] = (unsigned char)value;
        value >>= 8;
    }
}
static uint32_t le_read(const unsigned char* in, size_t size) {
    uint32_t value = 0;
    for (size_t i = 0; i < size; ++i)
        value |= (uint32_t)in[i] << (8u * i);
    return value;
}
static void clear_frame(struct wd_security_auth* a) {
    OPENSSL_cleanse(a->frame, sizeof(a->frame));
    a->used = a->target = 0;
}
static void frame_header(struct wd_security_auth* a, enum wd_security_message_type type, uint32_t size) {
    clear_frame(a);
    le_write(a->frame, WD_SECURITY_TCP_MAGIC, 4);
    le_write(a->frame + 4, WD_SECURITY_PROTOCOL_VERSION, 2);
    le_write(a->frame + 6, (uint32_t)type, 2);
    le_write(a->frame + 8, size, 4);
    a->target = WD_SECURITY_TCP_HEADER_WIRE_SIZE + size;
}
static void receive_frame(struct wd_security_auth* a, enum wd_security_auth_state state) {
    clear_frame(a);
    a->target = WD_SECURITY_TCP_HEADER_WIRE_SIZE;
    a->state  = state;
}
static int terminate(struct wd_security_auth* a, int error) {
#ifndef _WIN32
    if (a->ticket)
        wd_security_auth_pool_cancel(a->pool, a->ticket);
#endif
    a->ticket = 0;
    clear_frame(a);
    OPENSSL_cleanse(a->sid, sizeof(a->sid));
    a->state          = WD_SECURITY_AUTH_CLOSED;
    a->terminal_error = error;
    return error;
}
void wd_security_auth_close(struct wd_security_auth* a) {
    if (a)
    {
        a->failure_queued = 0;
        (void)terminate(a, -ECANCELED);
        a->tls = NULL;
    }
}
void wd_security_auth_destroy(struct wd_security_auth* a) {
    if (!a)
        return;
    wd_security_auth_close(a);
    wd_security_secret_free(a, sizeof(*a));
}
static int create(struct wd_security_auth** out, struct wd_security_tls* tls, int server, uint64_t now) {
    if (!out)
        return -EINVAL;
    *out                       = NULL;
    struct wd_security_auth* a = wd_security_secret_alloc(sizeof(*a));
    if (!a)
        return -ENOMEM;
    int rc = wd_security_tls_claim_auth(tls, server);
    if (rc < 0)
    {
        wd_security_secret_free(a, sizeof(*a));
        return rc;
    }
    a->server   = !!server;
    a->tls      = tls;
    a->deadline = deadline_after(now, WD_SECURITY_AUTH_TIMEOUT_MS);
    *out        = a;
    return 0;
}
#ifndef _WIN32
int wd_security_auth_server_create(struct wd_security_auth** out, struct wd_security_tls* tls, struct wd_security_auth_pool* pool,
                                   uint32_t peer, uint64_t now) {
    if (!pool)
    {
        if (out)
            *out = NULL;
        return -EINVAL;
    }
    int rc = create(out, tls, 1, now);
    if (rc < 0)
        return rc;
    (*out)->pool = pool;
    (*out)->peer = peer;
    receive_frame(*out, WD_SECURITY_AUTH_WAIT_REQUEST);
    return 0;
}
#endif
int wd_security_auth_client_create(struct wd_security_auth** out, struct wd_security_tls* tls, const unsigned char* password, size_t length,
                                   uint64_t now) {
    if (!wd_security_password_valid(password, length))
    {
        if (out)
            *out = NULL;
        return -EINVAL;
    }
    int rc = create(out, tls, 0, now);
    if (rc < 0)
        return rc;
    struct wd_security_auth* a = *out;
    frame_header(a, WD_SECURITY_MSG_AUTH_REQUEST, (uint32_t)length + (uint32_t)sizeof(struct wd_security_auth_request_wire));
    le_write(a->frame + WD_SECURITY_TCP_HEADER_WIRE_SIZE, (uint32_t)length, 2);
    memcpy(a->frame + WD_SECURITY_TCP_HEADER_WIRE_SIZE + sizeof(struct wd_security_auth_request_wire), password, length);
    a->state = WD_SECURITY_AUTH_SEND_REQUEST;
    return 0;
}
/* Validate the header before reading any payload. There are exactly three
 * legal auth messages; no scanning or generic protocol dispatch here. */
static int read_frame(struct wd_security_auth* a) {
    ssize_t n = wd_security_tls_read(a->tls, a->frame + a->used, a->target - a->used);
    if (n <= 0)
        return n == 0 ? -EPIPE : (int)n;
    a->used += (size_t)n;
    if (a->used != a->target)
        return 0;
    if (a->target == WD_SECURITY_TCP_HEADER_WIRE_SIZE)
    {
        uint32_t type = le_read(a->frame + 6, 2), size = le_read(a->frame + 8, 4);
        if (le_read(a->frame, 4) != WD_SECURITY_TCP_MAGIC || le_read(a->frame + 4, 2) != WD_SECURITY_PROTOCOL_VERSION ||
            size > WD_SECURITY_TCP_PAYLOAD_WIRE_MAX)
            return -EPROTO;
        if (a->state == WD_SECURITY_AUTH_WAIT_REQUEST)
        {
            if (type != WD_SECURITY_MSG_AUTH_REQUEST || size <= sizeof(struct wd_security_auth_request_wire) ||
                size > sizeof(struct wd_security_auth_request_wire) + WD_SECURITY_PASSWORD_MAX_BYTES)
                return -EPROTO;
        }
        else if (!((type == WD_SECURITY_MSG_AUTH_OK && size == WD_SECURITY_SID_BYTES) || (type == WD_SECURITY_MSG_AUTH_FAIL && size == 0)))
            return -EPROTO;
        a->target += size;
        if (size)
            return 0;
    }
    return 1;
}
static int write_frame(struct wd_security_auth* a) {
    ssize_t n = wd_security_tls_write(a->tls, a->frame + a->used, a->target - a->used);
    if (n <= 0)
        return n == 0 ? -EPIPE : (int)n;
    a->used += (size_t)n;
    return a->used == a->target ? 1 : 0;
}
#ifndef _WIN32
static void prepare_result(struct wd_security_auth* a, int accepted) {
    a->accepted = accepted;
    frame_header(a, accepted ? WD_SECURITY_MSG_AUTH_OK : WD_SECURITY_MSG_AUTH_FAIL, accepted ? WD_SECURITY_SID_BYTES : 0);
    if (accepted)
        memcpy(a->frame + WD_SECURITY_TCP_HEADER_WIRE_SIZE, a->sid, sizeof(a->sid));
    a->state = WD_SECURITY_AUTH_SEND_RESULT;
}
#endif
static int authenticated(struct wd_security_auth* a, uint64_t now) {
    clear_frame(a);
    a->state    = WD_SECURITY_AUTH_AUTHENTICATED;
    a->deadline = deadline_after(now, WD_SECURITY_NEGOTIATION_TIMEOUT_MS);
    return 1;
}
int wd_security_auth_step(struct wd_security_auth* a, uint64_t now) {
    if (!a)
        return -EINVAL;
    if (a->state == WD_SECURITY_AUTH_CLOSED)
        return a->terminal_error;
    if (a->state == WD_SECURITY_AUTH_ACTIVE)
        return 1;
    if (now >= a->deadline)
        return terminate(a, -ETIMEDOUT);
    if (a->state == WD_SECURITY_AUTH_AUTHENTICATED || a->state == WD_SECURITY_AUTH_NEGOTIATING)
        return 1;
    int rc;
    /* Zero reports progress: the owner must service this again before
     * sleeping, including when SSL has buffered plaintext. */
    switch (a->state)
    {
    case WD_SECURITY_AUTH_SEND_REQUEST:
    case WD_SECURITY_AUTH_SEND_RESULT:
        rc = write_frame(a);
        if (rc == -EAGAIN || rc == 0)
            return rc;
        if (rc < 0)
            return terminate(a, rc);
        if (a->state == WD_SECURITY_AUTH_SEND_REQUEST)
        {
            receive_frame(a, WD_SECURITY_AUTH_WAIT_RESULT);
            return 0;
        }
        if (a->accepted)
            return authenticated(a, now);
        a->failure_queued = 1;
        return terminate(a, -EACCES);
    case WD_SECURITY_AUTH_WAIT_REQUEST:
    case WD_SECURITY_AUTH_WAIT_RESULT:
        rc = read_frame(a);
        if (rc == -EAGAIN || rc == 0)
            return rc;
        if (rc < 0)
            return terminate(a, rc);
        if (a->state == WD_SECURITY_AUTH_WAIT_RESULT)
        {
            if (le_read(a->frame + 6, 2) == WD_SECURITY_MSG_AUTH_FAIL)
                return terminate(a, -EACCES);
            memcpy(a->sid, a->frame + WD_SECURITY_TCP_HEADER_WIRE_SIZE, sizeof(a->sid));
            return authenticated(a, now);
        }
#ifndef _WIN32
        {
            size_t               length   = le_read(a->frame + WD_SECURITY_TCP_HEADER_WIRE_SIZE, 2);
            const unsigned char* password = a->frame + WD_SECURITY_TCP_HEADER_WIRE_SIZE + sizeof(struct wd_security_auth_request_wire);
            if (length != a->target - WD_SECURITY_TCP_HEADER_WIRE_SIZE - sizeof(struct wd_security_auth_request_wire) ||
                !wd_security_password_valid(password, length))
                return terminate(a, -EPROTO);
            rc = wd_security_auth_pool_submit(a->pool, a->peer, now, password, length, &a->ticket);
            clear_frame(a);
            if (rc < 0)
                prepare_result(a, 0); /* indistinguishable failure frame */
            else
                a->state = WD_SECURITY_AUTH_VERIFYING;
            return 0;
        }
    case WD_SECURITY_AUTH_VERIFYING: {
        enum wd_security_password_result result;
        rc = wd_security_auth_pool_take(a->pool, a->ticket, &result);
        if (!rc)
            return -EAGAIN;
        if (rc < 0)
            return terminate(a, rc);
        a->ticket    = 0;
        int accepted = result == WD_SECURITY_PASSWORD_MATCH && RAND_bytes(a->sid, (int)sizeof(a->sid)) == 1;
        prepare_result(a, accepted);
        return 0;
    }
#endif
    default:
        return terminate(a, -EPROTO);
    }
}
enum wd_security_auth_state wd_security_auth_state(const struct wd_security_auth* a) {
    return a ? a->state : WD_SECURITY_AUTH_CLOSED;
}
uint64_t wd_security_auth_deadline(const struct wd_security_auth* a) {
    return a && (a->failure_queued || (a->state != WD_SECURITY_AUTH_CLOSED && a->state != WD_SECURITY_AUTH_ACTIVE)) ? a->deadline : 0;
}
int wd_security_auth_failure_queued(const struct wd_security_auth* a) {
    return a && a->failure_queued;
}
int wd_security_auth_sid(const struct wd_security_auth* a, unsigned char sid[WD_SECURITY_SID_BYTES]) {
    if (!sid)
        return -EINVAL;
    if (!a || wd_security_tls_channel(a->tls) != WD_SECURITY_CHANNEL_CONTROL ||
        (a->state != WD_SECURITY_AUTH_AUTHENTICATED && a->state != WD_SECURITY_AUTH_NEGOTIATING && a->state != WD_SECURITY_AUTH_ACTIVE))
    {
        OPENSSL_cleanse(sid, WD_SECURITY_SID_BYTES);
        return -EACCES;
    }
    memcpy(sid, a->sid, WD_SECURITY_SID_BYTES);
    return 0;
}
int wd_security_auth_export_root(struct wd_security_auth* a, unsigned char root[WD_SECURITY_SHA384_BYTES], int* server) {
    if (!root)
        return -EINVAL;
    OPENSSL_cleanse(root, WD_SECURITY_SHA384_BYTES);
    if (!server)
        return -EINVAL;
    *server = 0;
    if (!a || a->state != WD_SECURITY_AUTH_AUTHENTICATED)
        return -EACCES;
    int rc = wd_security_tls_export_root(a->tls, a->sid, root);
    if (!rc)
        *server = a->server;
    return rc;
}
int wd_security_auth_begin_negotiation(struct wd_security_auth* a, uint64_t now) {
    if (!a || a->state != WD_SECURITY_AUTH_AUTHENTICATED)
        return -EACCES;
    if (now >= a->deadline)
        return terminate(a, -ETIMEDOUT);
    a->state = WD_SECURITY_AUTH_NEGOTIATING;
    return 0;
}
int wd_security_auth_mark_active(struct wd_security_auth* a, uint64_t now) {
    if (!a || a->state != WD_SECURITY_AUTH_NEGOTIATING)
        return -EACCES;
    if (now >= a->deadline)
        return terminate(a, -ETIMEDOUT);
    a->state = WD_SECURITY_AUTH_ACTIVE;
    return 0;
}
