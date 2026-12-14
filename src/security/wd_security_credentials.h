#pragma once

#include "waydisplay/wd_config.h"
#include "waydisplay/wd_protocol.h"

#include <openssl/types.h>
#include <stddef.h>
#include <stdint.h>

struct wd_security_backend;

/* Local verifier, not a wire structure. Immutable after loading; the caller
 * must clear it when retired. Never use its digest as traffic key material. */
struct wd_security_credential {
    uint32_t      memory_kib, iterations, lanes;
    unsigned char salt[WD_SECURITY_ARGON2_SALT_BYTES];
    unsigned char digest[WD_SECURITY_ARGON2_HASH_BYTES];
};

enum wd_security_password_result { WD_SECURITY_PASSWORD_ERROR = -1, WD_SECURITY_PASSWORD_MISMATCH = 0, WD_SECURITY_PASSWORD_MATCH = 1 };

int  wd_security_password_valid(const unsigned char* password, size_t length);
void wd_security_credential_clear(struct wd_security_credential* credential);
int  wd_security_credential_parse(const unsigned char* text, size_t length, struct wd_security_credential* out);
int  wd_security_credential_load(int root, struct wd_security_credential* out);
/* Blocking, memory-hard operations: call only from administration or a
 * bounded authentication worker, never the active network/compositor thread.
 * Each operation owns its KDF context; backend must outlive all operations. */
int wd_security_credential_derive(EVP_KDF* argon2id, const struct wd_security_credential* credential,
                                  const unsigned char* password, size_t length, unsigned char* digest);
enum wd_security_password_result wd_security_credential_verify(const struct wd_security_backend*    backend,
                                                               const struct wd_security_credential* credential,
                                                               const unsigned char* password, size_t length);
/* Creates or atomically replaces a valid existing verifier. Local account
 * ownership authorizes replacement; no old password is required. */
int wd_security_credential_set(const struct wd_security_backend* backend, int root, const unsigned char* password, size_t length);
