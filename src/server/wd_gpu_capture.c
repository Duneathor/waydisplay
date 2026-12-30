#include "wd_gpu_capture.h"

#include "wd_readback_pixels.h"
#include "waydisplay/wd_config.h"

#include <drm_fourcc.h>
#include <errno.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>
#include <linux/dma-buf.h>
#include <sys/ioctl.h>
#include <wlr/render/drm_syncobj.h>
#include <wlr/types/wlr_output.h>
#include <stddef.h>
#include <sys/mman.h>
#include <sys/stat.h>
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

static uint8_t* map_linear(struct wd_dma_cache* cache, int fd, const struct stat* st, size_t length);

bool wd_gpu_capture_map_shm(struct wd_gpu_capture* capture, struct wlr_buffer* buffer, struct wd_frame* frame) {
    struct wlr_shm_attributes shm;
    if (capture->buffer || !wlr_buffer_get_shm(buffer, &shm) || shm.width <= 0 || shm.height <= 0 ||
        (shm.format != DRM_FORMAT_XRGB8888 && shm.format != DRM_FORMAT_ARGB8888) ||
        shm.stride <= 0 || (uint64_t)shm.stride < (uint64_t)shm.width * 4 || shm.offset < 0)
    {
        return false;
    }

    const uint64_t last_row = (uint64_t)(shm.height - 1) * shm.stride + (uint64_t)shm.width * 4;
    struct stat st;
    if ((uint64_t)shm.offset > SIZE_MAX || last_row > SIZE_MAX - (size_t)shm.offset ||
        fstat(shm.fd, &st) < 0 || st.st_size < shm.offset || last_row > (uint64_t)(st.st_size - shm.offset))
    {
        return false;
    }

    const size_t length = (size_t)shm.offset + last_row;
    // Only compositor-owned swapchain buffers reach this path. capture->buffer
    // excludes eviction until the worker releases its last frame reference.
    struct wd_dma_cache* cache = &capture->shm_maps;
    if (cache->width != (uint32_t)shm.width || cache->height != (uint32_t)shm.height)
    {
        wd_dma_cache_release(cache);
        cache->width  = shm.width;
        cache->height = shm.height;
    }
    uint8_t* mapping = map_linear(cache, shm.fd, &st, length);
    if (!mapping)
    {
        return false;
    }

    struct wd_buffer* storage = wd_buffer_wrap(mapping, length, gpu_capture_complete, capture);
    if (!storage)
    {
        return false;
    }

    capture->buffer = wlr_buffer_lock(buffer);
    atomic_store_explicit(&capture->in_use, true, memory_order_relaxed);
    const bool ok = wd_frame_set_cpu_xrgb8888(frame, storage, shm.offset, shm.width, shm.height, shm.stride, shm.format, 0);
    wd_buffer_release(storage);
    if (!ok)
    {
        wd_gpu_capture_reap(capture);
    }
    return ok;
}

bool wd_gpu_capture_retain_linear(struct wd_gpu_capture* capture, struct wlr_output_state* state, struct wd_frame* frame) {
    struct wlr_dmabuf_attributes attr;
    if (capture->buffer || !wlr_buffer_get_dmabuf(state->buffer, &attr) || attr.modifier != DRM_FORMAT_MOD_LINEAR ||
        attr.n_planes != 1 || (attr.format != DRM_FORMAT_XRGB8888 && attr.format != DRM_FORMAT_ARGB8888) ||
        !wd_gpu_capture_export_wlr_buffer(capture, state->buffer, 0, frame))
    {
        return false;
    }

    /* DMA_BUF_IOCTL_SYNC handles cache coherency, not producer completion.
     * Snapshot prior writes while we hold the compositor buffer. */
    if (state->wait_timeline)
    {
        frame->data.drm.acquire_fence_fd = wlr_drm_syncobj_timeline_export_sync_file(state->wait_timeline, state->wait_point);
    }
    else
    {
        struct dma_buf_export_sync_file fence = {.flags = DMA_BUF_SYNC_READ, .fd = -1};
        if (ioctl(attr.fd[0], DMA_BUF_IOCTL_EXPORT_SYNC_FILE, &fence) == 0)
        {
            frame->data.drm.acquire_fence_fd = fence.fd;
        }
    }
    if (frame->data.drm.acquire_fence_fd >= 0)
    {
        return true;
    }
    wd_frame_reset(frame);
    wd_gpu_capture_reap(capture);
    return false;
}

