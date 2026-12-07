#include "video_gpu_capture_policy.h"
#include "video_gpu_capture_runtime_policy.h"
#include "waydisplay/wd_tile.h"
#include "waydisplay/wd_time.h"
#include "wd_gpu_capture.h"
#include "wd_readback_pixels.h"
#include "wd_readback_regions.h"
#include "wd_server_internal.h"
#include "wd_stream_pipeline_internal.h"

#include <drm_fourcc.h>
#include <string.h>
#include <wlr/render/pixman.h>
#include <wlr/types/wlr_buffer.h>
#include <wlr/types/wlr_damage_ring.h>

static bool readback_buffer_data_ptr_xrgb8888(struct wd_server* server, struct wlr_buffer* buffer, uint32_t* destination) {
    if (!server || !buffer || !destination)
    {
        return false;
    }

    void*    data   = NULL;
    uint32_t format = 0;
    size_t   stride = 0;

    if (!wlr_buffer_begin_data_ptr_access(buffer, WLR_BUFFER_DATA_PTR_ACCESS_READ, &data, &format, &stride))
    {
        return false;
    }

    enum wd_readback_pixel_layout layout;
    switch (format)
    {
    case DRM_FORMAT_XRGB8888:
    case DRM_FORMAT_ARGB8888:
        layout = WD_READBACK_RGB8888;
        break;

    case DRM_FORMAT_XBGR8888:
    case DRM_FORMAT_ABGR8888:
        layout = WD_READBACK_BGR8888;
        break;

    default: {
        static uint64_t last_log_ns = 0;
        uint64_t        now         = wd_now_ns();

        if (wd_log_rate_limit_should_log(&last_log_ns, now, WD_LOG_RATE_LIMIT_INTERVAL_NS))
        {
            WD_LOG_ERROR("data-ptr readback unsupported DRM format 0x%08x", format);
        }
        wlr_buffer_end_data_ptr_access(buffer);
        return false;
    }
    }

    const bool ok = wd_readback_copy_pixels(destination, server->framebuffer_bytes, server->display_width, server->display_height, data,
                                            stride, buffer->width, buffer->height, layout);
    wlr_buffer_end_data_ptr_access(buffer);
    return ok;
}

static void merge_wlroots_output_damage(struct wd_server* server, struct wlr_output_state* state) {
    if (!server || !state)
    {
        return;
    }

    if ((state->committed & WLR_OUTPUT_STATE_DAMAGE) == 0)
    {
        /* A rendered buffer without an explicit damage region must be treated
         * as a complete replacement. */
        wd_server_mark_scene_dirty(server);
        return;
    }

    int                   rect_count = 0;
    const pixman_box32_t* rects      = pixman_region32_rectangles(&state->damage, &rect_count);
    for (int i = 0; i < rect_count; ++i)
    {
        const int width  = rects[i].x2 - rects[i].x1;
        const int height = rects[i].y2 - rects[i].y1;
        if (width > 0 && height > 0)
        {
            wd_server_mark_rect_dirty(server, rects[i].x1, rects[i].y1, width, height);
        }
    }
}

enum wd_render_result wd_render_scene_and_readback_xrgb8888(struct wd_server* server) {
    if (server)
    {
        server->framebuffer_refreshed_by_render = false;
    }
    if (!server || !server->scene_output || !server->output || !server->renderer || !server->framebuffer_xrgb8888 ||
        !server->framebuffer_readback_xrgb8888)
    {
        return WD_RENDER_RESULT_ERROR;
    }

    wd_frame_reset(&server->captured_video_frame);
    wd_gpu_capture_reap(&server->gpu_capture);

    struct wlr_output_state state;
    wlr_output_state_init(&state);

    enum wd_render_result result            = WD_RENDER_RESULT_ERROR;
    bool                  built_state       = false;
    bool                  cpu_capture_ready = false;

#if WAYDISPLAY_LOG_LEVEL >= WD_LOG_LEVEL_VALUE_STATS
    const bool capture_profile = wd_log_would_log(WD_LOG_LEVEL_STATS);
    uint64_t   build_start_ns  = capture_profile ? wd_now_ns() : 0;
#endif
    bool built = wlr_scene_output_build_state(server->scene_output, &state, NULL);
#if WAYDISPLAY_LOG_LEVEL >= WD_LOG_LEVEL_VALUE_STATS
    if (capture_profile)
        wd_compositor_capture_scene_build(&server->compositor_capture, wd_now_ns() - build_start_ns);
#endif
    if (!built)
    {
        static uint64_t last_log_ns = 0;
        uint64_t        now         = wd_now_ns();

        if (wd_log_rate_limit_should_log(&last_log_ns, now, WD_LOG_RATE_LIMIT_INTERVAL_NS))
        {
            WD_LOG_ERROR("wlr_scene_output_build_state failed");
        }

        goto out;
    }

    built_state = true;

