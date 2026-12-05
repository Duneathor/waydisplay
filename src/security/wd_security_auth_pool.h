#pragma once
#include "wd_security_credentials.h"
#include "wd_security_telemetry.h"

#include <stdint.h>

struct wd_security_auth_pool;

#ifdef __cplusplus
extern "C" {
#endif

/* One admission owner; workers never touch TLS, sockets or session state.
 * The backend must outlive the pool. The credential is copied at creation.
 * All public operations except destroy are bounded and do not perform Argon2.
 * destroy joins running jobs; call outside the active network loop. */
int  wd_security_auth_pool_create(struct wd_security_auth_pool** out, const struct wd_security_backend* backend,
                                  const struct wd_security_credential* credential);
void wd_security_auth_pool_destroy(struct wd_security_auth_pool* pool);
/* Borrowed nonblocking eventfd. Drain it, then inspect all pending tickets.
 * Workers signal completion, including abandoned job retirement. */
int  wd_security_auth_pool_fd(const struct wd_security_auth_pool* pool);
void wd_security_auth_pool_drain(struct wd_security_auth_pool* pool);
/* source is the actual peer IPv4 address, not application-supplied data.
 * now_ms is monotonic. Nonzero tickets are never reused within this pool.
 * -EAGAIN: no admission (capacity or rate); other negative errno: error. */
int wd_security_auth_pool_submit(struct wd_security_auth_pool* pool, uint32_t source, uint64_t now_ms, const unsigned char* password,
                                 size_t length, uint64_t* ticket);
/* 1: result consumed, 0: unfinished, negative: unknown/retired ticket. */
int wd_security_auth_pool_take(struct wd_security_auth_pool* pool, uint64_t ticket, enum wd_security_password_result* result);
/* Running jobs cannot be interrupted; retain their slot until retirement. */
void wd_security_auth_pool_cancel(struct wd_security_auth_pool* pool, uint64_t ticket);

void wd_security_auth_pool_get_metrics(struct wd_security_auth_pool* pool, struct wd_security_auth_metrics* out);

#ifdef __cplusplus
}
#endif
