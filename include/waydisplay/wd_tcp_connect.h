#pragma once

#include "waydisplay/wd_endpoint.h"
#include "waydisplay/wd_config.h"

#include <netinet/in.h>
#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Four auxiliary channels share a single connection deadline. Control and
 * selection recovery use the same machinery with a single entry. */
#define WD_TCP_CONNECT_BATCH_MAX 4u

struct wd_tcp_connect_request {
    const char* label;
    uint16_t    message_type; /* zero: connect only */
    const void* payload;      /* borrowed until batch returns */
    uint32_t    payload_size;
    bool        required;
    int         fd;    /* output: owned blocking fd or -1 */
    int         error; /* output: positive errno on failure */
};

typedef bool (*wd_tcp_connect_configure_fn)(int fd, const char* label);

/* RTT is the negotiated link estimate in milliseconds; zero uses the
 * compiled default. Server allowance includes delivery of SERVER_CONFIG. */
uint64_t wd_tcp_aux_connect_timeout_ns(uint16_t rtt_ms);
uint64_t wd_tcp_aux_accept_timeout_ns(uint16_t rtt_ms);

/* Starts all sockets before waiting for any. Connect and complete hello
 * writes share one absolute deadline. The optional control fd is borrowed
 * for hangup detection only; no control bytes are consumed. On required
 * failure, all batch fds are closed; optional failures are independent.
 * Caller owns successful fds, and must not publish them until its remaining
 * local setup succeeds. No threads, heap allocation, or application reads. */
bool wd_tcp_connect_batch(const struct wd_endpoint* peer, struct wd_tcp_connect_request* requests, size_t count, uint64_t timeout_ns,
                          int control_fd, wd_tcp_connect_configure_fn configure);

#ifdef __cplusplus
}
#endif
