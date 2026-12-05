#pragma once
#include <stdint.h>

/* Local, numeric-only snapshots. No wire identifiers, secrets, payloads,
 * endpoint addresses or untrusted strings. Counters are not security budgets.
 * Read on the serialized owner; never sample concurrently with packet I/O. */
struct wd_security_udp_metrics {
    uint64_t packets, plaintext_bytes, wire_bytes;
    uint64_t bad_tags, duplicate_drops, too_old_drops, invalid_drops, budget_drops, crypto_errors;
};
struct wd_security_udp_direction_metrics {
    struct wd_security_udp_metrics total;
    uint64_t                       rotations, last_promotion_ms, epoch_drops;
    uint32_t                       current_epoch;
};
struct wd_security_path_metrics {
    struct wd_security_udp_direction_metrics tx, rx;
    uint64_t                                 endpoint_drops;
};
struct wd_security_tls_metrics {
    uint64_t     sent_records, received_record_headers;
    uint64_t     sent_updates, received_updates;
    uint64_t     plaintext_written, plaintext_read;
    uint64_t     handshake_ms;
    unsigned int verified_channel;
};
struct wd_security_tcp_metrics {
    struct wd_security_tls_metrics tls;
    uint64_t                       socket_sent_bytes, socket_received_bytes, send_backpressure;
    int                            terminal_error;
};
struct wd_security_auth_metrics {
    uint64_t     submitted, matches, mismatches, errors, cancelled, rate_limited, queue_full;
    unsigned int occupied, running;
};
struct wd_security_session_metrics {
    uint64_t     control_admissions, control_replacements, auxiliary_admissions;
    uint64_t     pending_retirements, committed_retirements, capacity_rejections, stale_rejections;
    unsigned int pending, active_control;
};
struct wd_security_probe_metrics {
    uint64_t     packets, wire_bytes, duration_ns, selected_rate;
    unsigned int outstanding, selected_payload, finished;
};
static inline uint64_t wd_security_metric_add(uint64_t a, uint64_t b) {
    return a > UINT64_MAX - b ? UINT64_MAX : a + b;
}
static inline void wd_security_udp_metrics_add(struct wd_security_udp_metrics* a, const struct wd_security_udp_metrics* b) {
#define WD_METRIC_ADD(field) a->field = wd_security_metric_add(a->field, b->field)
    WD_METRIC_ADD(packets);
    WD_METRIC_ADD(plaintext_bytes);
    WD_METRIC_ADD(wire_bytes);
    WD_METRIC_ADD(bad_tags);
    WD_METRIC_ADD(duplicate_drops);
    WD_METRIC_ADD(too_old_drops);
    WD_METRIC_ADD(invalid_drops);
    WD_METRIC_ADD(budget_drops);
    WD_METRIC_ADD(crypto_errors);
#undef WD_METRIC_ADD
}
