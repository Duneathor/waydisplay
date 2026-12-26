#pragma once
#include "waydisplay/wd_endpoint.h"
#include "../security/wd_security_runtime.h"
#include "../security/wd_security_session.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Serialized client network owner. Runtime and registry are borrowed and
 * must outlive the attempt. Password provider runs synchronously BEFORE
 * dialing, on the caller's startup thread, into a non-dumpable buffer.
 * It returns 0 or negative errno, never retains the buffer, and must not log
 * credentials. Interactive acquisition belongs to the caller, not poll(). */
struct wd_secure_connect;
typedef int (*wd_secure_password_fn)(void* context, unsigned char* password, size_t capacity, size_t* length);
int wd_secure_connect_start(struct wd_secure_connect** out, struct wd_security_runtime* runtime,
                            struct wd_security_session_registry* registry, const struct wd_endpoint* peer, wd_secure_password_fn password,
                            void* context);
/* Optional explicit descriptor provider: exact bytes to EOF, borrowed fd,
 * rejects terminals. May block; use only during startup. */
int           wd_secure_password_fd(void* context, unsigned char* password, size_t capacity, size_t* length);
struct pollfd wd_secure_connect_pollfd(const struct wd_secure_connect* attempt);
uint64_t      wd_secure_connect_deadline(const struct wd_secure_connect* attempt);
/* 0 wait, 2 progress (service again before sleeping), 1 committed, negative
 * terminal error. Call once before polling and on every readiness/deadline.
 * On commit, registry owns the control; no application dispatch here. */
int                wd_secure_connect_step(struct wd_secure_connect* attempt, short revents, uint64_t now);
wd_security_handle wd_secure_connect_handle(const struct wd_secure_connect* attempt);
/* Poll a connection attempt alongside an optional application wake fd.
 * The caller drains wake readiness and decides whether to cancel. Pass the
 * previous progress result (2) to avoid sleeping while TLS can advance. */
int wd_secure_connect_turn(struct wd_secure_connect* attempt, int wake_fd, int timeout_ms, int progress, short* wake_events);
/* Cancels only this pending candidate, never the committed session. */
void wd_secure_connect_destroy(struct wd_secure_connect* attempt);
#ifdef __cplusplus
}
#endif
