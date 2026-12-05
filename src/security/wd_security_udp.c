#include "waydisplay/wd_config.h"
#include "wd_security_binding.h"
#include "wd_security_memory.h"
#include "wd_security_replay.h"
#include "wd_security_udp_internal.h"

#include <errno.h>
#include <openssl/crypto.h>
#include <stdlib.h>
#include <string.h>

struct wd_security_udp {
    const struct wd_security_keys*  parent;
    EVP_CIPHER_CTX*                 ctx;
    struct wd_security_udp_material material;
    struct wd_security_udp_usage    usage;
    struct wd_security_udp_metrics  metrics;
    struct wd_security_replay       replay;
    enum wd_security_udp_domain     domain;
    enum wd_security_direction      direction;
    enum wd_security_udp_operation  operation;
    uint32_t                        epoch;
    uint64_t                        installed_ms, last_ms;
    int                             failed;
};

static void le_write(uint8_t* out, uint64_t value, size_t size) {
    for (size_t i = 0; i < size; ++i)
    {
        out[i] = (uint8_t)value;
        value >>= 8;
    }
}
static uint64_t le_read(const uint8_t* in, size_t size) {
    uint64_t value = 0;
    for (size_t i = 0; i < size; ++i)
        value |= (uint64_t)in[i] << (8u * i);
    return value;
}
static int class_matches(enum wd_security_udp_class c, enum wd_security_udp_domain domain, enum wd_security_direction direction) {
    switch (c)
    {
    case WD_SECURITY_UDP_TILE:
    case WD_SECURITY_UDP_THROUGHPUT:
    case WD_SECURITY_UDP_MAIN_CHALLENGE:
        return domain == WD_SECURITY_UDP_DOMAIN_MAIN && direction == WD_SECURITY_DIRECTION_SERVER_TO_CLIENT;
    case WD_SECURITY_UDP_MAIN_RESPONSE:
        return domain == WD_SECURITY_UDP_DOMAIN_MAIN && direction == WD_SECURITY_DIRECTION_CLIENT_TO_SERVER;
    case WD_SECURITY_UDP_MTU:
    case WD_SECURITY_UDP_MTU_CHALLENGE:
        return domain == WD_SECURITY_UDP_DOMAIN_MTU && direction == WD_SECURITY_DIRECTION_SERVER_TO_CLIENT;
    case WD_SECURITY_UDP_MTU_RESPONSE:
        return domain == WD_SECURITY_UDP_DOMAIN_MTU && direction == WD_SECURITY_DIRECTION_CLIENT_TO_SERVER;
    default:
        return 0;
    }
}
static int class_size(enum wd_security_udp_class c, size_t size) {
    if (c >= WD_SECURITY_UDP_MAIN_CHALLENGE && c <= WD_SECURITY_UDP_MTU_RESPONSE)
        return size == WD_SECURITY_PATH_TOKEN_BYTES;
    return size > WD_UDP_TILE_HEADER_MIN_SIZE && size <= WD_SECURITY_UDP_PLAINTEXT_WIRE_MAX;
}
int wd_security_udp_peek(const void* datagram, size_t size, struct wd_security_udp_packet* out) {
    if (!out)
        return -EINVAL;
    memset(out, 0, sizeof(*out));
    if (!datagram || size < WD_SECURITY_UDP_DATAGRAM_WIRE_MIN || size > WD_SECURITY_UDP_DATAGRAM_WIRE_MAX)
        return -EPROTO;
    struct wd_security_udp_header_wire h;
    memcpy(&h, datagram, sizeof(h));
    const uint64_t number = le_read(h.packet_number_le, sizeof(h.packet_number_le));
    if (le_read(h.magic, sizeof(h.magic)) != WD_SECURITY_UDP_MAGIC || h.version != WD_SECURITY_PROTOCOL_VERSION ||
        h.packet_class < WD_SECURITY_UDP_TILE || h.packet_class > WD_SECURITY_UDP_MTU_RESPONSE ||
        number >= WD_SECURITY_UDP_PACKET_NUMBER_LIMIT)
        return -EPROTO;
    out->packet_class = (enum wd_security_udp_class)h.packet_class;
    out->epoch        = (uint32_t)le_read(h.epoch_le, sizeof(h.epoch_le));
    out->number       = number;
    return 0;
}
static uint64_t blocks(size_t size) {
    /* AAD header is one block, then padded ciphertext and the length block. */
    return 2u + ((uint64_t)size + 15u) / 16u;
}
int wd_security_udp_usage_fits(const struct wd_security_udp_usage* u, size_t size) {
    if (!u || !size || size > WD_SECURITY_UDP_PLAINTEXT_WIRE_MAX)
        return 0;
    return size <= WD_SECURITY_UDP_REKEY_HARD_BYTES && blocks(size) <= WD_SECURITY_UDP_REKEY_HARD_BLOCKS &&
           u->invocations < WD_SECURITY_UDP_REKEY_HARD_PACKETS && u->bytes <= WD_SECURITY_UDP_REKEY_HARD_BYTES - size &&
           u->blocks <= WD_SECURITY_UDP_REKEY_HARD_BLOCKS - blocks(size) && u->failed_opens < WD_SECURITY_UDP_REKEY_MAX_FAILED_OPENS;
}
static int live(const struct wd_security_udp* u) {
    return u && (!u->parent || wd_security_keys_live(u->parent));
}
static int expired(const struct wd_security_udp* u, uint64_t now) {
    return now < u->last_ms || now - u->installed_ms >= (uint64_t)WD_SECURITY_UDP_REKEY_HARD_AGE_SECONDS * 1000u;
}
enum wd_security_udp_budget_state wd_security_udp_budget(const struct wd_security_udp* u, uint64_t now) {
    if (!live(u) || u->failed || expired(u, now) || !wd_security_udp_usage_fits(&u->usage, 1))
        return WD_SECURITY_UDP_BUDGET_HARD;
    if (u->usage.invocations >= WD_SECURITY_UDP_REKEY_SOFT_PACKETS || u->usage.bytes >= WD_SECURITY_UDP_REKEY_SOFT_BYTES ||
        u->usage.blocks >= WD_SECURITY_UDP_REKEY_SOFT_BLOCKS ||
        now - u->installed_ms >= (uint64_t)WD_SECURITY_UDP_REKEY_SOFT_AGE_SECONDS * 1000u)
        return WD_SECURITY_UDP_BUDGET_SOFT;
    return WD_SECURITY_UDP_BUDGET_OK;
}
void wd_security_udp_get_usage(const struct wd_security_udp* u, struct wd_security_udp_usage* out) {
    if (out)
        *out = u ? u->usage : (struct wd_security_udp_usage){0};
}
static int reserve(struct wd_security_udp* u, size_t size, uint64_t now) {
    if (!live(u))
        return -EACCES;
    if (u->failed)
        return -EIO;
    if (expired(u, now))
    {
        u->failed = 1;
        ++u->metrics.budget_drops;
        return -EKEYEXPIRED;
    }
    u->last_ms = now;
    if (!wd_security_udp_usage_fits(&u->usage, size))
    {
        ++u->metrics.budget_drops;
        return -EKEYEXPIRED;
    }
    ++u->usage.invocations;
    u->usage.bytes += size;
    u->usage.blocks += blocks(size);
    return 0;
}
int wd_security_udp_epoch_new(struct wd_security_udp** out, const struct wd_security_backend* backend,
                              const struct wd_security_keys* parent, const struct wd_security_udp_material* material,
                              enum wd_security_udp_domain domain, enum wd_security_direction direction,
                              enum wd_security_udp_operation operation, uint32_t epoch, uint64_t now) {
    if (!out)
        return -EINVAL;
    *out = NULL;
    if (!backend || !material || (domain != WD_SECURITY_UDP_DOMAIN_MAIN && domain != WD_SECURITY_UDP_DOMAIN_MTU) ||
        (direction != WD_SECURITY_DIRECTION_SERVER_TO_CLIENT && direction != WD_SECURITY_DIRECTION_CLIENT_TO_SERVER) ||
        (operation != WD_SECURITY_UDP_SEAL && operation != WD_SECURITY_UDP_OPEN))
        return -EINVAL;
    if (parent && !wd_security_keys_live(parent))
        return -EACCES;
    struct wd_security_udp* u = wd_security_secret_alloc(sizeof(*u));
    if (!u)
        return -ENOMEM;
    if (operation == WD_SECURITY_UDP_OPEN)
    {
        const int rc = wd_security_replay_init(&u->replay, WD_SECURITY_REPLAY_DEFAULT_PACKETS);
        if (rc)
        {
            wd_security_udp_destroy(u);
            return rc;
        }
    }
    u->ctx = EVP_CIPHER_CTX_new();
    if (!u->ctx)
    {
        wd_security_udp_destroy(u);
        return -ENOMEM;
    }
    /* Load the key once; the packet loop only changes the IV. No explicit
     * application allocation or context reset per packet. */
    int ok = operation == WD_SECURITY_UDP_SEAL ? EVP_EncryptInit_ex2(u->ctx, backend->aes256_gcm, material->key, material->iv, NULL)
                                               : EVP_DecryptInit_ex2(u->ctx, backend->aes256_gcm, material->key, material->iv, NULL);
    if (ok != 1)
    {
        wd_security_udp_destroy(u);
        return -EIO;
    }
    u->parent = parent;
    memcpy(u->material.iv, material->iv, sizeof(u->material.iv));
    u->domain       = domain;
    u->direction    = direction;
    u->operation    = operation;
    u->epoch        = epoch;
    u->installed_ms = u->last_ms = now;
    *out                         = u;
    return 0;
}
void wd_security_udp_destroy(struct wd_security_udp* u) {
    if (!u)
        return;
    wd_security_replay_destroy(&u->replay);
    EVP_CIPHER_CTX_free(u->ctx);
    wd_security_secret_free(u, sizeof(*u));
}
/* Valid buffers cannot wrap uintptr_t. Check overlaps without relational
 * comparisons between unrelated C objects. Exact payload alias is permitted. */
