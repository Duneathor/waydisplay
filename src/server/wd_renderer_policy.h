#pragma once

#include <stdbool.h>
#include <string.h>

/* Automatic encoding follows the actual compositor renderer. An explicit hardware
 * choice can still use a separate hardware encoder with a Pixman compositor. */
static inline const char* wd_renderer_video_encoder_backend(const char* requested, bool pixman) {
    if (!requested || requested[0] == '\0' || strcmp(requested, "auto") == 0)
    {
        return pixman ? "software" : "auto";
    }
    return requested;
}
