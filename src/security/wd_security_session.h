#pragma once
#include "wd_security_auxiliary.h"
#include "wd_security_path.h"

#ifdef __cplusplus
extern "C" {
#endif

/* One serialized owner per endpoint, outlives reconnects. Handles are local,
 * monotonically allocated, never wire identifiers or file descriptors. */
struct wd_security_session_registry;
typedef uint64_t wd_security_handle;
enum wd_security_owner_kind { WD_SECURITY_OWNER_CONTROL = 1, WD_SECURITY_OWNER_AUXILIARY, WD_SECURITY_OWNER_PATH };
/* Called synchronously after authorization is revoked and the handle removed.
 * Do not reenter the registry. Cancel I/O by handle (not by recycled fd).
 * For committed control/input retirement release held input and invalidate
 * queued application effects; control retirement also resets stream state.
 * Pending candidates must not cause application-side resets. */
typedef void (*wd_security_retired_fn)(void* context, wd_security_handle handle, enum wd_security_owner_kind kind,
                                       enum wd_security_channel_class channel, int committed);
/* Endpoints that reconcile retirement in their serialized event loop may
 * omit the callback. The registry still revokes and destroys retired owners
 * synchronously. The caller remains responsible for external work and state. */
int  wd_security_session_registry_create(struct wd_security_session_registry** out, wd_security_retired_fn retired, void* context);
void wd_security_session_registry_destroy(struct wd_security_session_registry* r);
/* Transfer exclusive ownership only on success. Use registry commit/activation,
 * not direct admit/mark_active. Track newly constructed
 * HANDSHAKE candidates before servicing them. All children of tracked
 * controls must also be tracked, and never directly destroyed by callers.
 * The external admission pool still enforces the per-source limit. */
int wd_security_session_track_control(struct wd_security_session_registry* r, struct wd_security_control* c, wd_security_handle* handle);
int wd_security_session_track_auxiliary(struct wd_security_session_registry* r, wd_security_handle parent, struct wd_security_auxiliary* a,
                                        wd_security_handle* handle);
int wd_security_session_track_path(struct wd_security_session_registry* r, wd_security_handle parent, struct wd_security_path* p,
                                   wd_security_handle* handle);
/* Only verified AUTH_READY or BIND candidates may commit. Old control stays
 * authorized if candidate admission fails. A successful commit revokes old
 * children and destroys their secrets before publishing the new owner. */
int wd_security_session_commit(struct wd_security_session_registry* r, wd_security_handle handle, uint64_t now_ns);
/* Registry activation also requires both mandatory auxiliary hellos and the
 * tracked main path. Use this instead of direct control_mark_active. */
int                wd_security_session_mark_active(struct wd_security_session_registry* r, wd_security_handle handle, uint64_t now_ns);
wd_security_handle wd_security_session_current(const struct wd_security_session_registry* r);
/* Borrow only for a serialized operation, never retain across commit/retire.
 * Candidate lookup is for handshake service, NOT application authorization. */
struct wd_security_control*   wd_security_session_control(const struct wd_security_session_registry* r, wd_security_handle handle);
struct wd_security_auxiliary* wd_security_session_auxiliary(const struct wd_security_session_registry* r, wd_security_handle handle);
struct wd_security_path*      wd_security_session_path(const struct wd_security_session_registry* r, wd_security_handle handle);
/* The currently committed channel, including its post-bind hello phase.
 * Check dispatchable before receiving application traffic. */
wd_security_handle wd_security_session_current_auxiliary(const struct wd_security_session_registry* r,
                                                         enum wd_security_channel_class             channel);
int                wd_security_session_live(const struct wd_security_session_registry* r, wd_security_handle handle);
/* Recheck before dispatching a previously returned application message.
 * For UDP, path readiness is necessary, not sufficient: tile/probe APIs
 * also enforce authenticated packet class, configuration and phase. */
int wd_security_session_dispatchable(const struct wd_security_session_registry* r, wd_security_handle handle);
/* Service TCP and automatically retire terminal owners. Mandatory committed
 * input loss tears down control; optional channel loss permits fresh binding.
 * Use reap after operations outside step that can close/revoke owners. */
int  wd_security_session_step(struct wd_security_session_registry* r, wd_security_handle handle, uint64_t now_ns,
                              struct wd_tcp_message* message);
void wd_security_session_reap(struct wd_security_session_registry* r);
int  wd_security_session_retire(struct wd_security_session_registry* r, wd_security_handle handle);

/* One preallocated table per completion ring, persistent across reconnects.
 * Each slot has one outstanding single-shot operation; cookie is its unique
 * user_data. Retain the referenced immutable TX or exclusive RX buffer until
 * the original operation's FINAL CQE (not a cancellation request's CQE).
 * The submitter owns fd registration and any other SQE storage until final
 * completion, and may not resubmit stale work on a recycled descriptor. */
struct wd_security_io;
int wd_security_io_create(struct wd_security_io** out, size_t slots);
/* -EBUSY until all operations are retired; drain/cancel and consume CQEs first. */
int wd_security_io_destroy(struct wd_security_io* io);
int wd_security_io_begin(struct wd_security_io* io, const struct wd_security_session_registry* r, size_t slot, wd_security_handle owner,
                         struct wd_buffer* buffer, uint64_t* cookie);
/* 1 transfers retained buffer and owner for a still-live operation; recheck
 * dispatchable before application effects. 0 releases a stale operation;
 * negative errno for invalid/duplicate cookie, without touching another slot.
 * A failed submission that cannot yield a CQE may use this same retirement
 * operation, releasing any returned reference without dispatch. */
int wd_security_io_complete(struct wd_security_io* io, const struct wd_security_session_registry* r, uint64_t cookie,
                            wd_security_handle* owner, struct wd_buffer** buffer);

/* Aggregate across replacements; no session identifier or source address. */
void wd_security_session_get_metrics(const struct wd_security_session_registry* registry, struct wd_security_session_metrics* out);

#ifdef __cplusplus
}
#endif
