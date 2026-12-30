#include "wd_gpu_capture.h"
#include "waydisplay/wd_linux.h"
#include "waydisplay/wd_branch.h"
#include "waydisplay/wd_lock_trace.h"
#include "waydisplay/wd_time.h"
#include "wd_readback_pixels.h"
#include "video_gpu_capture_runtime_policy.h"
#include "wd_server_compositor.h"
#include "wd_server_net.h"
#include "wd_server_input.h"
#include "wd_stream_pipeline_internal.h"

#include <pthread.h>
#include <stdlib.h>
#include <string.h>

struct wd_stream_frame_worker {
    struct wd_server*               server;
    pthread_t                       thread;
    pthread_mutex_t                 lock;
    pthread_cond_t                  cond;
    bool                            thread_started;
    bool                            running;
    bool                            active;
    bool                            frame_pending;
    bool                            service_pending;
    bool*                           damage_tiles;
    bool*                           changed_tiles;
    uint32_t                        damage_capacity;
    struct wd_stream_video_snapshot video_snapshot;
    struct wd_dma_cache             maps;
    struct wd_frame                 captured_frame;
    bool                            cpu_framebuffer_refreshed;
    bool                            shadow_in_live;
    bool                            damage_all_tiles;
    uint32_t                        damage_tile_count;
};

static bool worker_resize_damage_snapshot(struct wd_stream_frame_worker* worker, uint32_t tile_count) {
    if (!worker)
    {
        return false;
    }
    if (WD_LIKELY(tile_count <= worker->damage_capacity))
    {
        return true;
    }

    bool* resized_damage = realloc(worker->damage_tiles, (size_t)tile_count * sizeof(*resized_damage));
    if (!resized_damage)
    {
        return false;
    }
    worker->damage_tiles = resized_damage;

    bool* resized_changed = realloc(worker->changed_tiles, (size_t)tile_count * sizeof(*resized_changed));
    if (!resized_changed)
    {
        return false;
    }
    worker->changed_tiles   = resized_changed;
    worker->damage_capacity = tile_count;
    return true;
}

static uint64_t wd_stream_clamp_summary_interval(uint64_t value, uint64_t min_value, uint64_t max_value) {
    if (value < min_value)
    {
        return min_value;
    }
    if (value > max_value)
    {
        return max_value;
    }
    return value;
}

static uint64_t wd_stream_delta_summary_interval_locked(struct wd_server* server) {
    struct wd_net_state* net = &server->net;
    bool active = net->retransmit_queue_count != 0 || net->stats.retx_req_rx != 0 || net->stats.retx_req_stale_generation != 0 ||
                  net->stats.retx_req_upgraded_generation != 0 || net->stats.retx_tiles_superseded_by_fresh != 0 ||
                  net->stats.client_partial_tiles_timed_out != 0 || net->stats.client_retx_requests_tx != 0;

    uint64_t interval_ns = active ? net->active_summary_interval_ns : net->clean_summary_interval_ns;
    if (interval_ns == 0)
    {
        interval_ns = active ? WD_LINK_ACTIVE_SUMMARY_INTERVAL_DEFAULT_NS : WD_LINK_CLEAN_SUMMARY_INTERVAL_DEFAULT_NS;
    }

    if (active)
    {
        uint64_t stale_or_superseded = net->stats.retx_req_stale_generation + net->stats.retx_tiles_superseded_by_fresh;
        uint64_t repair_activity     = stale_or_superseded + net->stats.retx_tiles_req + net->stats.retx_req_ignored_live;
        if (stale_or_superseded >= WD_SERVER_STALE_REPAIR_MIN_SAMPLES && repair_activity != 0 &&
            stale_or_superseded * 100ull >= repair_activity * (uint64_t)WD_LINK_STALE_REPAIR_BACKOFF_PERCENT)
        {
            interval_ns *= WD_LINK_STALE_REPAIR_BACKOFF_MULTIPLIER;
            interval_ns = wd_stream_clamp_summary_interval(interval_ns, WD_LINK_ACTIVE_SUMMARY_INTERVAL_MIN_NS, WD_LINK_ACTIVE_SUMMARY_INTERVAL_MAX_NS);
            net->stats.tcp_summary_repair_backoff++;
        }
    }

    net->stats.tcp_summary_budget_interval_ns = interval_ns;
    return interval_ns;
}