    if (!(state.committed & WLR_OUTPUT_STATE_BUFFER) || state.buffer == NULL)
    {
        /*
         * No scene damage was rendered for this output state. This is not a
         * readback failure: callers must distinguish an idle scene from a
         * renderer/backend error so they do not break the frame-callback loop.
         */
        result = WD_RENDER_RESULT_IDLE;
        goto commit_only;
    }

    merge_wlroots_output_damage(server, &state);

    /* Once the configured video backend can import DRM PRIME, video ownership
     * no longer needs a CPU framebuffer snapshot. Export independent plane FDs
     * before committing the wlroots output state. Tile ownership and every
     * unsupported GPU path continue through the existing CPU readback below. */
    /* Keep at most one swapchain buffer pinned. Use CPU capture while the
     * encoder still owns the previous GPU snapshot. */
    const bool gpu_capture_requested = !server->gpu_capture.buffer && !wlr_renderer_is_pixman(server->renderer) &&
                                       wd_stream_video_gpu_capture_needed(server);
    if (gpu_capture_requested)
    {
        pthread_mutex_lock(&server->net.lock);
        server->net.stats.video_gpu_capture_attempts++;
        pthread_mutex_unlock(&server->net.lock);

        if (wd_gpu_capture_export_wlr_buffer(&server->gpu_capture, state.buffer, 0, &server->captured_video_frame))
        {
            pthread_mutex_lock(&server->net.lock);
            server->net.stats.video_gpu_export_success++;
            pthread_mutex_unlock(&server->net.lock);

            if (wd_video_gpu_capture_frame_eligible(&server->captured_video_frame, server->display_width, server->display_height))
            {
                result = WD_RENDER_RESULT_FRAME;
                goto commit_only;
            }

            pthread_mutex_lock(&server->net.lock);
            server->net.stats.video_gpu_frame_ineligible++;
            pthread_mutex_unlock(&server->net.lock);
            wd_frame_reset(&server->captured_video_frame);
        }
        else
        {
            const uint64_t failure_ns = wd_now_ns();
            pthread_mutex_lock(&server->net.lock);
            server->net.stats.video_gpu_export_failed++;
            server->net.video_gpu_capture_backoff_until_ns =
                wd_video_gpu_capture_backoff_after_failure(server->net.video_gpu_capture_backoff_until_ns, failure_ns);
            pthread_mutex_unlock(&server->net.lock);
        }
    }

    int read_width = state.buffer->width < (int)server->display_width ? state.buffer->width : (int)server->display_width;

    int read_height = state.buffer->height < (int)server->display_height ? state.buffer->height : (int)server->display_height;

    int full_read_width  = read_width;
    int full_read_height = read_height;

    if (read_width <= 0 || read_height <= 0)
    {
        static uint64_t last_log_ns = 0;
        uint64_t        now         = wd_now_ns();

        if (wd_log_rate_limit_should_log(&last_log_ns, now, WD_LOG_RATE_LIMIT_INTERVAL_NS))
        {
            WD_LOG_ERROR("invalid readback buffer size %dx%d", state.buffer->width, state.buffer->height);
        }

        goto commit_only;
    }

    struct wd_readback_region read_regions[WD_SERVER_READBACK_REGION_CAPACITY];
    bool                      full_readback = true;
    const size_t              read_region_count =
        wd_readback_plan_regions(server->damage_all_tiles, server->damage_tiles, server->damage_tile_count, server->total_base_tiles,
                                 server->base_tiles_x, server->base_tile_width, server->base_tile_height, read_width, read_height,
                                 read_regions, WD_SERVER_READBACK_REGION_CAPACITY, &full_readback);
    if (read_region_count == 0)
    {
        goto commit_only;
    }

    uint32_t* const readback = server->framebuffer_readback_xrgb8888;
    memcpy(readback, server->framebuffer_xrgb8888, server->framebuffer_bytes);
    if (full_readback && (full_read_width < (int)server->display_width || full_read_height < (int)server->display_height))
    {
        wd_readback_clear_pixels(readback, server->framebuffer_bytes / sizeof(*readback));
    }

    /* Pixman has already composited into CPU-accessible storage. Read that
     * buffer directly instead of importing it as another texture. The copy
     * also makes the X byte opaque for older clients using ARGB textures. */
    if (wlr_renderer_is_pixman(server->renderer) && readback_buffer_data_ptr_xrgb8888(server, state.buffer, readback))
    {
        cpu_capture_ready = true;
        result            = WD_RENDER_RESULT_FRAME;
        goto commit_only;
    }

    struct wlr_texture* texture = wlr_texture_from_buffer(server->renderer, state.buffer);

