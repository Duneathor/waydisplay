#pragma once

#include "waydisplay/wd_endpoint.h"
#include "waydisplay/wd_config.h"
#include "waydisplay/wd_net.h"

#if WD_SECURITY_BACKEND_BUILT
#include "../security/wd_security_lite.h"
#endif
#include <netinet/in.h>
#include <poll.h>

/* Owned only by the server network thread. A pending socket is never
 * published to the session or its asynchronous senders. */
struct wd_pending_connection {
    int                  fd;
    struct wd_endpoint   peer;
    uint64_t             deadline_ns;
    struct wd_tcp_reader reader;
    struct wd_tcp_message hello;
#if WD_SECURITY_BACKEND_BUILT
    struct wd_lite_exchange exchange;
#endif
};

struct wd_connection_admission {
    struct wd_pending_connection entries[WD_NET_PENDING_CONNECTIONS];
#if WD_SECURITY_BACKEND_BUILT
    struct wd_security_lite* lite;
#endif
    size_t                       count;
    uint64_t                     accept_retry_ns;
    /* Set before accepting any sockets. Each entry captures an absolute deadline. */
    uint64_t frame_lifetime_ns;
};

/* Return true to take ownership of fd. Message and peer are borrowed only
 * for this call. The fd has its original blocking-stream semantics restored.
 * The callback must not mutate the admission pool or wait for network data. */
typedef bool (*wd_admission_ready_fn)(void* context, int fd, const struct wd_endpoint* peer, const struct wd_tcp_message* message);

void wd_admission_init(struct wd_connection_admission* pool);
void wd_admission_clear(struct wd_connection_admission* pool);
/* Snapshot: listener first, then occupied slots in slot order. Do not mutate
 * the pool between building this poll set and servicing its results. */
nfds_t wd_admission_pollfds(const struct wd_connection_admission* pool, int listen_fd, uint64_t now_ns, struct pollfd* pfds);
int    wd_admission_timeout_ms(const struct wd_connection_admission* pool, uint64_t now_ns, int timeout_ms);
/* Advances each ready candidate once and accepts a bounded batch. No waits.
 * Returns false for a terminal listener event; the caller owns the listener. */
bool wd_admission_service(struct wd_connection_admission* pool, const struct pollfd* pfds, uint64_t now_ns, uint32_t max_payload,
                          wd_admission_ready_fn ready, void* context);
