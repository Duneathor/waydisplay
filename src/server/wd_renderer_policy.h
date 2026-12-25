#pragma once

#include <stdbool.h>
#include <string.h>

/* A failed GPU output can still have a working independent video engine.
 * Pixman supplies CPU frames, so auto can try hardware uploads, then software.
 * Keep ordinary Pixman startup free of hardware probes. */
static inline const char* wd_renderer_video_encoder_backend(const char* requested, bool pixman, bool gpu_output_failed) {
    if (!requested || requested[0] == '\0' || strcmp(requested, "auto") == 0)
    {
        return pixman && !gpu_output_failed ? "software" : "auto";
    }
    return requested;
}
