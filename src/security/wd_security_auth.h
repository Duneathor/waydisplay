#pragma once

#include "wd_security_auth_pool.h"
#include "wd_security_tls.h"

#ifdef __cplusplus
extern "C" {
#endif

/* One owner for this state machine and its borrowed TLS connection. The pool
 * must outlive every server auth object. No socket I/O or application effects.
 * Call create once immediately after verified control TLS establishment. */
struct wd_security_auth;
enum wd_security_auth_state {
    WD_SECURITY_AUTH_WAIT_REQUEST,
    WD_SECURITY_AUTH_SEND_REQUEST,
    WD_SECURITY_AUTH_WAIT_RESULT,
    WD_SECURITY_AUTH_VERIFYING,
    WD_SECURITY_AUTH_SEND_RESULT,
    WD_SECURITY_AUTH_AUTHENTICATED,
    WD_SECURITY_AUTH_NEGOTIATING,
    WD_SECURITY_AUTH_ACTIVE,
    WD_SECURITY_AUTH_CLOSED
};
int wd_security_auth_server_create(struct wd_security_auth** out, struct wd_security_tls* tls, struct wd_security_auth_pool* pool,
                                   uint32_t peer_ipv4, uint64_t now_ms);
int wd_security_auth_client_create(struct wd_security_auth** out, struct wd_security_tls* tls, const unsigned char* password, size_t length,
                                   uint64_t now_ms);
void                        wd_security_auth_destroy(struct wd_security_auth* auth);
void                        wd_security_auth_close(struct wd_security_auth* auth);
enum wd_security_auth_state wd_security_auth_state(const struct wd_security_auth* auth);
uint64_t                    wd_security_auth_deadline(const struct wd_security_auth* auth);
/* Drive on TLS feed/drain readiness, pool eventfd or deadline. 1 means
 * AUTH_OK boundary reached (server: accepted into TLS output; client: read).
 * 0 means progress: service again before sleeping.
 * -EAGAIN means pending. Other negative errno is terminal; only -EACCES
 * with failure_queued=true permits flush of AUTH_FAIL up to the original
 * auth deadline, then close.
 * On any other failure abort the connection. Never reuse it for authentication.
 * No reads beyond the exact auth frame: pipelined bytes remain in TLS. */
int wd_security_auth_step(struct wd_security_auth* auth, uint64_t now_ms);
int wd_security_auth_failure_queued(const struct wd_security_auth* auth);
/* Only expose a sid after AUTH_OK. The future admission owner must check
 * uniqueness against its active sid before committing session replacement. */
int wd_security_auth_sid(const struct wd_security_auth* auth, unsigned char sid[WD_SECURITY_SID_BYTES]);
/* Single-use session root extraction at the AUTH_OK boundary. The session
 * owner retains the auth object and its control TLS until key retirement. */
int wd_security_auth_export_root(struct wd_security_auth* auth, unsigned char root[WD_SECURITY_SHA384_BYTES], int* server);
/* Authenticated transport owner enters application negotiation, then ACTIVE.
 * Neither transition is permitted before authentication. No deadline renewal. */
int wd_security_auth_begin_negotiation(struct wd_security_auth* auth, uint64_t now_ms);
int wd_security_auth_mark_active(struct wd_security_auth* auth, uint64_t now_ms);

#ifdef __cplusplus
}
#endif
