#pragma once
#include "waydisplay/wd_tcp_queue_sink.h"
#include "wd_security_session.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Serialized network-thread view of one committed control generation. Never
 * caches a descriptor or a borrowed control across registry operations. */
struct wd_secure_control_dispatch {
    struct wd_security_session_registry* registry;
    wd_security_handle                   handle;
};
/* Message and payload are borrowed only for the synchronous callback. Return
 * zero on success or negative errno on rejection. No registry reentry or
 * retention of borrowed pointers; deferred work must carry the handle. */
typedef int (*wd_secure_control_receive_fn)(void* context, wd_security_handle handle, const struct wd_tcp_message* message);
int           wd_secure_control_dispatch_init(struct wd_secure_control_dispatch* d, struct wd_security_session_registry* registry,
                                              wd_security_handle handle);
struct pollfd wd_secure_control_dispatch_pollfd(const struct wd_secure_control_dispatch* d);
uint64_t      wd_secure_control_dispatch_deadline(const struct wd_secure_control_dispatch* d);
/* Existing producer queue keeps its reference on EAGAIN. Success transfers
 * a retained reference to TLS, not delivery credit. No raw fd fallback. */
int wd_secure_control_dispatch_queue(const struct wd_secure_control_dispatch* d, struct wd_buffer* frame, uint64_t now);
/* One bounded service turn, including on timer wakes and after queueing.
 * 0 wait, 2 progress (schedule another fair turn), negative terminal error.
 * Application rejection retires the exact generation, never its replacement. */
/* Queue sink for production sender drain; deliberately does not reap the
 * registry while the client producer mutex is held. Caller reaps afterwards. */
int wd_secure_control_dispatch_sink(void* context, uint64_t generation, struct wd_buffer* frame, uint64_t now);
int wd_secure_control_dispatch_step(const struct wd_secure_control_dispatch* d, uint64_t now, wd_secure_control_receive_fn receive,
                                    void* context);

/* Network-thread negotiation and producer adapter. The registry outlives this
 * object; initialize once per committed generation, clear before reuse. */
struct wd_secure_control_negotiation {
    struct wd_secure_control_dispatch dispatch;
    struct wd_buffer*                 pending;
    struct wd_link_probe_payload      ping;
    int                               awaiting_pong;
};
int  wd_secure_control_negotiation_init(struct wd_secure_control_negotiation* n, struct wd_security_session_registry* registry,
                                        wd_security_handle handle);
void wd_secure_control_negotiation_clear(struct wd_secure_control_negotiation* n);
/* Stage one hello or ping. Retry flush on EAGAIN without rebuilding bytes. */
int wd_secure_control_negotiation_hello(struct wd_secure_control_negotiation* n, const struct wd_client_hello_payload* hello);
int wd_secure_control_negotiation_ping(struct wd_secure_control_negotiation* n, const struct wd_link_probe_payload* ping);
int wd_secure_control_negotiation_flush(struct wd_secure_control_negotiation* n, uint64_t now);
/* Call from synchronous receive callback: stage PONG or verify exact echo.
 * Returns 1 handled, 0 not a link probe, negative errno on rejection.
 * RTT is valid only for a successfully matched PONG. No registry reentry. */
int wd_secure_control_negotiation_receive(struct wd_secure_control_negotiation* n, wd_security_handle handle,
                                          const struct wd_tcp_message* message, uint64_t now, uint64_t* rtt);
/* Stage initial configuration on the same ordered negotiation lane. */
int wd_secure_control_negotiation_config(struct wd_secure_control_negotiation* n, const struct wd_server_config_payload* config);
/* A single bounded network-loop turn: service TLS, flush negotiation, then
 * drain at most one producer frame. Drain callback must return 0/1 or errno,
 * must not reenter the registry, and must release producer locks on return. */
typedef int (*wd_secure_control_drain_fn)(void* context, uint64_t generation, wd_tcp_queue_sink_fn sink, void* sink_context, uint64_t now);
int wd_secure_control_service(struct wd_secure_control_negotiation* n, uint64_t now, wd_secure_control_receive_fn receive,
                              void* receive_context, wd_secure_control_drain_fn drain, void* drain_context);
/* Bound an external poll timeout by the current owner's absolute deadline.
 * Pass progress=true after a service turn returning 2. */
int wd_secure_control_timeout(const struct wd_secure_control_dispatch* d, uint64_t now, int timeout_ms, int progress);
#ifdef __cplusplus
}
#endif
