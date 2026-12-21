#include "../test_check.h"
#include "wd_gpu_capture.h"

#include <drm_fourcc.h>
#include <wayland-server-core.h>
#include <wlr/backend/headless.h>
#include <wlr/render/allocator.h>
#include <wlr/render/pixman.h>
#include <wlr/render/swapchain.h>
#include <wlr/types/wlr_buffer.h>

int main(void) {
    struct wl_display* display = wl_display_create();
    WD_TEST_CHECK(display);
    struct wlr_backend* backend = wlr_headless_backend_create(wl_display_get_event_loop(display));
    struct wlr_renderer* renderer = wlr_pixman_renderer_create();
    WD_TEST_CHECK(backend && renderer);
    struct wlr_allocator* allocator = wlr_allocator_autocreate(backend, renderer);
    WD_TEST_CHECK(allocator);
    struct wlr_drm_format_set formats = {0};
    WD_TEST_CHECK(wlr_drm_format_set_add(&formats, DRM_FORMAT_XRGB8888, DRM_FORMAT_MOD_INVALID));
    struct wlr_swapchain* chain = wlr_swapchain_create(allocator, 61, 17, wlr_drm_format_set_get(&formats, DRM_FORMAT_XRGB8888));
    wlr_drm_format_set_finish(&formats);
    WD_TEST_CHECK(chain);
    struct wlr_buffer* source = wlr_swapchain_acquire(chain);
    WD_TEST_CHECK(source && wlr_swapchain_has_buffer(chain, source));
    void* data;
    uint32_t fourcc;
    size_t stride;
    WD_TEST_CHECK(wlr_buffer_begin_data_ptr_access(source, WLR_BUFFER_DATA_PTR_ACCESS_WRITE, &data, &fourcc, &stride));
    ((uint8_t*)data)[16 * stride + 60 * 4] = 0x63;
    wlr_buffer_end_data_ptr_access(source);

    struct wd_gpu_capture capture = {0};
    struct wd_frame frame, clone;
    wd_frame_init(&frame);
    wd_frame_init(&clone);
    WD_TEST_CHECK(wd_gpu_capture_map_shm(&capture, source, &frame));
    WD_TEST_CHECK(wd_frame_clone(&clone, &frame));
    wlr_buffer_unlock(source);
    wd_frame_reset(&frame);
    wd_gpu_capture_reap(&capture);
    WD_TEST_CHECK(capture.buffer == source);
    struct wlr_buffer* next = wlr_swapchain_acquire(chain);
    WD_TEST_CHECK(next && next != source);
    WD_TEST_CHECK(!wd_gpu_capture_map_shm(&capture, next, &frame));
    wlr_buffer_unlock(next);
    wlr_swapchain_destroy(chain);
    WD_TEST_CHECK(wd_frame_cpu_data(&clone)[16 * clone.data.cpu.stride_bytes + 60 * 4] == 0x63);
    wd_frame_reset(&clone);
    wd_gpu_capture_reap(&capture);
    WD_TEST_CHECK(!capture.buffer);
    wlr_allocator_destroy(allocator);
    wlr_renderer_destroy(renderer);
    wlr_backend_destroy(backend);
    wl_display_destroy(display);
    return 0;
}
