#pragma once

#include "waydisplay/wd_frame.h"

#include <stdbool.h>
#include <stdint.h>

#define WD_DRM_FOURCC_XRGB8888 0x34325258u
#define WD_DRM_FOURCC_ARGB8888 0x34325241u

enum wd_video_gpu_capture_eligibility {
    WD_GPU_CAPTURE_ELIGIBLE,
    WD_GPU_CAPTURE_INVALID_FRAME,
    WD_GPU_CAPTURE_DIMENSIONS,
    WD_GPU_CAPTURE_PLANES,
    WD_GPU_CAPTURE_FORMAT,
    WD_GPU_CAPTURE_STRIDE,
    WD_GPU_CAPTURE_FENCE,
    WD_GPU_CAPTURE_ELIGIBILITY_COUNT,
};

static inline enum wd_video_gpu_capture_eligibility wd_video_gpu_capture_frame_eligibility(
    const struct wd_frame* frame, uint32_t width, uint32_t height) {
    if (!frame || !wd_frame_valid(frame) || frame->storage != WD_FRAME_STORAGE_DRM_PRIME)
    {
        return WD_GPU_CAPTURE_INVALID_FRAME;
    }
    if (frame->width != width || frame->height != height)
    {
        return WD_GPU_CAPTURE_DIMENSIONS;
    }
    if (frame->data.drm.plane_count != 1)
    {
        return WD_GPU_CAPTURE_PLANES;
    }
    if (frame->fourcc != WD_DRM_FOURCC_XRGB8888 && frame->fourcc != WD_DRM_FOURCC_ARGB8888)
    {
        return WD_GPU_CAPTURE_FORMAT;
    }

    const struct wd_frame_drm_plane* plane = &frame->data.drm.planes[0];
    return plane->stride >= (uint64_t)width * 4u ? WD_GPU_CAPTURE_ELIGIBLE : WD_GPU_CAPTURE_STRIDE;
}
