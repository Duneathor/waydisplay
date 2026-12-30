#pragma once

#include "waydisplay/wd_frame.h"

#include "wd_readback_regions.h"
#include <stdbool.h>
#include <sys/types.h>
#include <stdatomic.h>
#include <stdint.h>

struct wd_dma_map {
    uint8_t* address;
    size_t   length;
    dev_t    device;
    ino_t    inode;
    int      retained_fd;
};
struct wd_dma_cache {
    struct wd_dma_map slots[3];
    unsigned          next;
    uint32_t          width, height;
};
void wd_dma_cache_release(struct wd_dma_cache* cache);

struct wlr_buffer;
struct wlr_output_state;

struct wd_gpu_capture {
    struct wlr_buffer* buffer;
    atomic_bool         in_use;
    struct wd_dma_cache shm_maps;
};

/* Only the compositor thread may acquire or release the wlroots buffer. */
void wd_gpu_capture_reap(struct wd_gpu_capture* capture);

/* Export one wlroots render buffer into an owned DRM PRIME frame. out_frame
 * must already have been initialized with wd_frame_init(); on success its prior
 * contents are released and replaced. All plane FDs in out_frame are independent
 * duplicates. The attributes returned by wlr_buffer_get_dmabuf() are borrowed
 * from wlroots and remain owned by the source wlr_buffer. */
bool wd_gpu_capture_export_wlr_buffer(struct wd_gpu_capture* capture, struct wlr_buffer* buffer, uint64_t pts_usec,
                                      struct wd_frame* out_frame);

/* Retain a compositor-owned Pixman swapchain buffer for worker readback.
 * The compositor may reuse the mapping after the final frame reference is released. */
bool wd_gpu_capture_map_shm(struct wd_gpu_capture* capture, struct wlr_buffer* buffer, struct wd_frame* frame);

/* Acquire on the compositor, read on the worker with no wlroots or graphics
 * context calls. Publish scratch only after a successful end of CPU access. */
bool wd_gpu_capture_retain_linear(struct wd_gpu_capture* capture, struct wlr_output_state* state, struct wd_frame* frame);
bool wd_gpu_capture_read_linear(struct wd_dma_cache* cache, const struct wd_frame* frame, uint32_t* scratch, size_t bytes, uint32_t width,
                                uint32_t height, const struct wd_readback_region* regions, size_t count);
