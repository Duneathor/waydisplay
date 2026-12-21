#pragma once

#include <stdint.h>

/* Local capability snapshot, never serialized as a struct. */
struct wd_video_caps {
    uint32_t codecs;
    uint32_t hardware;
    uint8_t  cpus;
};

static inline uint8_t wd_video_cpu_bucket(int cpus) {
    return cpus >= 8 ? 8 : cpus >= 4 ? 4 : cpus >= 2 ? 2 : cpus == 1 ? 1 : 0;
}