static bool sync_cpu_read(int fd, uint64_t phase) {
    struct dma_buf_sync sync = {.flags = DMA_BUF_SYNC_READ | phase};
    int rc;
    do
    {
        rc = ioctl(fd, DMA_BUF_IOCTL_SYNC, &sync);
    } while (rc < 0 && errno == EINTR);
    return rc == 0;
}

void wd_dma_cache_release(struct wd_dma_cache* cache) {
    for (unsigned i = 0; i < 3; ++i)
    {
        struct wd_dma_map* slot = &cache->slots[i];
        if (slot->address)
        {
            munmap(slot->address, slot->length);
            close(slot->retained_fd);
        }
    }
    *cache = (struct wd_dma_cache){0};
}

// Pin the exported file too, since drivers can substitute a backing file in the VMA.
// Compare device/inode and mapped span,
// never a recycled integer fd. Each cache has a single owner.
static uint8_t* map_linear(struct wd_dma_cache* cache, int fd, const struct stat* st, size_t length) {
    for (unsigned i = 0; i < 3; ++i)
    {
        struct wd_dma_map* slot = &cache->slots[i];
        if (slot->address && slot->device == st->st_dev && slot->inode == st->st_ino && slot->length == length)
            return slot->address;
    }
    uint8_t* mapping = mmap(NULL, length, PROT_READ, MAP_SHARED, fd, 0);
    if (mapping == MAP_FAILED)
        return NULL;
    int retained_fd = fcntl(fd, F_DUPFD_CLOEXEC, 0);
    if (retained_fd < 0)
    {
        munmap(mapping, length);
        return NULL;
    }
    struct wd_dma_map* slot = &cache->slots[cache->next++ % 3];
    if (slot->address)
    {
        munmap(slot->address, slot->length);
        close(slot->retained_fd);
    }
    *slot = (struct wd_dma_map){mapping, length, st->st_dev, st->st_ino, retained_fd};
    return mapping;
}

bool wd_gpu_capture_read_linear(struct wd_dma_cache* cache, const struct wd_frame* frame, uint32_t* scratch, size_t bytes, uint32_t width,
                                uint32_t height, const struct wd_readback_region* regions, size_t count) {
    if (!wd_frame_valid(frame) || frame->storage != WD_FRAME_STORAGE_DRM_PRIME || frame->data.drm.plane_count != 1 ||
        frame->data.drm.acquire_fence_fd < 0 || (frame->fourcc != DRM_FORMAT_XRGB8888 && frame->fourcc != DRM_FORMAT_ARGB8888))
    {
        return false;
    }
    const struct wd_frame_drm_plane* plane = &frame->data.drm.planes[0];
    const uint64_t row_bytes = (uint64_t)frame->width * 4;
    if (plane->modifier != DRM_FORMAT_MOD_LINEAR || row_bytes > plane->stride)
    {
        return false;
    }
    const uint64_t length = (uint64_t)(frame->height - 1) * plane->stride + plane->offset + row_bytes;
    struct stat st;
    if (length > SIZE_MAX || fstat(plane->fd, &st) < 0 || st.st_size <= 0 || length > (uint64_t)st.st_size ||
        !wd_frame_wait_acquire(frame, WD_CAPTURE_FENCE_TIMEOUT_MS))
    {
        return false;
    }

    if (!cache || !scratch || !width || !height || width > bytes / sizeof(*scratch) / height)
        return false;
    if (cache->width != width || cache->height != height)
    {
        wd_dma_cache_release(cache);
        cache->width  = width;
        cache->height = height;
    }
    uint8_t* mapping = map_linear(cache, plane->fd, &st, (size_t)length);
    if (!mapping)
    {
        return false;
    }
    bool ok = sync_cpu_read(plane->fd, DMA_BUF_SYNC_START);
    if (ok)
    {
        if (count)
        {
            ok = wd_readback_copy_regions(scratch, width, height, mapping + plane->offset, plane->stride, frame->width, frame->height,
                                          regions, count);
        }
        else
        {
            ok = wd_readback_copy_pixels(scratch, bytes, width, height, mapping + plane->offset, plane->stride, frame->width, frame->height,
                                         WD_READBACK_RGB8888);
        }
        if (!sync_cpu_read(plane->fd, DMA_BUF_SYNC_END))
        {
            ok = false;
        }
    }
    if (!ok)
        wd_dma_cache_release(cache);
    return ok;
}
