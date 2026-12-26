#pragma once
#include "waydisplay/wd_endpoint.h"
#include "wd_security_probe.h"

/* Owned by the authenticated control connection, not a replaceable socket.
 * The MTU candidate list is bounded by the existing uint8 fragment index. */
struct wd_security_probe_round {
    uint64_t token, start_ns, deadline_ns, report_deadline_ns, bytes, report_ns;
    uint32_t packets, outstanding;
    uint16_t count, payload, next, largest, selected;
    uint64_t sent_mask, received_mask, rate;
    double   mean_ns, timing_m2;
    uint8_t  session;
    int      started, sending, stopping, finished, reported;
};
/* Normalize a peer's claimed results against local send completions. */
uint16_t wd_security_probe_clamp_mtu(uint64_t sent_mask, uint16_t claimed);
void     wd_security_probe_clamp_throughput(uint16_t payload, uint32_t sent, struct wd_throughput_probe_result_payload* report);
struct wd_security_probe_round*       wd_security_control_probe_round(struct wd_security_control* c, enum wd_security_udp_domain domain);
const struct wd_security_probe_round* wd_security_control_probe_round_const(const struct wd_security_control* c,
                                                                            enum wd_security_udp_domain       domain);
struct wd_security_probe_round*       wd_security_path_probe_round(struct wd_security_path* path, int server);
int                                   wd_security_path_probe_send_ready(struct wd_security_path* path);
int wd_security_path_probe_seal(struct wd_security_path* path, const void* plain, size_t size, void* wire, size_t capacity, size_t* written,
                                uint64_t now_ms);
int wd_security_path_probe_open(struct wd_security_path* path, int fd, const struct wd_endpoint* source, void* wire, size_t size,
                                size_t* written, uint64_t now_ms);
/* Validate without side effects on queue admission; commit only when the
 * frame is consumed by TLS or received from TLS. Incoming server reports
 * are normalized before dispatch. */
int wd_security_probe_control_check(struct wd_security_control* c, uint16_t type, const void* payload, uint64_t now_ns, int outgoing);
/* Called only after a validated report returned -EAGAIN: stop further
 * submission, retain the report until all send completions retire. */
void wd_security_probe_control_defer(struct wd_security_control* c, uint16_t type);
void wd_security_probe_control_note(struct wd_security_control* c, uint16_t type, const void* payload, uint64_t now_ns,
                                    void* received_payload);

void wd_security_probe_round_get_metrics(const struct wd_security_probe_round* r, struct wd_security_probe_metrics* out);
