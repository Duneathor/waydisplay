#define _GNU_SOURCE
#include "wd_security_credentials.h"

#include "wd_security_backend.h"
#ifndef _WIN32
#include "wd_security_storage.h"

#endif
#include <errno.h>
#include <fcntl.h>
#include <openssl/core_names.h>
#include <openssl/crypto.h>
#include <openssl/rand.h>
#include <stdio.h>
#include <string.h>
#ifndef _WIN32
#include <sys/file.h>
#include <unistd.h>

#endif
#define CREDENTIAL_FILE "credentials.conf"
#define PHC_PREFIX      "$argon2id$v=19$m="
/* Standard Base64, without padding, with a canonical tail. */
#define B64_PADDED(n)   (4u * (((n) + 2u) / 3u))
#define B64_UNPADDED(n) (((n) * 8u + 5u) / 6u)

static int invalid(void) {
    errno = EINVAL;
    return -1;
}

int wd_security_password_valid(const unsigned char* password, size_t length) {
    return password && length && length <= WD_SECURITY_PASSWORD_MAX_BYTES && !memchr(password, 0, length);
}

void wd_security_credential_clear(struct wd_security_credential* credential) {
    if (credential)
        OPENSSL_cleanse(credential, sizeof(*credential));
}

static int valid_cost(const struct wd_security_credential* c) {
    return c && c->lanes > 0 && c->lanes <= WD_SECURITY_ARGON2_MAX_LANES && c->iterations > 0 &&
           c->iterations <= WD_SECURITY_ARGON2_MAX_ITERATIONS && c->memory_kib >= 8u * c->lanes &&
           c->memory_kib <= WD_SECURITY_ARGON2_MAX_MEMORY_KIB;
}

#ifndef _WIN32
static int decimal(const unsigned char** cursor, const unsigned char* end, uint32_t* out) {
    const unsigned char* p = *cursor;
    if (p == end || *p < '1' || *p > '9')
        return -1;
    uint32_t n = 0;
    while (p < end && *p >= '0' && *p <= '9')
    {
        uint32_t digit = (uint32_t)(*p++ - '0');
        if (n > (UINT32_MAX - digit) / 10u)
            return -1;
        n = 10u * n + digit;
    }
    *cursor = p;
    *out    = n;
    return 0;
}

static int literal(const unsigned char** p, const unsigned char* end, const char* expected) {
    size_t length = strlen(expected);
    if ((size_t)(end - *p) < length || memcmp(*p, expected, length))
        return -1;
    *p += length;
    return 0;
}

