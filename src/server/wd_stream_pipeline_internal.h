#pragma once

#include "waydisplay/wd_frame.h"
#include "wd_server_internal.h"
#include "wd_video_transition.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Internal contracts between the stream orchestrator and its video stage.
 * Functions suffixed _locked require server->net.lock. Worker/mailbox and
 * orchestration helpers synchronize internally or are compositor-thread-only
 * as defined by their implementation; callers must not pre-lock net.lock for
 * those helpers. Pure policy/formatting helpers require no server lock. */

struct wd_stream_damage_view {
    const bool* tiles;
    bool        all_tiles;
    /* tile_count is the number of addressable entries in tiles;
     * dirty_tile_count is the number currently set. Both are base-grid units. */
    uint32_t tile_count;
    uint32_t dirty_tile_count;
};

struct wd_stream_frame_analysis {
    const bool* changed_tiles;
    uint16_t    changed_tile_count;
    uint32_t    changed_base_tile_count;
    uint32_t    candidate_count;
    uint32_t    unchanged_count;
    uint64_t    diff_ns;
    bool        full_refresh;
};

struct wd_stream_video_snapshot {
    struct wd_pixel_buffer cpu;
    size_t          pixel_count;
    uint64_t        copy_ns;
    uint64_t        captured_ns;
    bool            ready;
    struct wd_frame gpu_frame;
};

bool        wd_stream_frame_worker_init(struct wd_server* server);
void        wd_stream_frame_worker_destroy(struct wd_server* server);
bool        wd_stream_frame_worker_idle(struct wd_server* server);
bool        wd_stream_frame_worker_submit(struct wd_server* server, uint64_t captured_ns);
void        wd_stream_frame_worker_request_service(struct wd_server* server);
bool        wd_stream_analyze_frame(struct wd_server* server, const struct wd_stream_damage_view* damage, bool force_full_refresh,
                                    bool cpu_framebuffer_refreshed, bool rotated, bool* changed_tiles, uint32_t changed_capacity,
                                    struct wd_stream_frame_analysis* analysis);
bool        wd_stream_frame_force_full_refresh(struct wd_server* server);
bool        wd_stream_process_frame(struct wd_server* server, const struct wd_stream_damage_view* damage,
                                    const struct wd_stream_frame_analysis* analysis, struct wd_stream_video_snapshot* video_snapshot);
bool        wd_stream_process_queued_work(struct wd_server* server);
void        wd_stream_controller_tick(struct wd_server* server);
double      wd_stream_coverage_pct(uint64_t per_mille);
const char* wd_stream_mode_name(enum wd_stream_mode mode);
const char* wd_stream_mode_owner_name(enum wd_stream_mode mode);
uint16_t    wd_stream_policy_capture_pacing_fps_locked(const struct wd_stream_policy* policy, uint16_t output_refresh_hz);
uint32_t    wd_stream_frame_service_interval_ms(struct wd_server* server);
void        wd_stream_policy_update_health_locked(struct wd_stream_policy* policy, struct wd_stats* stats, bool probing_tile_budget);
void        wd_stream_policy_rebuild_bandwidth_plan_locked(struct wd_stream_policy* policy, enum wd_bandwidth_mode mode);
void        wd_stream_policy_update_mode_locked(struct wd_stream_policy* policy, const struct wd_stats* stats, uint16_t total_tiles,
                                                bool video_negotiated, bool video_channel_connected, bool video_encoder_available);
bool        wd_stream_mode_video_owns_display(enum wd_stream_mode mode);
uint16_t    wd_stream_policy_effective_fps_locked(const struct wd_stream_policy* policy);
void        wd_stream_advance_content_epoch_locked(struct wd_server* server, const char* reason);
void        wd_stream_policy_set_mode_locked(struct wd_stream_policy* policy, enum wd_stream_mode mode,
                                             enum wd_video_recovery_class recovery_class, const char* reason, double dirty_avg_pct,
                                             double dirty_peak_pct, double budget_pressure_pct, bool video_channel_connected,
                                             bool video_encoder_available);

bool     wd_stream_video_worker_init(struct wd_server* server);
void     wd_stream_video_worker_destroy(struct wd_server* server);
bool     wd_stream_queue_video_control_frame_locked(struct wd_server* server, uint16_t flags);
bool     wd_stream_video_snapshot_needed(struct wd_server* server);
bool     wd_stream_video_gpu_capture_needed(struct wd_server* server);
bool     wd_stream_try_publish_video_snapshot_locked(struct wd_server* server, uint64_t now_ns, struct wd_stream_video_snapshot* snapshot);
uint32_t wd_stream_video_bitrate_kib_locked(const struct wd_stream_policy* policy);
