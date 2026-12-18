#include "wd_security_lite.h"

#include "waydisplay/wd_security.h"
#include "waydisplay/wd_time.h"
#include "wd_security_credentials.h"
#include "wd_security_memory.h"
#ifndef _WIN32
#include "wd_security_storage.h"

#endif
#include <errno.h>
#include <openssl/crypto.h>
#include <openssl/evp.h>
#include <openssl/kdf.h>
#include <openssl/rand.h>
#include <string.h>
#ifndef _WIN32
#include <sys/socket.h>
#include <unistd.h>

#endif
struct wd_security_lite {
    bool server;
    unsigned char salt[WD_SECURITY_ARGON2_SALT_BYTES];
    unsigned char key[WD_SECURITY_SHA384_BYTES];
    unsigned char password[WD_SECURITY_PASSWORD_MAX_BYTES + 1];
    size_t length;
};

static const unsigned char version[8] = {'W', 'D', 'L', 'I', 'T', 'E', '0', '1'};

void wd_lite_destroy(struct wd_security_lite* lite) {
    wd_security_secret_free(lite, sizeof(*lite));
}

static bool mac(const void* key, size_t key_size, const void* data, size_t size, unsigned char* out) {
    size_t written = 0;
    return EVP_Q_mac(NULL, "HMAC", NULL, "SHA384", NULL, key, key_size, data, size, out,
                     WD_SECURITY_SHA384_BYTES, &written) && written == WD_SECURITY_SHA384_BYTES;
}

static bool install_key(struct wd_security_lite* lite, const struct wd_security_credential* c) {
    /* Version 1 fixes the Argon2id costs locally. A peer cannot request an
     * arbitrary allocation. Keep only a domain-separated authentication key. */
    memcpy(lite->salt, c->salt, sizeof(c->salt));
    return c->memory_kib == WD_SECURITY_ARGON2_MEMORY_KIB && c->iterations == WD_SECURITY_ARGON2_ITERATIONS &&
           c->lanes == WD_SECURITY_ARGON2_PARALLELISM && mac(c->digest, sizeof(c->digest), version, sizeof(version), lite->key);
}

#ifndef _WIN32
struct wd_security_lite* wd_lite_server_create(void) {
    int root = wd_security_storage_open(0);
    if (root < 0)
        return NULL;
    struct wd_security_credential c = {0};
    struct wd_security_lite* lite = wd_security_secret_alloc(sizeof(*lite));
    if (lite && (wd_security_credential_load(root, &c) < 0 || !install_key(lite, &c)))
    {
        wd_lite_destroy(lite);
        lite = NULL;
    }
    if (lite)
        lite->server = true;
    wd_security_credential_clear(&c);
    close(root);
    return lite;
}

#endif
struct wd_security_lite* wd_lite_client_create(int (*password)(void*, unsigned char*, size_t, size_t*), void* context) {
    struct wd_security_lite* lite = wd_security_secret_alloc(sizeof(*lite));
    if (!lite || !password || password(context, lite->password, WD_SECURITY_PASSWORD_MAX_BYTES, &lite->length) != 0 ||
        !wd_security_password_valid(lite->password, lite->length))
    {
        wd_lite_destroy(lite);
        return NULL;
    }
    return lite;
}

static bool client_key(struct wd_security_lite* lite, const unsigned char* salt) {
    if (!lite->length)
        return CRYPTO_memcmp(salt, lite->salt, sizeof(lite->salt)) == 0;
    /* Lite needs the verifier KDF, independently of TLS and identity support. */
    EVP_KDF* argon2id = EVP_KDF_fetch(NULL, "ARGON2ID", NULL);
    struct wd_security_credential c = {
        .memory_kib = WD_SECURITY_ARGON2_MEMORY_KIB, .iterations = WD_SECURITY_ARGON2_ITERATIONS, .lanes = WD_SECURITY_ARGON2_PARALLELISM};
    memcpy(c.salt, salt, sizeof(c.salt));
    bool ok = wd_security_credential_derive(argon2id, &c, lite->password, lite->length, c.digest) == 0 &&
              install_key(lite, &c);
    wd_security_credential_clear(&c);
    EVP_KDF_free(argon2id);
    OPENSSL_cleanse(lite->password, sizeof(lite->password));
    lite->length = 0;
    return ok;
}

