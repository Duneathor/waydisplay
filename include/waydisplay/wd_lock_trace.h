#pragma once

#ifdef WD_LOCK_TRACING
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum wd_trace_lock {
    WD_LOCK_NETWORK, WD_LOCK_ENCODE_POOL, WD_LOCK_FRAME_WORKER, WD_LOCK_VIDEO_WORKER, WD_LOCK_VIDEO_ENCODER,
    WD_LOCK_REMOTE_CONTENT, WD_LOCK_TILE_PRESENT, WD_LOCK_PRESENT, WD_LOCK_FRAMEBUFFER, WD_LOCK_GENERATION,
    WD_LOCK_RETX, WD_LOCK_CONFIG, WD_LOCK_UDP_PROCESSING, WD_LOCK_DIRTY_RECT, WD_LOCK_VIDEO_FRAME,
    WD_LOCK_TILE_PRESENT_RECYCLE, WD_LOCK_INPUT_TIMESTAMP, WD_LOCK_TILE_REASSEMBLY_TIMEOUT, WD_LOCK_COUNT
};

enum wd_trace_event {
    WD_TRACE_TIMER_LATE, WD_TRACE_POOL_DISPATCH, WD_TRACE_COMPLETION, WD_TRACE_PRESENT, WD_TRACE_PRESENT_GAP,
    WD_TRACE_TEXTURE_UPLOAD, WD_TRACE_ENCODE_JOB, WD_TRACE_EVENT_COUNT
};

void wd_trace_register(enum wd_trace_lock id, void* mutex);
void wd_trace_span(enum wd_trace_event event, uint64_t start, uint64_t end);

#ifdef __cplusplus
}
#endif
#else
#define wd_trace_register(id, mutex) ((void)0)
#define wd_trace_span(event, start, end) ((void)0)
#endif
