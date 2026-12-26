#pragma once
#include "waydisplay/wd_endpoint.h"
#include "wd_security_path.h"
#include "wd_security_telemetry.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Existing control START/RESULT frames are used, inside authenticated TLS.
 * The control owner permits one round per domain and rejects unsolicited or
 * duplicate reports. All operations use the same serialized network owner. */
uint16_t wd_security_probe_mtu_payload(uint32_t ipv4_mtu);
uint16_t wd_security_probe_fallback_payload(void);
uint16_t wd_security_probe_mtu_count(void);
uint16_t wd_security_probe_mtu_candidate(uint16_t index);

/* Server begins after START has been submitted and control ciphertext drained.
 * Caller schedules production UDP sends, preserving the MTU socket's DF mode.
 * No socket calls, waits or allocations in this interface. */
int wd_security_probe_begin(struct wd_security_path* path, uint64_t now_ns);
/* One caller-owned ticket per outstanding send (e.g. io_uring slot). Zero
 * initialize before use; do not copy or mutate a live ticket. Complete once
 * after the final kernel result, including cancellation. Retry only identical
 * ciphertext without completing the ticket. The path outlives all tickets. */
struct wd_security_probe_ticket {
    struct wd_security_path* owner;
    size_t                   wire_size;
    uint16_t                 index;
};
int wd_security_probe_seal(struct wd_security_path* path, uint8_t tile_size, uint64_t content_epoch, void* wire, size_t capacity,
                           size_t* written, struct wd_security_probe_ticket* ticket, uint64_t now_ns);
int wd_security_probe_complete(struct wd_security_probe_ticket* ticket, ssize_t sent);
/* Stop submission after duration, all candidates or a local send failure.
 * Stops new submissions immediately; returns -EAGAIN while completions remain.
 * A valid RESULT racing the final completions is retained by the control
 * owner and dispatched only after all tickets retire. Service control again
 * after completion, even without TCP readiness. */
int wd_security_probe_finish(struct wd_security_path* path);
/* Client receives actual UDP completion metadata; mutable wire storage is
 * decrypted in place. Count only fresh, authenticated, structurally valid
 * probes. No packet storage or extra copies. */
int wd_security_probe_receive(struct wd_security_path* path, int fd, const struct wd_endpoint* source, void* wire, size_t size,
                              uint64_t now_ns);
/* Client report is ready after the receive deadline, or all MTU candidates.
 * Returns an owned serialized protocol frame. Queue using control_queue;
 * retry if busy. Throughput count uses unique crypto packet numbers, not
 * the repeating legacy fragment IDs. */
int      wd_security_probe_report(struct wd_security_path* path, uint64_t now_ns, struct wd_buffer** frame);
uint64_t wd_security_probe_deadline_ns(struct wd_security_path* path);
/* Server selection after validated RESULT. Defaults are conservative when
 * no round took place (e.g. optional MTU path failed). Rate is UDP wire bytes
 * per second, including the security envelope but excluding IP/UDP headers. */
uint16_t wd_security_probe_selected_payload(const struct wd_security_control* control);
uint64_t wd_security_probe_selected_rate(const struct wd_security_control* control);
/* Client MTU receive timing for the existing retransmit-grace policy.
 * Only unique authenticated candidates contribute; population variance in
 * ns squared, mean in ns, adjusted by the existing probe startup grace.
 * Zero samples means use the configured default grace. */
struct wd_security_probe_timing {
    uint32_t samples;
    double   mean_ns, variance_ns2;
};
void wd_security_probe_mtu_timing(const struct wd_security_control* control, struct wd_security_probe_timing* out);

/* Local successful send completions (server) or fresh validated receives
 * (client). Duration spans START to committed RESULT, not just send time. */
void wd_security_probe_get_metrics(const struct wd_security_control* control, enum wd_security_udp_domain domain,
                                   struct wd_security_probe_metrics* out);

#ifdef __cplusplus
}
#endif