static int overlaps(const void* a, size_t an, const void* b, size_t bn) {
    const uintptr_t x = (uintptr_t)a, y = (uintptr_t)b;
    return x <= y ? y - x < an : x - y < bn;
}
int wd_security_udp_seal_parts(struct wd_security_udp* u, enum wd_security_udp_class c, const void* first, size_t first_size,
                               const void* second, size_t second_size, void* datagram, size_t capacity, size_t* written, uint64_t now) {
    if (!written)
        return -EINVAL;
    *written = 0;
    if (!u || !first || !first_size || (second_size && !second) || !datagram || u->operation != WD_SECURITY_UDP_SEAL)
        return -EINVAL;
    if (first_size > WD_SECURITY_UDP_PLAINTEXT_WIRE_MAX || second_size > WD_SECURITY_UDP_PLAINTEXT_WIRE_MAX - first_size)
        return -EPROTO;
    const size_t size = first_size + second_size;
    if (!class_matches(c, u->domain, u->direction))
        return -EACCES;
    if (!class_size(c, size))
        return -EPROTO;
    const size_t total = size + WD_SECURITY_UDP_OVERHEAD_BYTES;
    if (capacity < total)
        return -ENOSPC;
    uint8_t* wire = datagram;
    uint8_t* body = wire + WD_SECURITY_UDP_HEADER_WIRE_SIZE;
    if ((first != body && overlaps(first, first_size, wire, total)) ||
        (second_size && second != body + first_size && overlaps(second, second_size, wire, total)))
        return -EINVAL;
    const uint64_t number = u->usage.invocations;
    int            rc     = reserve(u, size, now);
    if (rc)
        return rc;
    struct wd_security_udp_header_wire h = {.version = WD_SECURITY_PROTOCOL_VERSION, .packet_class = (uint8_t)c};
    le_write(h.magic, WD_SECURITY_UDP_MAGIC, sizeof(h.magic));
    le_write(h.epoch_le, u->epoch, sizeof(h.epoch_le));
    le_write(h.packet_number_le, number, sizeof(h.packet_number_le));
    memcpy(wire, &h, sizeof(h));
    unsigned char nonce[WD_SECURITY_UDP_NONCE_BYTES], tail[EVP_MAX_BLOCK_LENGTH];
    wd_security_kdf_nonce(&u->material, number, nonce);
    int       n = 0, final = 0;
    const int ok =
        EVP_EncryptInit_ex2(u->ctx, NULL, NULL, nonce, NULL) == 1 && EVP_EncryptUpdate(u->ctx, NULL, &n, wire, (int)sizeof(h)) == 1 &&
        EVP_EncryptUpdate(u->ctx, body, &n, first, (int)first_size) == 1 && n == (int)first_size &&
        (!second_size || (EVP_EncryptUpdate(u->ctx, body + first_size, &n, second, (int)second_size) == 1 && n == (int)second_size)) &&
        EVP_EncryptFinal_ex(u->ctx, tail, &final) == 1 && final == 0 &&
        EVP_CIPHER_CTX_ctrl(u->ctx, EVP_CTRL_AEAD_GET_TAG, WD_SECURITY_UDP_TAG_BYTES, body + size) == 1;
    OPENSSL_cleanse(tail, sizeof(tail));
    OPENSSL_cleanse(nonce, sizeof(nonce));
    if (!ok)
    {
        u->failed = 1;
        ++u->metrics.crypto_errors;
        OPENSSL_cleanse(wire, total);
        return -EIO;
    }
    ++u->metrics.packets;
    u->metrics.plaintext_bytes += size;
    u->metrics.wire_bytes += total;
    *written = total;
    return 0;
}
int wd_security_udp_seal(struct wd_security_udp* u, enum wd_security_udp_class c, const void* plaintext, size_t size, void* datagram,
                         size_t capacity, size_t* written, uint64_t now) {
    return wd_security_udp_seal_parts(u, c, plaintext, size, NULL, 0, datagram, capacity, written, now);
}
size_t wd_security_udp_replay_capacity(const struct wd_security_udp* u) {
    return u ? u->replay.packets : 0;
}
int wd_security_udp_replay_grow(struct wd_security_udp* u, uint64_t peak_packets_per_second) {
    if (!u || u->operation != WD_SECURITY_UDP_OPEN)
        return -EINVAL;
    if (!live(u))
        return -EACCES;
    const size_t target = wd_security_replay_size(peak_packets_per_second);
    return target > u->replay.packets ? wd_security_replay_grow(&u->replay, target) : 0;
}
int wd_security_udp_open(struct wd_security_udp* u, unsigned int allowed_classes, const void* datagram, size_t size, void* plaintext,
                         size_t capacity, size_t* written, struct wd_security_udp_packet* packet, uint64_t now) {
    if (!written || !packet)
        return -EINVAL;
    *written = 0;
    memset(packet, 0, sizeof(*packet));
    if (!u || !plaintext || u->operation != WD_SECURITY_UDP_OPEN)
        return -EINVAL;
    struct wd_security_udp_packet p;
    int                           rc = wd_security_udp_peek(datagram, size, &p);
    if (rc)
    {
        ++u->metrics.invalid_drops;
        return rc;
    }
    if (p.epoch != u->epoch || !class_matches(p.packet_class, u->domain, u->direction) ||
        !(allowed_classes & WD_SECURITY_UDP_CLASS_MASK(p.packet_class)))
    {
        ++u->metrics.invalid_drops;
        return -EACCES;
    }
    const uint8_t* wire   = datagram;
    const uint8_t* body   = wire + WD_SECURITY_UDP_HEADER_WIRE_SIZE;
    const size_t   length = size - WD_SECURITY_UDP_OVERHEAD_BYTES;
    if (capacity < length)
        return -ENOSPC;
    if (plaintext != body && overlaps(plaintext, length, wire, size))
        return -EINVAL;
    if (!live(u))
        return -EACCES;
    if (u->failed)
        return -EIO;
    /* Untrusted metadata may reject, never advance the window. */
    rc = wd_security_replay_check(&u->replay, p.number);
    if (rc)
    {
        if (rc == -EALREADY)
            ++u->metrics.duplicate_drops;
        else if (rc == -ERANGE)
            ++u->metrics.too_old_drops;
        else
            ++u->metrics.invalid_drops;
        return rc;
    }
    rc = reserve(u, length, now);
    if (rc)
        return rc;
    unsigned char nonce[WD_SECURITY_UDP_NONCE_BYTES], tail[EVP_MAX_BLOCK_LENGTH], tag[WD_SECURITY_UDP_TAG_BYTES];
    memcpy(tag, body + length, sizeof(tag));
    wd_security_kdf_nonce(&u->material, p.number, nonce);
    int n = 0, final = 0;
    if (EVP_DecryptInit_ex2(u->ctx, NULL, NULL, nonce, NULL) != 1 ||
        EVP_DecryptUpdate(u->ctx, NULL, &n, wire, WD_SECURITY_UDP_HEADER_WIRE_SIZE) != 1 ||
        EVP_DecryptUpdate(u->ctx, plaintext, &n, body, (int)length) != 1 || n != (int)length ||
        EVP_CIPHER_CTX_ctrl(u->ctx, EVP_CTRL_AEAD_SET_TAG, WD_SECURITY_UDP_TAG_BYTES, tag) != 1)
    {
        u->failed = 1;
        rc        = -EIO;
    }
    else if (EVP_DecryptFinal_ex(u->ctx, tail, &final) != 1)
    {
        rc = -EBADMSG;
    }
    else if (final != 0)
    {
        u->failed = 1;
        rc        = -EIO;
    }
    else
    {
        /* Mark authenticated numbers even if inner validation later fails. */
        rc = wd_security_replay_commit(&u->replay, p.number);
        if (!rc && !class_size(p.packet_class, length))
            rc = -EPROTO;
    }
    OPENSSL_cleanse(nonce, sizeof(nonce));
    OPENSSL_cleanse(tail, sizeof(tail));
    OPENSSL_cleanse(tag, sizeof(tag));
    if (rc)
    {
        if (rc == -EBADMSG || rc == -EIO)
            ++u->usage.failed_opens;
        if (rc == -EBADMSG)
            ++u->metrics.bad_tags;
        else if (rc == -EIO)
            ++u->metrics.crypto_errors;
        else
            ++u->metrics.invalid_drops;
        OPENSSL_cleanse(plaintext, length);
        return rc;
    }
    ++u->metrics.packets;
    u->metrics.plaintext_bytes += length;
    u->metrics.wire_bytes += size;
    *packet  = p;
    *written = length;
    return 0;
}

uint64_t wd_security_udp_soft_deadline(const struct wd_security_udp* u) {
    if (!u)
        return 0;
    const uint64_t age = (uint64_t)WD_SECURITY_UDP_REKEY_SOFT_AGE_SECONDS * 1000u;
    return u->installed_ms > UINT64_MAX - age ? UINT64_MAX : u->installed_ms + age;
}
int wd_security_udp_replay_reserve(struct wd_security_udp* u, size_t packets) {
    if (!u || u->operation != WD_SECURITY_UDP_OPEN)
        return -EINVAL;
    if (!live(u))
        return -EACCES;
    return packets > u->replay.packets ? wd_security_replay_grow(&u->replay, packets) : 0;
}

void wd_security_udp_get_metrics(const struct wd_security_udp* u, struct wd_security_udp_metrics* out) {
    if (out)
        *out = u ? u->metrics : (struct wd_security_udp_metrics){0};
}