static void wd_stream_service_control(struct wd_server* server) {
    struct wd_net_state* net = &server->net;
    pthread_mutex_lock(&net->lock);
    wd_clipboard_send_pending_locked(server);
    (void)wd_cursor_flush_pending_locked(server);
    const uint64_t now_ns = wd_now_ns();

    if (server->last_summary_ns == 0 || now_ns - server->last_summary_ns >= WD_GENERATION_SUMMARY_FULL_SANITY_INTERVAL_NS)
    {
        if (wd_stream_send_generation_summary_locked(server))
        {
            server->last_summary_ns       = now_ns;
            server->last_delta_summary_ns = now_ns;
        }
    }
    else
    {
        const uint64_t interval = wd_stream_delta_summary_interval_locked(server);
        if ((server->last_delta_summary_ns == 0 || now_ns - server->last_delta_summary_ns >= interval) &&
            net->summary_dirty_count != 0 && wd_stream_send_pending_generation_summary_locked(server))
        {
            server->last_delta_summary_ns = now_ns;
        }
    }
    pthread_mutex_unlock(&net->lock);
}

static void* stream_frame_worker_main(void* data) {
    wd_linux_thread(WD_CPU_BACKGROUND, 0, "wd-frame");
    struct wd_stream_frame_worker* worker = data;
    if (!worker)
    {
        return NULL;
    }

    for (;;)
    {
        pthread_mutex_lock(&worker->lock);
        while (worker->running && !worker->frame_pending && !worker->service_pending)
        {
            pthread_cond_wait(&worker->cond, &worker->lock);
        }
        if (WD_UNLIKELY(!worker->running))
        {
            pthread_mutex_unlock(&worker->lock);
            break;
        }

        const bool process_frame            = worker->frame_pending;
        worker->frame_pending               = false;
        worker->service_pending             = false;
        worker->active                      = true;
        struct wd_stream_damage_view damage = {
            .tiles            = worker->damage_tiles,
            .all_tiles        = worker->damage_all_tiles,
            .tile_count       = worker->server->total_base_tiles,
            .dirty_tile_count = worker->damage_tile_count,
        };
        pthread_mutex_unlock(&worker->lock);

        if (process_frame)
        {
            const bool                      trace_frame = worker->server->performance_trace;
            const uint64_t                  worker_ns   = trace_frame ? wd_now_ns() : 0;
            struct wd_stream_frame_analysis analysis;
            memset(&analysis, 0, sizeof(analysis));
            const bool force_full_refresh = wd_stream_frame_force_full_refresh(worker->server);
            bool capture_ok = true;
            const bool rotate = worker->captured_frame.storage == WD_FRAME_STORAGE_CPU_XRGB8888 && worker->server->frames.shadow.pixels;
            // A partial readback updates live in place. Rebuild the shadow
            // once on transition away from complete Pixman snapshots.
            if (worker->shadow_in_live && !rotate)
                worker->server->framebuffer_shadow_valid = false;
            worker->shadow_in_live = false;
            if (worker->captured_frame.storage == WD_FRAME_STORAGE_CPU_XRGB8888)
            {
                struct wd_frame* frame = &worker->captured_frame;
                struct wd_framebuffers* frames      = &worker->server->frames;
                uint32_t*               destination = rotate ? frames->shadow.pixels : frames->live.pixels;
                capture_ok = wd_readback_copy_pixels(destination, worker->server->framebuffer_bytes, worker->server->display_width,
                                                     worker->server->display_height, wd_frame_cpu_data(frame), frame->data.cpu.stride_bytes,
                                                     frame->width, frame->height, WD_READBACK_RGB8888);
                if (capture_ok && rotate)
                {
                    // Keep the preceding frame as the comparison image. The
                    // next full copy will overwrite it after this pass ends.
                    struct wd_pixel_buffer previous = frames->live;
                    frames->live                    = frames->shadow;
                    frames->shadow                  = previous;
                    worker->shadow_in_live          = true;
                }
                worker->cpu_framebuffer_refreshed = capture_ok;
                wd_frame_reset(frame);
                if (WD_UNLIKELY(!capture_ok))
                {
                    wd_server_request_full_refresh(worker->server);
                }
            }
            else if (worker->server->linear_readback_pending)
            {
                struct wd_server* server = worker->server;
                struct wd_readback_region regions[WD_SERVER_READBACK_REGION_CAPACITY];
                bool                      full = true;
                size_t n   = wd_readback_plan_regions(force_full_refresh || server->framebuffer_needs_full_readback || damage.all_tiles,
                                                      damage.tiles, damage.dirty_tile_count, damage.tile_count, server->base_tiles_x,
                                                      server->base_tile_width, server->base_tile_height, server->display_width,
                                                      server->display_height, regions, WD_SERVER_READBACK_REGION_CAPACITY, &full);
                capture_ok = wd_gpu_capture_read_linear(&worker->maps, &worker->captured_frame, server->frames.readback.pixels,
                                                        server->framebuffer_bytes, server->display_width, server->display_height, regions,
                                                        full ? 0 : n);
                wd_frame_reset(&worker->captured_frame);
                if (WD_LIKELY(capture_ok))
                {
                    if (!full && n)
                    {
                        wd_readback_publish_regions(server->frames.live.pixels, server->frames.readback.pixels, server->display_width,
                                                    regions, n);
                    }
                    else
                    {
                        struct wd_pixel_buffer previous = server->frames.live;
                        server->frames.live             = server->frames.readback;
                        server->frames.readback         = previous;
                    }
                    server->framebuffer_needs_full_readback = false;
                    worker->cpu_framebuffer_refreshed = true;
                }
                else
                {
                    server->linear_readback_retry_ns = wd_video_gpu_capture_backoff_deadline(wd_now_ns());
                    wd_server_request_full_refresh(server);
                }
            }
            const uint64_t read_ns = trace_frame ? wd_now_ns() : 0;
            if (capture_ok && wd_stream_analyze_frame(worker->server, &damage, force_full_refresh, worker->cpu_framebuffer_refreshed,
                                                      rotate, worker->changed_tiles, worker->damage_capacity, &analysis))
            {
                worker->video_snapshot.ready   = false;
                worker->video_snapshot.copy_ns = 0;
                wd_frame_reset(&worker->video_snapshot.gpu_frame);
                if (wd_stream_video_snapshot_needed(worker->server))
                {
                    if (wd_frame_valid(&worker->captured_frame))
                    {
                        worker->video_snapshot.gpu_frame = worker->captured_frame;
                        wd_frame_init(&worker->captured_frame);
                        worker->video_snapshot.ready = true;
                    }
                    else
                    {
                        const size_t pixel_count = (size_t)worker->server->display_width * worker->server->display_height;
                        if (worker->server->display_height != 0 &&
                            pixel_count / worker->server->display_height == worker->server->display_width &&
                            pixel_count <= SIZE_MAX / sizeof(uint32_t))
                        {
                            if (wd_pixel_buffer_reserve(&worker->video_snapshot.cpu, pixel_count))
                            {
                                const uint64_t copy_start_ns = wd_now_ns();
                                memcpy(worker->video_snapshot.cpu.pixels, worker->server->frames.live.pixels,
                                       pixel_count * sizeof(*worker->video_snapshot.cpu.pixels));
                                worker->video_snapshot.copy_ns     = wd_now_ns() - copy_start_ns;
                                worker->video_snapshot.pixel_count = pixel_count;
                                worker->video_snapshot.ready       = true;
                            }
                        }
                    }
                }
                const uint64_t stream_ns = trace_frame ? wd_now_ns() : 0;
                const bool     processed = wd_stream_process_frame(worker->server, &damage, &analysis, &worker->video_snapshot);
                if (WD_UNLIKELY(trace_frame))
                {
                    const uint64_t       end_ns = wd_now_ns();
                    struct wd_net_state* net    = &worker->server->net;
                    pthread_mutex_lock(&net->lock);
                    const unsigned pending = net->dirty_queue_count;
                    pthread_mutex_unlock(&net->lock);
                    wd_log_status("perf-capture: start_ns=%llu worker_ns=%llu read_ns=%llu stream_ns=%llu end_ns=%llu "
                                  "changed=%u processed=%d pending=%u",
                                  (unsigned long long)worker->video_snapshot.captured_ns, (unsigned long long)worker_ns,
                                  (unsigned long long)read_ns, (unsigned long long)stream_ns, (unsigned long long)end_ns,
                                  (unsigned)analysis.changed_tile_count, (int)processed, pending);
                }
                wd_frame_reset(&worker->video_snapshot.gpu_frame);
            }
            /* A GPU-only mailbox item is useful only for this render. Do not
             * retain duplicated plane FDs after a rejected tile handoff. */
            wd_frame_reset(&worker->captured_frame);
        }
        else
        {
            (void)wd_stream_process_queued_work(worker->server);
        }

        wd_stream_service_control(worker->server);

        pthread_mutex_lock(&worker->lock);
        worker->active = false;
        pthread_cond_broadcast(&worker->cond);
        pthread_mutex_unlock(&worker->lock);

        /* New compositor damage may have accumulated while stream processing
         * was active. Wake the event loop; the compositor callback pulls the
         * next frame-service deadline forward when work is pending. */
        wd_server_wake_input(worker->server);
    }

    return NULL;
}

