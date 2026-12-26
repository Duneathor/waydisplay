#pragma once

#include "waydisplay/wd_protocol.h"

#include <openssl/ssl.h>
#include <stdint.h>
#include <stdio.h>

#define WD_SECURITY_PIN_PREFIX     "mldsa65-sha384:"
#define WD_SECURITY_PIN_TEXT_BYTES (sizeof(WD_SECURITY_PIN_PREFIX) - 1u + 2u * WD_SECURITY_SHA384_BYTES + 1u)

/* Private identity API for the provisioning utility and future TLS owner.
 * Returned OpenSSL objects belong to the caller. A pin is SHA-384(SPKI). */
struct wd_security_pin {
    unsigned char bytes[WD_SECURITY_SHA384_BYTES];
};
int  wd_security_pin_parse(const char* text, struct wd_security_pin* pin);
void wd_security_pin_format(const struct wd_security_pin* pin, char text[WD_SECURITY_PIN_TEXT_BYTES]);
int  wd_security_certificate_pin(X509* cert, struct wd_security_pin* pin);
int  wd_security_certificate_verify(X509* cert, const struct wd_security_pin* pin);
/* Install this with SSL_CTX_set_cert_verify_callback and a live immutable pin.
 * The future TLS owner must additionally enforce negotiated group, suite,
 * CertificateVerify/Finished and no resumption before admitting application data. */
int wd_security_verify_peer(X509_STORE_CTX* ctx, void* arg);
int wd_security_identity_init(int root);
int wd_security_identity_load(int root, EVP_PKEY** key, X509** cert);
int wd_security_identity_renew(int root);
int wd_security_trust_load(int root, const char* endpoint, struct wd_security_pin* pin);
/* List validated endpoints only, one per line. Removal is local to one endpoint. */
int wd_security_trust_list(int root, FILE* output);
int wd_security_trust_remove(int root, const char* endpoint);
int wd_security_trust_add(int root, const char* endpoint, const struct wd_security_pin* pin);
/* Explicit compare-and-replace only, serialized against other writers. */
int wd_security_trust_replace(int root, const char* endpoint, const struct wd_security_pin* old_pin, const struct wd_security_pin* new_pin);
