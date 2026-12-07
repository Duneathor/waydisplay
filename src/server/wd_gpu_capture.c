#include "wd_gpu_capture.h"

#include <stddef.h>
#include <wlr/render/dmabuf.h>
#include <wlr/types/wlr_buffer.h>

static void gpu_capture_complete(void* data, uint8_t* bytes, size_t size) {
    (void)bytes;
    (void)size;
    struct wd_gpu_capture* capture = data;
    atomic_store_explicit(&capture->in_use, false, memory_order_release);
}

void wd_gpu_capture_reap(struct wd_gpu_capture* capture) {
    if (capture->buffer && !atomic_load_explicit(&capture->in_use, memory_order_acquire))
    {
        wlr_buffer_unlock(capture->buffer);
        capture->buffer = NULL;
    }
}

bool wd_gpu_capture_export_wlr_buffer(struct wd_gpu_capture* capture, struct wlr_buffer* buffer, uint64_t pts_usec,
                                      struct wd_frame* out_frame) {
    if (!buffer || !out_frame || capture->buffer)
    {
        return false;
    }

    struct wlr_dmabuf_attributes attributes;
    if (!wlr_buffer_get_dmabuf(buffer, &attributes))
    {
        return false;
    }

    bool ok = false;
    if (attributes.width > 0 && attributes.height > 0 && attributes.n_planes > 0 && attributes.n_planes <= (int)WD_FRAME_MAX_PLANES)
    {
        struct wd_frame_drm_plane planes[WD_FRAME_MAX_PLANES];
        for (int i = 0; i < attributes.n_planes; ++i)
        {
            planes[i].fd       = attributes.fd[i];
            planes[i].stride   = attributes.stride[i];
            planes[i].offset   = attributes.offset[i];
            planes[i].modifier = attributes.modifier;
        }

        ok = wd_frame_set_drm_prime_dup(out_frame, (uint32_t)attributes.width, (uint32_t)attributes.height, attributes.format, pts_usec,
                                        planes, (uint32_t)attributes.n_planes);
    }

    if (!ok)
    {
        return false;
    }

    struct wd_buffer* lifetime = wd_buffer_wrap(NULL, 0, gpu_capture_complete, capture);
    if (!lifetime)
    {
        wd_frame_reset(out_frame);
        return false;
    }

    capture->buffer = wlr_buffer_lock(buffer);
    atomic_store_explicit(&capture->in_use, true, memory_order_relaxed);
    out_frame->data.drm.lifetime = lifetime;
    return true;
}
