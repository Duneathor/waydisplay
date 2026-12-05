#pragma once

#ifdef __cplusplus
extern "C" {
#endif

/* Optional backend initialization only; success does not mean that any
 * connection is authenticated or that a secure runtime is implemented.
 * OpenSSL objects and provider details stay private to src/security. */
struct wd_security_backend;

enum wd_security_backend_result {
    WD_SECURITY_BACKEND_OK = 0,
    WD_SECURITY_BACKEND_INVALID_ARGUMENT,
    WD_SECURITY_BACKEND_UNSUPPORTED_VERSION,
    WD_SECURITY_BACKEND_ALLOCATION_FAILED,
    WD_SECURITY_BACKEND_ALGORITHM_UNAVAILABLE,
    WD_SECURITY_BACKEND_TLS_PROFILE_UNAVAILABLE,
    WD_SECURITY_BACKEND_RANDOM_UNAVAILABLE,
};

/* On success, *out owns a backend and its fetched algorithms. On failure,
 * *out is NULL (if out is non-NULL). Pass an empty output slot, not a live
 * object. No global provider/property changes or TLS network I/O are made.
 * Initialize outside transport hot paths, before launching security workers. */
enum wd_security_backend_result wd_security_backend_create(struct wd_security_backend** out);

/* Only after dependent contexts and worker references have retired. NULL is
 * permitted. No global OpenSSL cleanup is performed. */
void wd_security_backend_destroy(struct wd_security_backend* backend);

/* Static, non-secret diagnostic string. */
const char* wd_security_backend_result_string(enum wd_security_backend_result result);

#ifdef __cplusplus
}
#endif