bool wd_stream_frame_worker_init(struct wd_server* server) {
    if (!server)
    {
        return false;
    }
    if (server->stream_frame_worker)
    {
        return true;
    }

    struct wd_stream_frame_worker* worker = calloc(1, sizeof(*worker));
    if (!worker)
    {
        return false;
    }
    worker->server  = server;
    worker->running = true;

    if (pthread_mutex_init(&worker->lock, NULL) != 0)
    {
        free(worker);
        return false;
    }
    wd_trace_register(WD_LOCK_FRAME_WORKER, &worker->lock);
    if (pthread_cond_init(&worker->cond, NULL) != 0)
    {
        pthread_mutex_destroy(&worker->lock);
        free(worker);
        return false;
    }
    if (!worker_resize_damage_snapshot(worker, server->total_base_tiles) ||
        pthread_create(&worker->thread, NULL, stream_frame_worker_main, worker) != 0)
    {
        wd_pixel_buffer_release(&worker->video_snapshot.cpu);
        free(worker->changed_tiles);
        free(worker->damage_tiles);
        pthread_cond_destroy(&worker->cond);
        pthread_mutex_destroy(&worker->lock);
        free(worker);
        return false;
    }

    worker->thread_started      = true;
    server->stream_frame_worker = worker;
    return true;
}

