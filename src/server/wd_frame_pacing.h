#pragma once

#include <stdbool.h>
#include <stdint.h>

/* now_ns and stored deadlines use one monotonic clock domain. All operations
 * on a pacing state require external serialization. */
struct wd_frame_pacing_state {
    uint64_t next_deadline_ns;
    uint64_t last_admitted_ns;
    uint16_t capture_fps;
};

uint16_t wd_frame_rate_normalize_client_request(uint16_t requested_fps);
uint32_t wd_frame_service_interval_ms(uint16_t capture_fps, uint32_t minimum_ms, uint32_t maximum_ms);
void     wd_frame_pacing_reset(struct wd_frame_pacing_state* state);
bool     wd_frame_pacing_due(struct wd_frame_pacing_state* state, uint64_t now_ns, uint16_t capture_fps);

bool wd_frame_pacing_admit(struct wd_frame_pacing_state* state, uint64_t now_ns, uint16_t fps, bool interactive);
