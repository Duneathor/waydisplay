#pragma once

#include "waydisplay/wd_security.h"

#include <openssl/evp.h>
#include <openssl/kdf.h>

/* Fetched algorithms are immutable descriptors. Future workers own their own
 * operation contexts; descriptors are reused for the backend's lifetime. */
struct wd_security_backend {
    EVP_CIPHER*    aes256_gcm;
    EVP_CIPHER*    chacha20_poly1305;
    EVP_MD*        sha384;
    EVP_MAC*       hmac;
    EVP_KDF*       hkdf;
    EVP_KDF*       argon2id;
    EVP_KEYMGMT*   mldsa65;
    EVP_SIGNATURE* mldsa65_signature;
    EVP_KEYMGMT*   mlkem768;
    EVP_KEM*       mlkem768_kem;
    EVP_KEYMGMT*   x25519;
    EVP_KEYEXCH*   x25519_exchange;
};