    if (!texture)
    {
        static uint64_t last_log_ns = 0;

        if (readback_buffer_data_ptr_xrgb8888(server, state.buffer, readback))
        {
#if WAYDISPLAY_LOG_LEVEL >= WD_LOG_LEVEL_VALUE_STATS
            ++server->compositor_capture.buffer_data_fallbacks;
#endif
            cpu_capture_ready = true;
            result            = WD_RENDER_RESULT_FRAME;
            goto commit_only;
        }

        uint64_t now = wd_now_ns();

        if (wd_log_rate_limit_should_log(&last_log_ns, now, WD_LOG_RATE_LIMIT_INTERVAL_NS))
        {
            WD_LOG_ERROR("wlr_texture_from_buffer failed for buffer %dx%d", state.buffer->width, state.buffer->height);
        }

        goto commit_only;
    }

    bool readback_ok = true;
    for (size_t i = 0; i < read_region_count; ++i)
    {
        const struct wd_readback_region*       region       = &read_regions[i];
        struct wlr_texture_read_pixels_options read_options = {
            .data   = readback,
            .format = DRM_FORMAT_XRGB8888,
            .stride = server->display_width * WD_BYTES_PER_PIXEL,
            .dst_x  = region->x,
            .dst_y  = region->y,
            .src_box =
                {
                    .x      = region->x,
                    .y      = region->y,
                    .width  = region->width,
                    .height = region->height,
                },
        };

#if WAYDISPLAY_LOG_LEVEL >= WD_LOG_LEVEL_VALUE_STATS
        uint64_t read_start_ns = capture_profile ? wd_now_ns() : 0;
#endif
        bool region_ok = wlr_texture_read_pixels(texture, &read_options);
#if WAYDISPLAY_LOG_LEVEL >= WD_LOG_LEVEL_VALUE_STATS
        if (capture_profile)
            wd_compositor_capture_texture_read(&server->compositor_capture, (uint32_t)region->width, (uint32_t)region->height,
                                               wd_now_ns() - read_start_ns, region_ok);
#endif
        if (!region_ok)
        {
            readback_ok = false;
            break;
        }

        /* XRGB8888 has no alpha channel. Canonicalize the padding byte for
         * compatibility with older clients and deterministic tile hashing. */
        for (int y = region->y; y < region->y + region->height; ++y)
        {
            uint32_t* row = readback + (size_t)y * server->display_width + region->x;
            wd_readback_normalize_pixels(row, (size_t)region->width);
        }
    }

    if (!readback_ok)
    {
        const uint32_t preferred = wlr_texture_preferred_read_format(texture);

        /* The texture may exist even when this renderer cannot read XRGB8888.
         * Try the buffer data-ptr path as a complete fallback before failing
         * the capture. It writes only scratch storage, so failed retries cannot
         * expose a partially updated live framebuffer. */
        if (readback_buffer_data_ptr_xrgb8888(server, state.buffer, readback))
        {
#if WAYDISPLAY_LOG_LEVEL >= WD_LOG_LEVEL_VALUE_STATS
            ++server->compositor_capture.buffer_data_fallbacks;
#endif
            cpu_capture_ready = true;
            result            = WD_RENDER_RESULT_FRAME;
            wlr_texture_destroy(texture);
            goto commit_only;
        }

        static uint64_t last_log_ns = 0;
        uint64_t        now         = wd_now_ns();

        if (wd_log_rate_limit_should_log(&last_log_ns, now, WD_LOG_RATE_LIMIT_INTERVAL_NS))
        {
            WD_LOG_ERROR("wlr_texture_read_pixels(XRGB8888) failed and data-ptr fallback was unavailable; preferred DRM "
                         "format is 0x%08x",
                         preferred);
        }

        wlr_texture_destroy(texture);
        goto commit_only;
    }

    wlr_texture_destroy(texture);
    cpu_capture_ready = true;
    result            = WD_RENDER_RESULT_FRAME;

commit_only:
    if (built_state && result != WD_RENDER_RESULT_ERROR)
    {
        if (!wlr_output_commit_state(server->output, &state))
        {
            static uint64_t last_log_ns = 0;
            uint64_t        now         = wd_now_ns();

            if (wd_log_rate_limit_should_log(&last_log_ns, now, WD_LOG_RATE_LIMIT_INTERVAL_NS))
            {
                WD_LOG_ERROR("wlr_output_commit_state failed");
            }

            result = WD_RENDER_RESULT_ERROR;
        }
        else if (cpu_capture_ready)
        {
            memcpy(server->framebuffer_xrgb8888, server->framebuffer_readback_xrgb8888, server->framebuffer_bytes);
            server->framebuffer_refreshed_by_render = true;
        }
    }

out:
    /* Building a scene state rotates the damage ring before the backend
     * commits it. A failed capture or commit must invalidate that history. */
    if (result == WD_RENDER_RESULT_ERROR)
    {
        wd_frame_reset(&server->captured_video_frame);
        wlr_damage_ring_add_whole(&server->scene_output->damage_ring);
        wlr_output_schedule_frame(server->output);
    }
    wlr_output_state_finish(&state);
    wd_gpu_capture_reap(&server->gpu_capture);

    return result;
}
