#pragma once
#include <stdint.h>
#include <stdbool.h>
#ifdef __cplusplus
extern "C" {
#endif

enum wd_cpu_role { WD_CPU_DISPLAY, WD_CPU_NETWORK, WD_CPU_ENCODER, WD_CPU_BACKGROUND };
unsigned wd_linux_worker_count(unsigned cores, unsigned quota, unsigned reserved, unsigned maximum);
unsigned wd_linux_encoder_count(void);
void     wd_linux_thread(enum wd_cpu_role role, unsigned index, const char* name);
struct wd_tcp_pressure {
    uint64_t sampled_ns;
    uint32_t unsent, rtt_us, retransmits, lowat;
    int      fd;
};
void wd_linux_tcp_sample(struct wd_tcp_pressure* p, int fd, uint64_t limit, uint64_t now_ns);
bool wd_linux_tcp_full(uint64_t pending, uint64_t unsent, uint64_t packet, uint64_t limit);
#ifdef __cplusplus
}
#endif