void wd_stream_frame_worker_destroy(struct wd_server* server) {
    if (!server || !server->stream_frame_worker)
    {
        return;
    }

    struct wd_stream_frame_worker* worker = server->stream_frame_worker;
    server->stream_frame_worker           = NULL;

    pthread_mutex_lock(&worker->lock);
    worker->running         = false;
    worker->frame_pending   = false;
    worker->service_pending = false;
    pthread_cond_broadcast(&worker->cond);
    pthread_mutex_unlock(&worker->lock);

    if (worker->thread_started)
    {
        pthread_join(worker->thread, NULL);
        wd_dma_cache_release(&worker->maps);
    }

    wd_frame_reset(&worker->video_snapshot.gpu_frame);
    wd_frame_reset(&worker->captured_frame);
    wd_pixel_buffer_release(&worker->video_snapshot.cpu);
    free(worker->changed_tiles);
    free(worker->damage_tiles);
    pthread_cond_destroy(&worker->cond);
    pthread_mutex_destroy(&worker->lock);
    free(worker);
}

bool wd_stream_frame_worker_idle(struct wd_server* server) {
    if (!server || !server->stream_frame_worker)
    {
        return true;
    }

    struct wd_stream_frame_worker* worker = server->stream_frame_worker;
    pthread_mutex_lock(&worker->lock);
    const bool idle = !worker->active && !worker->frame_pending && !worker->service_pending;
    pthread_mutex_unlock(&worker->lock);
    return idle;
}

bool wd_stream_frame_worker_submit(struct wd_server* server, uint64_t captured_ns) {
    if (!server || !server->stream_frame_worker)
    {
        return false;
    }

    struct wd_stream_frame_worker* worker = server->stream_frame_worker;
    pthread_mutex_lock(&worker->lock);
    if (!worker->running || worker->active || worker->frame_pending || !worker_resize_damage_snapshot(worker, server->total_base_tiles))
    {
        pthread_mutex_unlock(&worker->lock);
        return false;
    }

    if (server->damage_tiles && server->total_base_tiles != 0)
    {
        memcpy(worker->damage_tiles, server->damage_tiles, (size_t)server->total_base_tiles * sizeof(*server->damage_tiles));
    }
    worker->damage_all_tiles  = server->damage_all_tiles;
    worker->damage_tile_count = server->damage_tile_count;
    wd_frame_reset(&worker->captured_frame);
    worker->captured_frame = server->captured_frame;
    wd_frame_init(&server->captured_frame);
    worker->video_snapshot.captured_ns = captured_ns;
    worker->cpu_framebuffer_refreshed  = server->framebuffer_refreshed_by_render;
    worker->frame_pending             = true;
    worker->service_pending           = false;

    wd_server_clear_scene_damage(server);
    pthread_cond_signal(&worker->cond);
    pthread_mutex_unlock(&worker->lock);
    return true;
}

void wd_stream_frame_worker_request_service(struct wd_server* server) {
    if (!server || !server->stream_frame_worker)
    {
        return;
    }

    struct wd_stream_frame_worker* worker = server->stream_frame_worker;
    pthread_mutex_lock(&worker->lock);
    if (worker->running && !worker->frame_pending)
    {
        worker->service_pending = true;
        pthread_cond_signal(&worker->cond);
    }
    pthread_mutex_unlock(&worker->lock);
}
