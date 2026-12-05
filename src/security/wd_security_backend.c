#include "wd_security_backend.h"

#include <openssl/crypto.h>
#include <openssl/opensslv.h>
#include <openssl/rand.h>
#include <openssl/ssl.h>
#include <stdlib.h>

#if OPENSSL_VERSION_NUMBER < 0x30500000L
#error "WayDisplay security requires OpenSSL 3.5 or newer"
#endif

/* Check the exact approved TLS profile, not merely the presence of TLS 1.3.
 * These temporary contexts never perform a handshake and are not exposed to
 * callers: certificate verification and session admission belong to the TLS
 * transport implementation. No alternate group/suite is accepted here. */
static int tls_profile_available(const char* suite) {
    SSL_CTX* ctx = SSL_CTX_new(TLS_method());
    if (!ctx)
    {
        return 0;
    }
    const int available = SSL_CTX_set_min_proto_version(ctx, TLS1_3_VERSION) == 1 &&
                          SSL_CTX_set_max_proto_version(ctx, TLS1_3_VERSION) == 1 && SSL_CTX_set1_groups_list(ctx, "X25519MLKEM768") == 1 &&
                          SSL_CTX_set1_sigalgs_list(ctx, "mldsa65") == 1 && SSL_CTX_set_ciphersuites(ctx, suite) == 1;
    SSL_CTX_free(ctx);
    return available;
}

void wd_security_backend_destroy(struct wd_security_backend* backend) {
    if (!backend)
    {
        return;
    }
    EVP_CIPHER_free(backend->aes256_gcm);
    EVP_CIPHER_free(backend->chacha20_poly1305);
    EVP_MD_free(backend->sha384);
    EVP_MAC_free(backend->hmac);
    EVP_KDF_free(backend->hkdf);
    EVP_KDF_free(backend->argon2id);
    EVP_KEYMGMT_free(backend->mldsa65);
    EVP_SIGNATURE_free(backend->mldsa65_signature);
    EVP_KEYMGMT_free(backend->mlkem768);
    EVP_KEM_free(backend->mlkem768_kem);
    EVP_KEYMGMT_free(backend->x25519);
    EVP_KEYEXCH_free(backend->x25519_exchange);
    free(backend);
}

enum wd_security_backend_result wd_security_backend_create(struct wd_security_backend** out) {
    if (!out)
    {
        return WD_SECURITY_BACKEND_INVALID_ARGUMENT;
    }
    *out                     = NULL;
    const unsigned int major = OPENSSL_version_major();
    if (major < 3u || (major == 3u && OPENSSL_version_minor() < 5u))
    {
        return WD_SECURITY_BACKEND_UNSUPPORTED_VERSION;
    }

    struct wd_security_backend* backend = calloc(1, sizeof(*backend));
    if (!backend)
    {
        return WD_SECURITY_BACKEND_ALLOCATION_FAILED;
    }

    /* Respect the process's OpenSSL provider configuration. Do not install a
     * fallback provider or change default properties if any fetch fails. */
    backend->aes256_gcm        = EVP_CIPHER_fetch(NULL, "AES-256-GCM", NULL);
    backend->chacha20_poly1305 = EVP_CIPHER_fetch(NULL, "ChaCha20-Poly1305", NULL);
    backend->sha384            = EVP_MD_fetch(NULL, "SHA384", NULL);
    backend->hmac              = EVP_MAC_fetch(NULL, "HMAC", NULL);
    backend->hkdf              = EVP_KDF_fetch(NULL, "HKDF", NULL);
    backend->argon2id          = EVP_KDF_fetch(NULL, "ARGON2ID", NULL);
    backend->mldsa65           = EVP_KEYMGMT_fetch(NULL, "ML-DSA-65", NULL);
    backend->mldsa65_signature = EVP_SIGNATURE_fetch(NULL, "ML-DSA-65", NULL);
    backend->mlkem768          = EVP_KEYMGMT_fetch(NULL, "ML-KEM-768", NULL);
    backend->mlkem768_kem      = EVP_KEM_fetch(NULL, "ML-KEM-768", NULL);
    backend->x25519            = EVP_KEYMGMT_fetch(NULL, "X25519", NULL);
    backend->x25519_exchange   = EVP_KEYEXCH_fetch(NULL, "X25519", NULL);

    enum wd_security_backend_result result = WD_SECURITY_BACKEND_ALGORITHM_UNAVAILABLE;
    if (!backend->aes256_gcm || !backend->chacha20_poly1305 || !backend->sha384 || !backend->hmac || !backend->hkdf || !backend->argon2id ||
        !backend->mldsa65 || !backend->mldsa65_signature || !backend->mlkem768 || !backend->mlkem768_kem || !backend->x25519 ||
        !backend->x25519_exchange)
    {
        goto failed;
    }

    result = WD_SECURITY_BACKEND_TLS_PROFILE_UNAVAILABLE;
    if (!tls_profile_available("TLS_AES_256_GCM_SHA384") || !tls_profile_available("TLS_CHACHA20_POLY1305_SHA256"))
    {
        goto failed;
    }

    result = WD_SECURITY_BACKEND_RANDOM_UNAVAILABLE;
    unsigned char random_probe;
    if (RAND_bytes(&random_probe, sizeof(random_probe)) != 1)
    {
        goto failed;
    }
    OPENSSL_cleanse(&random_probe, sizeof(random_probe));
    *out = backend;
    return WD_SECURITY_BACKEND_OK;

failed:
    wd_security_backend_destroy(backend);
    return result;
}

const char* wd_security_backend_result_string(enum wd_security_backend_result result) {
    switch (result)
    {
    case WD_SECURITY_BACKEND_OK:
        return "security backend available";
    case WD_SECURITY_BACKEND_INVALID_ARGUMENT:
        return "invalid backend argument";
    case WD_SECURITY_BACKEND_UNSUPPORTED_VERSION:
        return "OpenSSL 3.5 or newer required";
    case WD_SECURITY_BACKEND_ALLOCATION_FAILED:
        return "security backend allocation failed";
    case WD_SECURITY_BACKEND_ALGORITHM_UNAVAILABLE:
        return "required cryptographic algorithm unavailable";
    case WD_SECURITY_BACKEND_TLS_PROFILE_UNAVAILABLE:
        return "required TLS profile unavailable";
    case WD_SECURITY_BACKEND_RANDOM_UNAVAILABLE:
        return "cryptographic random generator unavailable";
    }
    return "unknown security backend result";
}
