#pragma once

#include "wd_security_auth.h"
#include "wd_security_kdf.h"

#ifdef __cplusplus
extern "C" {
#endif

/* One execution owner for session keys, candidate bindings and admission
 * commits. Backend and authenticated control objects outlive keys; keys
 * outlive every binding. Close keys immediately on control loss/replacement,
 * retire child transports, then destroy keys, auth and TLS in that order.
 * No socket references or application effects are owned here. */
struct wd_security_keys;
struct wd_security_binding;
int wd_security_keys_create(struct wd_security_keys** out, const struct wd_security_backend* backend, struct wd_security_auth* auth);
/* Borrowed session queries for child transport owners. */
int  wd_security_keys_live(const struct wd_security_keys* keys);
int  wd_security_keys_active(const struct wd_security_keys* keys);
void wd_security_keys_close(struct wd_security_keys* keys);
void wd_security_keys_destroy(struct wd_security_keys* keys);
/* Channel bit positions are the fixed WD_SECURITY_CHANNEL_* wire codes.
 * Only negotiated auxiliary channels may be enabled. Disabling a class does
 * not reset its instance high-water mark. */
int wd_security_keys_allow(struct wd_security_keys* keys, enum wd_security_channel_class channel, int allowed);
/* Deterministic derivation, not epoch admission. Only the UDP epoch
 * owner may install a key; deriving the same tuple again MUST NOT reset its
 * sequence or usage budgets. Caller owns and cleanses each material copy. */
int wd_security_keys_udp(const struct wd_security_keys* keys, enum wd_security_udp_domain domain, enum wd_security_direction direction,
                         uint32_t epoch, struct wd_security_udp_material* out);

/* Client allocates a fresh instance at create, even if the attempt fails.
 * Server obtains instance from its first, exactly sized BIND_REQUEST.
 * A TLS connection can be claimed only once. */
int      wd_security_binding_create(struct wd_security_binding** out, struct wd_security_keys* keys, struct wd_security_tls* tls,
                                    uint64_t now_ms);
void     wd_security_binding_destroy(struct wd_security_binding* binding);
uint64_t wd_security_binding_deadline(const struct wd_security_binding* binding);
/* 0 = progress, service again; -EAGAIN = wait; 2 = verified candidate awaiting
 * owner commit; 1 = binding complete; other negative errno = abort TLS.
 * Never read beyond the binding frame, including pipelined application data. */
int wd_security_binding_step(struct wd_security_binding* binding, uint64_t now_ms);
/* Owner commits and replaces the old channel in one serialized action, after
 * rechecking current session identity and negotiated class. Commit checks the
 * instance high-water mark again; an older verified candidate cannot replace
 * a newer one. Server queues BIND_OK on subsequent step. No rollback on failure. */
int      wd_security_binding_commit(struct wd_security_binding* binding, uint64_t now_ms);
uint64_t wd_security_binding_instance(const struct wd_security_binding* binding);
/* Only true after BIND_OK accepted by TLS (server) or verified (client) and
 * committed; check before application dispatch. Owner still closes superseded
 * sockets and retires generation-bearing I/O handles. */
int wd_security_binding_current(const struct wd_security_binding* binding);

#ifdef __cplusplus
}
#endif