static bool proof(const struct wd_security_lite* lite, const struct wd_lite_exchange* x, uint16_t type,
                  const void* hello, size_t size, unsigned char role, unsigned char* out) {
    unsigned char transcript[sizeof(x->challenge) + 32 + 3 + sizeof(struct wd_client_hello_payload)];
    if (!hello || !size || size > sizeof(struct wd_client_hello_payload))
        return false;
    unsigned char* p = transcript;
    memcpy(p, x->challenge, sizeof(x->challenge));
    p += sizeof(x->challenge);
    memcpy(p, x->response, 32);
    p += 32;
    *p++ = role;
    *p++ = (unsigned char)type;
    *p++ = (unsigned char)(type >> 8);
    memcpy(p, hello, size);
    return mac(lite->key, sizeof(lite->key), transcript, (size_t)(p - transcript) + size, out);
}

int wd_lite_step(struct wd_security_lite* lite, struct wd_lite_exchange* x, wd_lite_socket fd, uint16_t type,
                 const void* hello, size_t size) {
    if (x->stage >= 3)
        return -1;
    if (!x->events && lite->server)
    {
        memcpy(x->challenge, version, sizeof(version));
        memcpy(x->challenge + sizeof(version), lite->salt, sizeof(lite->salt));
        if (RAND_bytes(x->challenge + sizeof(version) + sizeof(lite->salt), 32) != 1)
            return -1;
    }
    unsigned char* records[] = {x->challenge, x->response, x->confirmation};
    const size_t sizes[] = {sizeof(x->challenge), sizeof(x->response), sizeof(x->confirmation)};
    while (x->stage < 3)
    {
        const bool writing = lite->server != (x->stage == 1);
        x->events = writing ? POLLOUT : POLLIN;
        unsigned char* data = records[x->stage] + x->offset;
        const size_t remaining = sizes[x->stage] - x->offset;
#ifdef _WIN32
        int n = writing ? send(fd, (const char*)data, (int)remaining, 0) : recv(fd, (char*)data, (int)remaining, 0);
        if (n < 0 && WSAGetLastError() == WSAEWOULDBLOCK)
            return 0;
#else
        ssize_t n = writing ? send(fd, data, remaining, MSG_NOSIGNAL | MSG_DONTWAIT) : recv(fd, data, remaining, MSG_DONTWAIT);
        if (n < 0 && (errno == EINTR || errno == EAGAIN))
            return 0;
#endif
        if (n <= 0)
            return -1;
        x->offset += (size_t)n;
        if (x->offset < sizes[x->stage])
            return 0;
        if (!writing && x->stage == 0)
        {
            if (memcmp(x->challenge, version, sizeof(version)) || !client_key(lite, x->challenge + sizeof(version)) ||
                RAND_bytes(x->response, 32) != 1 || !proof(lite, x, type, hello, size, 'C', x->response + 32))
                return -1;
        }
        else if (!writing)
        {
            unsigned char expected[WD_SECURITY_SHA384_BYTES];
            const unsigned char* received = lite->server ? x->response + 32 : x->confirmation;
            bool ok = proof(lite, x, type, hello, size, lite->server ? 'C' : 'S', expected) &&
                      CRYPTO_memcmp(received, expected, sizeof(expected)) == 0;
            OPENSSL_cleanse(expected, sizeof(expected));
            if (!ok || (lite->server && !proof(lite, x, type, hello, size, 'S', x->confirmation)))
                return -1;
        }
        x->offset = 0;
        ++x->stage;
    }
    return 1;
}

#ifndef _WIN32
const char* wd_lite_client_authenticate(struct wd_security_lite* lite, wd_lite_socket fd, uint16_t type, const void* hello, size_t size,
                                 uint64_t deadline_ns) {
    struct wd_lite_exchange x = {0};
    while (wd_now_ns() < deadline_ns)
    {
        int result = wd_lite_step(lite, &x, fd, type, hello, size);
        uint64_t now = wd_now_ns();
        if (now >= deadline_ns)
            break;
        if (result > 0)
            return NULL;
        if (result < 0)
        {
            if (x.stage == 0)
            {
                if (x.offset != sizeof(x.challenge) || memcmp(x.challenge, version, sizeof(version)) != 0)
                    return "no valid lite challenge received. Check server mode, address and port";
                return "client could not derive the lite proof. Check Argon2id and HMAC support and server salt";
            }
            if (x.stage == 1)
                return "connection lost sending the lite proof";
            if (x.offset == sizeof(x.confirmation))
                return "invalid lite server proof";
            if (!x.offset)
                return "server did not confirm the password. Check the password and restart the server after any change";
            return "incomplete server proof";
        }
        struct pollfd pfd = {.fd = fd, .events = x.events};
        int rc = poll(&pfd, 1, (int)((deadline_ns - now + WD_NSEC_PER_MSEC - 1) / WD_NSEC_PER_MSEC));
        if (!rc)
            break;
        if (rc < 0 && errno != EINTR)
            return "poll failed during lite authentication";
    }
    return "lite authentication deadline expired";
}
#endif