static int decode(const unsigned char* text, size_t length, unsigned char* out, size_t bytes) {
    unsigned char padded[B64_PADDED(WD_SECURITY_ARGON2_HASH_BYTES) + 1u];
    unsigned char raw[3u * (B64_PADDED(WD_SECURITY_ARGON2_HASH_BYTES) / 4u)];
    unsigned char canonical[sizeof(padded)];
    int           rc = -1;
    if (bytes > WD_SECURITY_ARGON2_HASH_BYTES || length != B64_UNPADDED(bytes))
        goto done;
    for (size_t i = 0; i < length; ++i)
    {
        unsigned char c = text[i];
        if (!((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '+' || c == '/'))
            goto done;
    }
    size_t padded_len = B64_PADDED(bytes);
    memcpy(padded, text, length);
    memset(padded + length, '=', padded_len - length);
    if (EVP_DecodeBlock(raw, padded, (int)padded_len) != (int)(3u * (padded_len / 4u)))
        goto done;
    if (EVP_EncodeBlock(canonical, raw, (int)bytes) != (int)padded_len || memcmp(canonical, text, length))
        goto done;
    memcpy(out, raw, bytes);
    rc = 0;
done:
    OPENSSL_cleanse(padded, sizeof(padded));
    OPENSSL_cleanse(raw, sizeof(raw));
    OPENSSL_cleanse(canonical, sizeof(canonical));
    return rc;
}

int wd_security_credential_parse(const unsigned char* text, size_t length, struct wd_security_credential* out) {
    if (!out)
        return invalid();
    wd_security_credential_clear(out);
    if (!text || !length || length > WD_SECURITY_CREDENTIAL_MAX_FILE_BYTES)
        return invalid();
    const unsigned char* p   = text;
    const unsigned char* end = text + length;
    if (end[-1] == '\n')
        --end;
    struct wd_security_credential c  = {0};
    int                           rc = -1;
    if (literal(&p, end, PHC_PREFIX) < 0 || decimal(&p, end, &c.memory_kib) < 0 || literal(&p, end, ",t=") < 0 ||
        decimal(&p, end, &c.iterations) < 0 || literal(&p, end, ",p=") < 0 || decimal(&p, end, &c.lanes) < 0 || !valid_cost(&c) ||
        literal(&p, end, "$") < 0 || (size_t)(end - p) != B64_UNPADDED(sizeof(c.salt)) + 1u + B64_UNPADDED(sizeof(c.digest)))
        goto done;
    if (decode(p, B64_UNPADDED(sizeof(c.salt)), c.salt, sizeof(c.salt)) < 0)
        goto done;
    p += B64_UNPADDED(sizeof(c.salt));
    if (literal(&p, end, "$") < 0 || decode(p, (size_t)(end - p), c.digest, sizeof(c.digest)) < 0)
        goto done;
    *out = c;
    rc   = 0;
done:
    wd_security_credential_clear(&c);
    return rc == 0 ? 0 : invalid();
}

int wd_security_credential_load(int root, struct wd_security_credential* out) {
    if (!out)
        return invalid();
    wd_security_credential_clear(out);
    unsigned char text[WD_SECURITY_CREDENTIAL_MAX_FILE_BYTES];
    size_t        length;
    int           rc = wd_security_storage_read(root, CREDENTIAL_FILE, text, sizeof(text), &length);
    if (rc == 0)
        rc = wd_security_credential_parse(text, length, out);
    OPENSSL_cleanse(text, sizeof(text));
    return rc;
}

#endif
int wd_security_credential_derive(EVP_KDF* argon2id, const struct wd_security_credential* c,
                                  const unsigned char* password, size_t length, unsigned char* digest) {
    if (!argon2id || !digest || !valid_cost(c) || !wd_security_password_valid(password, length))
        return invalid();
    EVP_KDF_CTX* ctx = EVP_KDF_CTX_new(argon2id);
    if (!ctx)
    {
        errno = EIO;
        return -1;
    }
    uint32_t memory = c->memory_kib, iterations = c->iterations, lanes = c->lanes;
    /* Lanes affect the digest; threads do not. Keep one execution thread per
     * admitted job, with no process-global OpenSSL thread-pool mutation. */
    uint32_t   threads = 1, version = 0x13;
    OSSL_PARAM params[] = {OSSL_PARAM_construct_octet_string(OSSL_KDF_PARAM_PASSWORD, (void*)password, length),
                           OSSL_PARAM_construct_octet_string(OSSL_KDF_PARAM_SALT, (void*)c->salt, sizeof(c->salt)),
                           OSSL_PARAM_construct_uint32(OSSL_KDF_PARAM_ARGON2_MEMCOST, &memory),
                           OSSL_PARAM_construct_uint32(OSSL_KDF_PARAM_ITER, &iterations),
                           OSSL_PARAM_construct_uint32(OSSL_KDF_PARAM_ARGON2_LANES, &lanes),
                           OSSL_PARAM_construct_uint32(OSSL_KDF_PARAM_THREADS, &threads),
                           OSSL_PARAM_construct_uint32(OSSL_KDF_PARAM_ARGON2_VERSION, &version),
                           OSSL_PARAM_construct_end()};
    int        ok       = EVP_KDF_derive(ctx, digest, WD_SECURITY_ARGON2_HASH_BYTES, params);
    EVP_KDF_CTX_free(ctx);
    if (ok != 1)
    {
        errno = EIO;
        return -1;
    }
    return 0;
}

enum wd_security_password_result wd_security_credential_verify(const struct wd_security_backend*    backend,
                                                               const struct wd_security_credential* credential,
                                                               const unsigned char* password, size_t length) {
    unsigned char                    actual[WD_SECURITY_ARGON2_HASH_BYTES];
    enum wd_security_password_result result = WD_SECURITY_PASSWORD_ERROR;
    if (backend && wd_security_credential_derive(backend->argon2id, credential, password, length, actual) == 0)
    {
        result =
            CRYPTO_memcmp(actual, credential->digest, sizeof(actual)) == 0 ? WD_SECURITY_PASSWORD_MATCH : WD_SECURITY_PASSWORD_MISMATCH;
    }
    OPENSSL_cleanse(actual, sizeof(actual));
    return result;
}

#ifndef _WIN32
static int write_credential(int root, const struct wd_security_credential* c, int replace) {
    unsigned char salt[B64_PADDED(sizeof(c->salt)) + 1u];
    unsigned char digest[B64_PADDED(sizeof(c->digest)) + 1u];
    char          text[WD_SECURITY_CREDENTIAL_MAX_FILE_BYTES];
    int           rc = -1;
    if (EVP_EncodeBlock(salt, c->salt, (int)sizeof(c->salt)) != (int)B64_PADDED(sizeof(c->salt)) ||
        EVP_EncodeBlock(digest, c->digest, (int)sizeof(c->digest)) != (int)B64_PADDED(sizeof(c->digest)))
    {
        errno = EIO;
        goto done;
    }
    salt[B64_UNPADDED(sizeof(c->salt))]     = 0;
    digest[B64_UNPADDED(sizeof(c->digest))] = 0;
    int n = snprintf(text, sizeof(text), PHC_PREFIX "%u,t=%u,p=%u$%s$%s\n", (unsigned)c->memory_kib, (unsigned)c->iterations,
                     (unsigned)c->lanes, salt, digest);
    if (n < 0 || (size_t)n >= sizeof(text))
    {
        errno = EOVERFLOW;
        goto done;
    }
    rc = wd_security_storage_write(root, CREDENTIAL_FILE, text, (size_t)n, replace);
done:
    OPENSSL_cleanse(salt, sizeof(salt));
    OPENSSL_cleanse(digest, sizeof(digest));
    OPENSSL_cleanse(text, sizeof(text));
    return rc;
}

int wd_security_credential_set(const struct wd_security_backend* backend, int root, const unsigned char* password, size_t length) {
    if (!backend || !wd_security_password_valid(password, length))
        return invalid();
    struct wd_security_credential c = {
        .memory_kib = WD_SECURITY_ARGON2_MEMORY_KIB, .iterations = WD_SECURITY_ARGON2_ITERATIONS, .lanes = WD_SECURITY_ARGON2_PARALLELISM};
    struct wd_security_credential old = {0};
    int                           rc  = -1;
    /* Separate open description, matching the trust-store locking policy. */
    int lock = openat(root, ".", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (lock < 0)
        goto done;
    if (flock(lock, LOCK_EX) < 0)
        goto done;
    int replace = wd_security_credential_load(root, &old) == 0;
    if (!replace && errno != ENOENT)
        goto done;
    if (RAND_bytes(c.salt, (int)sizeof(c.salt)) != 1)
    {
        errno = EIO;
        goto done;
    }
    if (wd_security_credential_derive(backend->argon2id, &c, password, length, c.digest) < 0)
        goto done;
    rc = write_credential(root, &c, replace);
done:
    {
        int error = errno;
        if (lock >= 0)
            close(lock);
        wd_security_credential_clear(&old);
        wd_security_credential_clear(&c);
        errno = error;
    }
    return rc;
}
#endif
