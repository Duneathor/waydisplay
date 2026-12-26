#pragma once
#include "waydisplay/wd_net.h"
#include "wd_security_binding.h"
#include "wd_security_telemetry.h"

#include <poll.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Exclusive network owner, never shared with the raw fd senders. Connected
 * IPv4 or IPv6 TCP socket with FD_CLOEXEC ownership transfers on successful construction only. No
 * descriptor lookup/registry. The backend and pool outlive the connection;
 * borrowed keys outlive auxiliary bindings (destroy children before owner).
 * This is not a production mode switch. No unprotected auxiliary traffic
 * may be attached to a control connection using this adapter. */
struct wd_security_control;
enum wd_security_control_state {
    WD_SECURITY_CONTROL_HANDSHAKE,
    WD_SECURITY_CONTROL_AUTHENTICATING,
    WD_SECURITY_CONTROL_AUTH_READY,
    WD_SECURITY_CONTROL_NEGOTIATING,
    WD_SECURITY_CONTROL_ACTIVE,
    WD_SECURITY_CONTROL_FAILURE_FLUSH,
    WD_SECURITY_CONTROL_CLOSED
};
int wd_security_control_accept(struct wd_security_control** out, int fd, const struct wd_security_backend* backend,
                               const struct wd_security_tls_server* profile, struct wd_security_auth_pool* pool, uint64_t now_ns);
/* Drive a listener candidate through TLS only. On success, return the
 * verified ALPN before any password or binding records are consumed. */
int wd_security_control_route(struct wd_security_control* candidate, uint64_t now_ns, enum wd_security_channel_class* channel);
/* Transfer a routed auxiliary's TLS state. The caller retires the original
 * candidate and tracks the resulting owner against the same control. */
struct wd_security_auxiliary;
int  wd_security_control_take_auxiliary(struct wd_security_control* candidate, struct wd_security_auxiliary** out,
                                        struct wd_security_control* parent);
int  wd_security_control_connect(struct wd_security_control** out, int fd, const struct wd_security_backend* backend,
                                 const struct wd_security_pin* pin, const unsigned char* password, size_t length, uint64_t now_ns);
void wd_security_control_close(struct wd_security_control* control);
void wd_security_control_destroy(struct wd_security_control* control);
enum wd_security_control_state wd_security_control_state(const struct wd_security_control* control);
int                            wd_security_control_fd(const struct wd_security_control* control);
short                          wd_security_control_events(const struct wd_security_control* control);
/* Absolute monotonic deadline; 0 means none. Also poll the shared auth pool
 * eventfd and drain it once per wake, then service all its pending owners. */
uint64_t wd_security_control_deadline_ns(const struct wd_security_control* control);
/* Nonblocking service. 1 = one validated application message (caller owns
 * it), 2 = progress, run again before sleeping, 0 = wait for fd/pool/deadline,
 * negative = terminal error, descriptor closed and session keys revoked.
 * Call once after creation and on every readiness/deadline wake, UDP packet
 * batch/completion, or explicit rotation request. Caller must
 * fairly schedule all owners even when one repeatedly makes progress. */
int wd_security_control_step(struct wd_security_control* control, uint64_t now_ns, struct wd_tcp_message* message);
/* After AUTH_READY the registry checks sid uniqueness and commits admission
 * before calling admit. Until then no application bytes are read or sent. */
int                      wd_security_control_sid(const struct wd_security_control* control, unsigned char sid[WD_SECURITY_SID_BYTES]);
int                      wd_security_control_admit(struct wd_security_control* control, uint64_t now_ns);
struct wd_security_keys* wd_security_control_keys(struct wd_security_control* control);
/* The negotiation owner calls this after all negotiated requirements have
 * succeeded. Requires confirmed MAIN, and offered MTU must be confirmed or
 * expired. Merely receiving SERVER_CONFIG is not enough to activate. */
/* After the final negotiation config, retain any pipelined application frames
 * in TLS until the local path and channel activation barriers have completed. */
void wd_security_control_pause_negotiation_read(struct wd_security_control* control);
int  wd_security_control_mark_active(struct wd_security_control* control, uint64_t now_ns);
/* Retain one immutable, already serialized protocol-v3 frame. The existing
 * producer queue retains other frames, priorities and cancellation policy.
 * Return 0 on acceptance, -EAGAIN if the slot is occupied, other negative
 * errno for invalid use. Never mutate the retained frame, even after a short
 * TLS write. Slot release means TLS accepted the plaintext, NOT socket or
 * peer delivery. No queue cancellation of committed TLS bytes is allowed. */
int wd_security_control_queue(struct wd_security_control* control, struct wd_buffer* frame, uint64_t now_ns);
/* Latest authenticated config for binding auxiliary channels. This does not
 * authorize UDP tile traffic. Borrowed for one serialized operation. */
const struct wd_server_config_payload* wd_security_control_negotiated_config(const struct wd_security_control* control);
/* Borrowed configuration, only after matching CONFIG_APPLIED and validated
 * path/MTU. Invalidate on config update or control loss. Serialized owner only. */
const struct wd_server_config_payload* wd_security_control_tile_config(const struct wd_security_control* control);
/* Existing stream ownership can advance without a new SERVER_CONFIG. Only
 * the server scheduler or client content-epoch admission policy may advance
 * this floor; never call based solely on an unverified header. No key reset. */
uint64_t wd_security_control_tile_content_epoch(const struct wd_security_control* control);
int      wd_security_control_advance_tile_content(struct wd_security_control* control, uint64_t epoch);
int      wd_security_control_queued(const struct wd_security_control* control);
size_t   wd_security_control_pending_ciphertext(const struct wd_security_control* control);

void wd_security_control_get_metrics(const struct wd_security_control* c, struct wd_security_tcp_metrics* out);

#ifdef __cplusplus
}
#endif
