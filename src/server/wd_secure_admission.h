#pragma once
#include "../security/wd_secure_control_dispatch.h"
#include "../security/wd_security_runtime.h"
#include "../security/wd_security_session.h"

#include <poll.h>

/* Single network-thread owner. Listener, runtime and registry are borrowed.
 * Route by negotiated TLS ALPN. The originating control generation is
 * captured at accept for auxiliary candidates. The caller services committed
 * controls and auxiliary channels separately, by registry handle.
 * Never attach this owner to a plaintext listener or raw socket sender. */
#define WD_SECURE_ADMISSION_POLL_CAPACITY (2u + WD_SECURITY_PENDING_CONNECTIONS)
struct wd_secure_admission_slot {
    wd_security_handle             handle, parent;
    uint32_t                       source;
    enum wd_security_channel_class channel;
};
struct wd_secure_admission {
    struct wd_security_runtime*          runtime;
    struct wd_security_session_registry* registry;
    int                                  listener;
    uint64_t                             retry_ns;
    bool                                 progress;
    struct wd_secure_admission_slot      slots[WD_SECURITY_PENDING_CONNECTIONS];
};
int    wd_secure_admission_init(struct wd_secure_admission* a, int listener, struct wd_security_runtime* runtime,
                                struct wd_security_session_registry* registry);
void   wd_secure_admission_clear(struct wd_secure_admission* a);
nfds_t wd_secure_admission_pollfds(const struct wd_secure_admission* a, uint64_t now,
                                   struct pollfd pfds[WD_SECURE_ADMISSION_POLL_CAPACITY]);
int    wd_secure_admission_timeout(const struct wd_secure_admission* a, uint64_t now, int timeout_ms);
/* Call after poll, including timeout, and once before first poll. Only the
 * first two poll entries are consumed; candidates are stepped fairly once
 * per turn even on worker-only wakes. No application messages are dispatched. */
int wd_secure_admission_service(struct wd_secure_admission* a, const struct pollfd* pfds, uint64_t now);

/* Poll owner for the secure server network loop. The caller owns application
 * state, the listener, runtime and registry. On generation change, prepare
 * the new application context before receiving any frame; never reenter the
 * registry from callbacks. Wake fd is borrowed and serviced by the caller. */
struct wd_secure_server_loop {
    struct wd_secure_admission           admission;
    struct wd_secure_control_negotiation control;
    int                                  progress;
};
typedef int (*wd_secure_server_generation_fn)(void* context, wd_security_handle generation);
int wd_secure_server_loop_init(struct wd_secure_server_loop* loop, int listener, struct wd_security_runtime* runtime,
                               struct wd_security_session_registry* registry);
/* Clear pending admission/negotiation storage. Registry still owns committed control. */
void wd_secure_server_loop_clear(struct wd_secure_server_loop* loop);
/* One poll and fair service turn. A failed committed control is retired, not
 * a listener failure. Returns negative errno on listener/poll failure; wake
 * readiness is returned separately, before application dispatch. Caller drains
 * wake fd and checks stop, then calls again if continuing. */
int wd_secure_server_loop_turn(struct wd_secure_server_loop* loop, int wake_fd, int timeout_ms, short* wake_events,
                               wd_secure_server_generation_fn generation, wd_secure_control_receive_fn receive,
                               wd_secure_control_drain_fn drain, void* context);
