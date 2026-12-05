#pragma once

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

struct wd_security_path;
struct wd_perf_secure_udp_result {
    uint64_t offered, admitted, completed, validated, elapsed_ns, wire_bytes;
    int send_buffer, receive_buffer;
};

/* Runs a bounded, authenticated probe phase. Return 77 when kernel rings
 * cannot be initialized, 1 on a failed phase, and 0 on complete delivery. */
int wd_perf_secure_udp_run(struct wd_security_path* sender, struct wd_security_path* receiver,
    int receiver_fd, uint32_t packets, uint32_t warmup, uint32_t batch, uint32_t wire_size,
    struct wd_perf_secure_udp_result* result);

#ifdef __cplusplus
}
#endif
