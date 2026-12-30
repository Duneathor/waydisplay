#include "waydisplay/wd_lock_trace.h"
#include "waydisplay/wd_branch.h"
#include "waydisplay/wd_generation.h"
#include "waydisplay/wd_media_clock.h"
#include "waydisplay/wd_net.h"
#include "waydisplay/wd_linux.h"
#include "waydisplay/wd_tile.h"
#include "waydisplay/wd_time.h"
#include "waydisplay/wd_zstd.h"
#include "wd_async_tcp.h"
#include "wd_async_udp.h"
#if WD_SECURITY_BACKEND_BUILT
#include "../security/wd_security_path.h"
#endif
#include "video_encode_pacing.h"
#include "video_shadow_policy.h"
#include "waydisplay/wd_eventfd.h"
#include "wd_async_udp_accounting.h"
#include "wd_audio_stream.h"
#include "wd_dirty_region_scheduler.h"
#include "wd_encode_dispatch.h"
#include "wd_frame_pacing.h"
#include "wd_input_correlation.h"
#include "wd_server_compositor.h"
#include "wd_server_internal.h"
#include "wd_stream_pipeline_internal.h"
#include "wd_tile_policy.h"
#include "wd_tile_work_snapshot.h"
#include "wd_video_encoder.h"
#include "wd_video_transition.h"

#include <errno.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <unistd.h>

static void wd_stream_encoder_pool_destroy(struct wd_server* server);
static void wd_stream_encode_workspace_destroy(struct wd_server* server);
static void wd_detect_one_dirty_tile_into_queue_locked(struct wd_server* server, uint16_t tile_id, uint64_t now, bool mark_region);
static bool wd_stream_collect_wire_tile_base_ids(const struct wd_server* server, uint16_t tile_id, uint16_t tile_width,
                                                 uint16_t tile_height, uint16_t* out_ids, uint16_t* out_count, uint16_t max_count);
static bool wd_stream_protocol_tile_for_base_tile(const struct wd_server* server, uint32_t base_tile_id, uint16_t* out_tile_id);

static void wd_stream_note_input_delivery_locked(struct wd_net_state* net, uint64_t input_sequence, uint64_t input_inject_ns,
                                                 uint64_t delivery_ns, bool success) {
    if (!net || input_sequence == 0)
    {
        return;
    }

    const struct wd_input_correlation_completion completion =
        wd_input_correlation_complete(net->input_correlation_inflight_sequence, net->last_input_sequence, input_sequence, success);
    if (!completion.matched_inflight && net->input_correlation_inflight_sequence != 0)
    {
        return;
    }
    if (completion.matched_inflight)
    {
        net->input_correlation_inflight_sequence = 0;
    }

    if (!success)
    {
        net->stats.input_correlation_delivery_failed++;
        return;
    }

    if (input_inject_ns != 0 && delivery_ns >= input_inject_ns)
    {
        net->stats.input_to_first_fresh_tile_samples++;
        net->stats.input_to_first_fresh_tile_sum_ns += delivery_ns - input_inject_ns;
    }
    if (completion.clear_pending || (net->input_correlation_inflight_sequence == 0 && net->last_input_sequence == input_sequence))
    {
        net->input_since_last_fresh_tile = false;
    }
}

static uint64_t wd_stream_coverage_per_mille(uint64_t tiles, uint32_t total_tiles) {
    if (total_tiles == 0)
    {
        return 0;
    }

    if (tiles > (uint64_t)total_tiles)
    {
        tiles = total_tiles;
    }

    return (tiles * 1000ull) / (uint64_t)total_tiles;
}

double wd_stream_coverage_pct(uint64_t per_mille) {
    if (per_mille > 1000ull)
    {
        per_mille = 1000ull;
    }

    return (double)per_mille / 10.0;
}

static uint64_t wd_stream_byte_burst_cap_for_rate(uint64_t bytes_per_second) {
    if (bytes_per_second == 0)
    {
        return 0;
    }

    uint64_t       cap = bytes_per_second / WD_STREAM_TOKEN_BURST_DIVISOR;
    const uint64_t max_uncompressed_wire_tile =
        (uint64_t)WD_WIRE_TILE_MAX_WIDTH * (uint64_t)WD_WIRE_TILE_MAX_HEIGHT * (uint64_t)WD_BYTES_PER_PIXEL +
        (uint64_t)WD_UDP_TILE_HEADER_MAX_SIZE;
    if (cap < max_uncompressed_wire_tile)
    {
        cap = max_uncompressed_wire_tile;
    }
    return cap ? cap : bytes_per_second;
}

void wd_stream_policy_rebuild_bandwidth_plan_locked(struct wd_stream_policy* policy, enum wd_bandwidth_mode mode) {
    if (!policy)
    {
        return;
    }

    uint64_t link_rate = policy->recent_link_bytes_per_second;
    if (link_rate == 0)
    {
        link_rate = policy->safe_link_bytes_per_second;
    }
    if (link_rate == 0)
    {
        link_rate = WD_UDP_RATE_DEFAULT_BYTES_PER_SECOND;
    }
    link_rate = wd_bandwidth_clamp_link_rate(link_rate);

    const struct wd_bandwidth_plan plan =
        wd_bandwidth_plan_build(link_rate, mode, policy->bandwidth_audio_enabled, policy->bandwidth_audio_bitrate);

    policy->safe_link_bytes_per_second      = policy->safe_link_bytes_per_second != 0 ? policy->safe_link_bytes_per_second : link_rate;
    policy->recent_link_bytes_per_second    = link_rate;
    policy->tile_fresh_bytes_per_second     = plan.fresh_tile_bytes_per_second;
    policy->tile_repair_bytes_per_second    = plan.repair_bytes_per_second;
    policy->video_bytes_per_second          = plan.video_bytes_per_second;
    policy->control_bytes_per_second        = plan.control_bytes_per_second;
    policy->audio_required_bytes_per_second = plan.audio_required_bytes_per_second;
    policy->audio_cap_bytes_per_second      = plan.audio_cap_bytes_per_second;
    policy->audio_reserved_bytes_per_second = plan.audio_reserved_bytes_per_second;
    policy->overhead_bytes_per_second       = plan.overhead_bytes_per_second;

    if (mode == WD_BANDWIDTH_MODE_TILES)
    {
        const uint64_t tile_rate                     = wd_bandwidth_plan_media_bytes(&plan, WD_BANDWIDTH_MODE_TILES);
        policy->adaptive_tile_fresh_bytes_per_second = plan.fresh_tile_bytes_per_second;
        policy->tile_media_bytes_per_second          = tile_rate;
        const uint64_t fresh_floor = plan.fresh_tile_bytes_per_second < WD_UDP_RATE_MIN_BYTES_PER_SECOND ? plan.fresh_tile_bytes_per_second
                                                                                                         : WD_UDP_RATE_MIN_BYTES_PER_SECOND;
        policy->tile_media_floor_bytes_per_second   = plan.repair_bytes_per_second + fresh_floor;
        policy->tile_media_ceiling_bytes_per_second = tile_rate;
    }
}

static void wd_stream_policy_reset_tokens(struct wd_stream_policy* policy) {
    if (!policy)
    {
        return;
    }

    wd_frame_pacing_reset(&policy->frame_pacing);
    wd_bandwidth_bucket_reset(&policy->fresh_tile_bucket);
    wd_bandwidth_bucket_reset(&policy->repair_bucket);
    wd_bandwidth_bucket_reset(&policy->control_bucket);
}

void wd_stream_policy_set_defaults(struct wd_stream_policy* policy) {
    if (!policy)
    {
        return;
    }

    memset(policy, 0, sizeof(*policy));

    policy->requested_session_fps                = WD_DEFAULT_SESSION_FPS;
    policy->adaptive_capture_fps                 = WD_DEFAULT_SESSION_FPS;
    policy->stream_mode                          = WD_STREAM_MODE_TILES;
    policy->video_mode                           = WD_VIDEO_MODE_AUTO;
    policy->video_min_dirty_percent              = WD_VIDEO_MIN_DIRTY_PERCENT_DEFAULT;
    policy->video_enter_seconds                  = WD_VIDEO_ENTER_SECONDS_DEFAULT;
    policy->video_exit_dirty_percent             = WD_VIDEO_EXIT_DIRTY_PERCENT_DEFAULT;
    policy->video_exit_seconds                   = WD_VIDEO_EXIT_SECONDS_DEFAULT;
    policy->video_bitrate_kib_per_second         = 0;
    policy->video_candidate_seconds              = 0;
    policy->tile_recovery_seconds                = 0;
    policy->video_client_failure_seconds         = 0;
    policy->video_client_failure_class           = WD_CLIENT_VIDEO_HEALTH_IDLE;
    policy->video_frame_rate_good_seconds        = 0;
    policy->video_failure_resume_fps             = 0;
    policy->video_decode_ewma_ns                 = 0;
    policy->video_decode_safe_fps                = 0;
    policy->video_encode_ewma_ns                 = 0;
    policy->video_encode_pacing_samples          = 0;
    policy->video_feedback_pending               = false;
    policy->video_feedback_flags                 = 0;
    policy->video_feedback_sequence              = 0;
    policy->video_recovery_attempts              = 0;
    policy->video_recovery_wait_seconds          = 0;
    policy->video_recovery_keyframe_queued       = false;
    policy->video_recovery_keyframe_id           = 0;
    policy->tile_refresh_pending                 = false;
    policy->tile_recovery_refresh_started        = false;
    policy->tile_recovery_refresh_sent           = false;
    policy->tile_recovery_wait_seconds           = 0;
    policy->tile_recovery_framebuffer_generation = 0;
    policy->tile_recovery_live_damage_deferred   = false;
    policy->planned_recovery_resume_video        = false;
    policy->planned_recovery_source_mode         = WD_STREAM_MODE_TILES;
    policy->video_retry_cooldown_seconds         = 0;
    policy->video_bootstrap_pending              = false;
    policy->video_bootstrap_refresh_started      = false;
    policy->video_bootstrap_refresh_sent         = false;
    policy->video_bootstrap_wait_seconds         = 0;
    policy->video_bootstrap_content_epoch        = 0;
    policy->tile_recovery_content_epoch          = 0;
    policy->video_recovery_class                 = WD_VIDEO_RECOVERY_NONE;
    policy->frame_rate_good_seconds              = 0;
    policy->safe_link_bytes_per_second           = WD_UDP_RATE_DEFAULT_BYTES_PER_SECOND;
    policy->recent_link_bytes_per_second         = WD_UDP_RATE_DEFAULT_BYTES_PER_SECOND;
    policy->bandwidth_audio_enabled              = false;
    policy->bandwidth_audio_bitrate              = 0;
    wd_stream_policy_rebuild_bandwidth_plan_locked(policy, WD_BANDWIDTH_MODE_TILES);
    policy->link_good_seconds                 = 0;
    policy->link_loss_seconds                 = 0;
    policy->multipacket_loss_cooldown_seconds = 0;
    policy->client_render_pressure_seconds    = 0;
    policy->client_render_visible             = true;
    policy->client_window_focused             = true;
    wd_stream_policy_reset_tokens(policy);
}

void wd_stream_policy_apply_client_hello(struct wd_stream_policy* policy, const struct wd_client_hello_payload* hello) {
    if (!policy || !hello)
    {
        return;
    }

    const uint16_t fps = wd_frame_rate_normalize_client_request(hello->requested_session_fps);

    policy->requested_session_fps       = fps;
    policy->adaptive_capture_fps        = fps;
    policy->capture_service_ewma_ns     = 0;
    policy->capture_service_samples     = 0;
    policy->video_encode_ewma_ns        = 0;
    policy->video_encode_pacing_samples = 0;
    policy->mode_changes                = 0;
    policy->owner_changes               = 0;
    policy->stream_mode                 = WD_STREAM_MODE_TILES;
    policy->video_mode                  = hello->video_mode <= WD_VIDEO_MODE_FORCE ? hello->video_mode : WD_VIDEO_MODE_AUTO;
    policy->video_min_dirty_percent =
        hello->video_min_dirty_percent != 0 ? hello->video_min_dirty_percent : WD_VIDEO_MIN_DIRTY_PERCENT_DEFAULT;
    if (policy->video_min_dirty_percent > WD_VIDEO_MIN_DIRTY_PERCENT_MAX)
    {
        policy->video_min_dirty_percent = WD_VIDEO_MIN_DIRTY_PERCENT_MAX;
    }
    policy->video_enter_seconds = hello->video_enter_seconds != 0 ? hello->video_enter_seconds : WD_VIDEO_ENTER_SECONDS_DEFAULT;
    if (policy->video_enter_seconds > WD_VIDEO_ENTER_SECONDS_MAX)
    {
        policy->video_enter_seconds = WD_VIDEO_ENTER_SECONDS_MAX;
    }
    policy->video_exit_dirty_percent =
        hello->video_exit_dirty_percent != 0 ? hello->video_exit_dirty_percent : WD_VIDEO_EXIT_DIRTY_PERCENT_DEFAULT;
    if (policy->video_exit_dirty_percent > WD_VIDEO_EXIT_DIRTY_PERCENT_MAX)
    {
        policy->video_exit_dirty_percent = WD_VIDEO_EXIT_DIRTY_PERCENT_MAX;
    }
    policy->video_exit_seconds = hello->video_exit_seconds != 0 ? hello->video_exit_seconds : WD_VIDEO_EXIT_SECONDS_DEFAULT;
    if (policy->video_exit_seconds > WD_VIDEO_EXIT_SECONDS_MAX)
    {
        policy->video_exit_seconds = WD_VIDEO_EXIT_SECONDS_MAX;
    }
    policy->video_bitrate_kib_per_second           = hello->video_bitrate_kib_per_second;
    policy->video_candidate_seconds                = 0;
    policy->tile_recovery_seconds                  = 0;
    policy->video_client_failure_seconds           = 0;
    policy->video_client_failure_class             = WD_CLIENT_VIDEO_HEALTH_IDLE;
    policy->video_frame_rate_good_seconds          = 0;
    policy->video_failure_resume_fps               = 0;
    policy->video_decode_ewma_ns                   = 0;
    policy->video_decode_safe_fps                  = 0;
    policy->video_feedback_pending                 = false;
    policy->video_feedback_flags                   = 0;
    policy->video_feedback_sequence                = 0;
    policy->video_feedback_last_frame_id_rx        = 0;
    policy->video_feedback_last_frame_id_decoded   = 0;
    policy->video_feedback_last_frame_id_presented = 0;
    policy->video_feedback_decode_queue_depth      = 0;
    policy->video_feedback_decode_queue_capacity   = 0;
    policy->video_feedback_present_queue_depth     = 0;
    policy->video_feedback_present_queue_capacity  = 0;
    policy->video_feedback_presentation_stall_ms   = 0;
    policy->video_feedback_audio_sync_hold_ms      = 0;
    policy->video_feedback_decoder_phase           = WD_VIDEO_DECODER_PHASE_TILES;
    policy->video_recovery_attempts                = 0;
    policy->video_recovery_wait_seconds            = 0;
    policy->video_recovery_keyframe_queued         = false;
    policy->video_recovery_keyframe_id             = 0;
    policy->tile_refresh_pending                   = false;
    policy->tile_recovery_refresh_started          = false;
    policy->tile_recovery_refresh_sent             = false;
    policy->tile_recovery_wait_seconds             = 0;
    policy->tile_recovery_framebuffer_generation   = 0;
    policy->tile_recovery_live_damage_deferred     = false;
    policy->planned_recovery_resume_video          = false;
    policy->planned_recovery_source_mode           = WD_STREAM_MODE_TILES;
    policy->video_retry_cooldown_seconds           = 0;
    policy->video_bootstrap_pending                = false;
    policy->video_bootstrap_refresh_started        = false;
    policy->video_bootstrap_refresh_sent           = false;
    policy->video_bootstrap_wait_seconds           = 0;
    policy->video_bootstrap_content_epoch          = 0;
    policy->tile_recovery_content_epoch            = 0;
    policy->video_recovery_class                   = WD_VIDEO_RECOVERY_NONE;
    policy->frame_rate_good_seconds                = 0;
    policy->link_good_seconds                      = 0;
    policy->link_loss_seconds                      = 0;
    policy->multipacket_loss_cooldown_seconds      = 0;
    policy->client_render_pressure_seconds         = 0;
    policy->client_render_visible                  = true;
    policy->client_window_focused                  = true;
    if (policy->safe_link_bytes_per_second == 0)
    {
        policy->safe_link_bytes_per_second = WD_UDP_RATE_DEFAULT_BYTES_PER_SECOND;
    }
    if (policy->recent_link_bytes_per_second == 0)
    {
        policy->recent_link_bytes_per_second = policy->safe_link_bytes_per_second;
    }

    policy->safe_link_bytes_per_second   = wd_bandwidth_session_rate(policy->safe_link_bytes_per_second, hello->link_cap_kib_per_second);
    policy->recent_link_bytes_per_second = wd_bandwidth_session_rate(policy->recent_link_bytes_per_second, hello->link_cap_kib_per_second);
    wd_stream_policy_rebuild_bandwidth_plan_locked(policy, WD_BANDWIDTH_MODE_TILES);

    policy->multipacket_loss_cooldown_seconds = 0;

    wd_stream_policy_reset_tokens(policy);
}

void wd_stream_policy_begin_session(struct wd_stream_policy* policy, const struct wd_client_hello_payload* hello,
                                    uint64_t bootstrap_content_epoch) {
    if (!policy || !hello || bootstrap_content_epoch == 0)
    {
        return;
    }
    wd_stream_policy_apply_client_hello(policy, hello);
    const bool video_bootstrap_required          = wd_video_session_bootstrap_required(hello->video_mode, hello->capabilities);
    policy->tile_refresh_pending                 = true;
    policy->video_bootstrap_pending              = video_bootstrap_required;
    policy->video_bootstrap_refresh_started      = false;
    policy->video_bootstrap_refresh_sent         = false;
    policy->video_bootstrap_wait_seconds         = 0;
    policy->video_bootstrap_content_epoch        = video_bootstrap_required ? bootstrap_content_epoch : 0;
    policy->tile_recovery_content_epoch          = 0;
    policy->tile_recovery_framebuffer_generation = 0;
    policy->tile_recovery_live_damage_deferred   = false;
    policy->planned_recovery_resume_video        = false;
    policy->planned_recovery_source_mode         = WD_STREAM_MODE_TILES;
    policy->video_recovery_class                 = WD_VIDEO_RECOVERY_NONE;
}

const char* wd_stream_mode_name(enum wd_stream_mode mode) {
    switch (mode)
    {
    case WD_STREAM_MODE_TILES:
        return "tiles";
    case WD_STREAM_MODE_VIDEO_CANDIDATE:
        return "video-candidate";
    case WD_STREAM_MODE_VIDEO_READY:
        return "video-ready";
    case WD_STREAM_MODE_VIDEO_ACTIVE:
        return "video-active";
    case WD_STREAM_MODE_VIDEO_RECOVERING:
        return "video-recovering";
    case WD_STREAM_MODE_TILE_RECOVERY:
        return "tile-recovery";
    default:
        return "unknown";
    }
}

static bool wd_stream_mode_uses_video_frames(enum wd_stream_mode mode) {
    return mode == WD_STREAM_MODE_VIDEO_READY || mode == WD_STREAM_MODE_VIDEO_ACTIVE || mode == WD_STREAM_MODE_VIDEO_RECOVERING;
}

bool wd_stream_mode_video_owns_display(enum wd_stream_mode mode) {
    return mode == WD_STREAM_MODE_VIDEO_ACTIVE || mode == WD_STREAM_MODE_VIDEO_RECOVERING;
}

const char* wd_stream_mode_owner_name(enum wd_stream_mode mode) {
    return wd_stream_mode_video_owns_display(mode) ? "video" : "tiles";
}

static void wd_stream_log_video_health_decision_locked(const struct wd_stream_policy* policy, const struct wd_stats* stats,
                                                       enum wd_client_video_health_class health, uint32_t streak_seconds,
                                                       uint32_t feedback_flags, const char* action) {
    if (!policy || !stats || !action)
    {
        return;
    }

    WD_LOG_WARN("video health decision: action=%s class=%s streak=%u tx=%llu reports=%llu seen=%llu decoded=%llu presented=%llu "
                "last_rx=%llu last_decoded=%llu last_presented=%llu decode_failed=%llu publish_failed=%llu keyframe_drops=%llu "
                "decode_q=%u/%u/%u present_q=%u/%u phase=%u wait_keyframe=%u av_hold_ms=%u/%u audio_state=%u "
                "feedback_seq=%llu feedback_flags=0x%x feedback_decode_q=%u/%u feedback_present_q=%u/%u active_fps=%u requested_fps=%u",
                action, wd_client_video_health_name(health), (unsigned)streak_seconds, (unsigned long long)stats->video_frames_tx,
                (unsigned long long)stats->client_stats_rx,
                (unsigned long long)(stats->client_video_data_frames_rx + stats->client_video_frames_rx),
                (unsigned long long)stats->client_video_frames_decoded, (unsigned long long)stats->client_video_frames_presented,
                (unsigned long long)stats->client_video_last_frame_id_rx, (unsigned long long)stats->client_video_last_frame_id_decoded,
                (unsigned long long)stats->client_video_last_frame_id_presented, (unsigned long long)stats->client_video_decode_failed,
                (unsigned long long)stats->client_video_publish_failed, (unsigned long long)stats->client_video_need_keyframe_drops,
                (unsigned)stats->client_video_decode_queue_depth, (unsigned)stats->client_video_decode_queue_depth_max,
                (unsigned)stats->client_video_decode_queue_capacity, (unsigned)stats->client_video_queue_depth,
                (unsigned)stats->client_video_queue_depth_max, (unsigned)stats->client_video_decoder_phase,
                (unsigned)stats->client_video_waiting_keyframe, (unsigned)stats->client_audio_video_sync_hold_current_ms,
                (unsigned)stats->client_audio_video_sync_hold_max_ms, (unsigned)stats->client_audio_playback_state,
                (unsigned long long)policy->video_feedback_sequence, (unsigned)feedback_flags,
                (unsigned)policy->video_feedback_decode_queue_depth, (unsigned)policy->video_feedback_decode_queue_capacity,
                (unsigned)policy->video_feedback_present_queue_depth, (unsigned)policy->video_feedback_present_queue_capacity,
                (unsigned)policy->adaptive_capture_fps, (unsigned)policy->requested_session_fps);
}

static void wd_stream_policy_restore_requested_session_fps_locked(struct wd_stream_policy* policy, const char* reason) {
    if (!policy)
    {
        return;
    }

    (void)reason;

    if (policy->requested_session_fps == 0)
    {
        policy->requested_session_fps = WD_DEFAULT_SESSION_FPS;
    }

    uint16_t old_fps = policy->adaptive_capture_fps != 0 ? policy->adaptive_capture_fps : policy->requested_session_fps;
    if (old_fps == policy->requested_session_fps)
    {
        policy->adaptive_capture_fps    = policy->requested_session_fps;
        policy->frame_rate_good_seconds = 0;
        return;
    }

    policy->adaptive_capture_fps           = policy->requested_session_fps;
    policy->frame_rate_good_seconds        = 0;
    policy->client_render_pressure_seconds = 0;
    wd_frame_pacing_reset(&policy->frame_pacing);

    WD_LOG_DEBUG("stream capture rate reset: %u -> %u fps due to %s", (unsigned)old_fps, (unsigned)policy->requested_session_fps,
                 reason ? reason : "stream mode change");
}

void wd_stream_advance_content_epoch_locked(struct wd_server* server, const char* reason) {
    if (!server)
    {
        return;
    }

    struct wd_net_state* net = &server->net;
    net->content_epoch++;
    net->input_correlation_inflight_sequence = 0;
    if (net->content_epoch == 0)
    {
        net->content_epoch = 1;
    }
    WD_LOG_DEBUG("stream content epoch: epoch=%llu reason=%s", (unsigned long long)net->content_epoch,
                 reason ? reason : "ownership transition");
}

void wd_stream_policy_set_mode_locked(struct wd_stream_policy* policy, enum wd_stream_mode mode,
                                      enum wd_video_recovery_class recovery_class, const char* reason, double dirty_avg_pct,
                                      double dirty_peak_pct, double budget_pressure_pct, bool video_channel_connected,
                                      bool video_encoder_available) {
    if (!policy || policy->stream_mode == mode)
    {
        return;
    }

    (void)reason;
    (void)dirty_avg_pct;
    (void)dirty_peak_pct;
    (void)budget_pressure_pct;
    (void)video_channel_connected;
    (void)video_encoder_available;

    enum wd_stream_mode          old_mode = policy->stream_mode;
    const enum wd_bandwidth_mode old_bandwidth_mode =
        wd_stream_mode_uses_video_frames(old_mode) ? WD_BANDWIDTH_MODE_VIDEO : WD_BANDWIDTH_MODE_TILES;
    const enum wd_bandwidth_mode new_bandwidth_mode =
        wd_stream_mode_uses_video_frames(mode) ? WD_BANDWIDTH_MODE_VIDEO : WD_BANDWIDTH_MODE_TILES;
    ++policy->mode_changes;
    if (wd_stream_mode_video_owns_display(old_mode) != wd_stream_mode_video_owns_display(mode))
    {
        ++policy->owner_changes;
    }
    policy->stream_mode = mode;
    if (old_bandwidth_mode != new_bandwidth_mode)
    {
        policy->video_encode_ewma_ns        = 0;
        policy->video_encode_pacing_samples = 0;
    }
    wd_stream_policy_rebuild_bandwidth_plan_locked(policy, new_bandwidth_mode);
    if (old_bandwidth_mode != new_bandwidth_mode)
    {
        policy->link_good_seconds              = 0;
        policy->link_loss_seconds              = 0;
        policy->frame_rate_good_seconds        = 0;
        policy->client_render_pressure_seconds = 0;
        wd_stream_policy_reset_tokens(policy);
        WD_LOG_INFO("bandwidth plan reset: mode=%s link=%llu KiB/s fresh=%llu KiB/s repair=%llu KiB/s "
                    "video=%llu KiB/s control=%llu KiB/s audio_required=%llu KiB/s audio_reserved=%llu KiB/s overhead=%llu KiB/s",
                    new_bandwidth_mode == WD_BANDWIDTH_MODE_VIDEO ? "video" : "tiles",
                    (unsigned long long)(policy->recent_link_bytes_per_second / 1024ull),
                    (unsigned long long)(policy->adaptive_tile_fresh_bytes_per_second / 1024ull),
                    (unsigned long long)(policy->tile_repair_bytes_per_second / 1024ull),
                    (unsigned long long)(policy->video_bytes_per_second / 1024ull),
                    (unsigned long long)(policy->control_bytes_per_second / 1024ull),
                    (unsigned long long)(policy->audio_required_bytes_per_second / 1024ull),
                    (unsigned long long)(policy->audio_reserved_bytes_per_second / 1024ull),
                    (unsigned long long)(policy->overhead_bytes_per_second / 1024ull));
    }

    if (mode == WD_STREAM_MODE_TILE_RECOVERY && old_mode != WD_STREAM_MODE_TILE_RECOVERY)
    {
        policy->tile_refresh_pending                 = true;
        policy->tile_recovery_refresh_started        = false;
        policy->tile_recovery_refresh_sent           = false;
        policy->tile_recovery_wait_seconds           = 0;
        policy->tile_recovery_framebuffer_generation = 0;
        policy->tile_recovery_live_damage_deferred   = false;
        policy->video_client_failure_seconds         = 0;
        policy->tile_recovery_content_epoch          = 0;
        policy->video_recovery_class                 = recovery_class;
        if (recovery_class == WD_VIDEO_RECOVERY_FAILURE && wd_stream_mode_video_owns_display(old_mode))
        {
            /* Tile-mode pacing may change during fallback. Save the reduced
             * VIDEO cadence before entering tiles for a later retry. */
            policy->video_failure_resume_fps = wd_stream_policy_effective_fps_locked(policy);
        }
        if (recovery_class != WD_VIDEO_RECOVERY_PLANNED)
        {
            policy->planned_recovery_resume_video = false;
            policy->planned_recovery_source_mode  = WD_STREAM_MODE_TILES;
        }
    }
    else if (mode != WD_STREAM_MODE_TILE_RECOVERY)
    {
        policy->tile_recovery_refresh_started        = false;
        policy->tile_recovery_refresh_sent           = false;
        policy->tile_recovery_wait_seconds           = 0;
        policy->tile_recovery_framebuffer_generation = 0;
        policy->tile_recovery_live_damage_deferred   = false;
    }

    if (wd_stream_mode_video_owns_display(old_mode) && !wd_stream_mode_video_owns_display(mode))
    {
        policy->tile_refresh_pending = true;
    }

    if (wd_stream_mode_uses_video_frames(mode) && !wd_stream_mode_uses_video_frames(old_mode))
    {
        policy->video_recovery_class = WD_VIDEO_RECOVERY_NONE;
        wd_stream_policy_restore_requested_session_fps_locked(policy, "video mode entry");
        if (policy->video_failure_resume_fps != 0)
        {
            const uint16_t resume_fps = wd_video_failure_resume_fps(policy->requested_session_fps, policy->video_failure_resume_fps);
            if (resume_fps != policy->adaptive_capture_fps)
            {
                policy->adaptive_capture_fps = resume_fps;
                wd_frame_pacing_reset(&policy->frame_pacing);
                WD_LOG_DEBUG("stream video cadence resume: %u fps after failed video recovery", resume_fps);
            }
            policy->video_failure_resume_fps      = 0;
            policy->video_frame_rate_good_seconds = 0;
        }
    }

    WD_LOG_DEBUG(
        "stream mode state: %s -> %s reason=%s dirty_avg_pct=%.1f dirty_peak_pct=%.1f budget_pressure_pct=%.1f video_channel=%s "
        "video_encoder=%s bootstrap=%s bootstrap_epoch=%llu recovery_class=%u recovery_epoch=%llu recovery_wait=%u retry_cooldown=%u "
        "planned_resume=%s resume_from=%s",
        wd_stream_mode_name(old_mode), wd_stream_mode_name(mode), reason ? reason : "unspecified", dirty_avg_pct, dirty_peak_pct,
        budget_pressure_pct, video_channel_connected ? "yes" : "no", video_encoder_available ? "yes" : "no",
        policy->video_bootstrap_pending ? "pending" : "complete", (unsigned long long)policy->video_bootstrap_content_epoch,
        (unsigned)policy->video_recovery_class, (unsigned long long)policy->tile_recovery_content_epoch, policy->tile_recovery_wait_seconds,
        policy->video_retry_cooldown_seconds, policy->planned_recovery_resume_video ? "yes" : "no",
        wd_stream_mode_name((enum wd_stream_mode)policy->planned_recovery_source_mode));
}

void wd_stream_policy_update_mode_locked(struct wd_stream_policy* policy, const struct wd_stats* stats, uint16_t total_tiles,
                                         bool video_negotiated, bool video_channel_connected, bool video_encoder_available) {
    if (!policy || !stats || total_tiles == 0)
    {
        return;
    }

    (void)total_tiles;

    if (policy->stream_mode == WD_STREAM_MODE_TILE_RECOVERY)
    {
        policy->video_candidate_seconds = 0;
        return;
    }

    /* Health processing runs before automatic mode selection. Do not let an
     * auto-entry candidate turn VIDEO_RECOVERING back into VIDEO_READY before
     * its keyframe is presented or its retry/timeout path completes. Still
     * allow explicit video disable or transport/encoder loss to fall through. */
    if (wd_video_auto_mode_wait_for_recovery(policy->stream_mode == WD_STREAM_MODE_VIDEO_RECOVERING, policy->video_mode, video_negotiated,
                                             video_channel_connected, video_encoder_available))
    {
        policy->video_candidate_seconds = 0;
        policy->tile_recovery_seconds   = 0;
        return;
    }

    if (policy->video_bootstrap_pending)
    {
        policy->video_candidate_seconds = 0;
        const bool bootstrap_presented  = policy->video_bootstrap_refresh_sent && policy->video_bootstrap_content_epoch != 0 &&
                                          stats->client_tile_content_epoch_presented >= policy->video_bootstrap_content_epoch;
        if (bootstrap_presented)
        {
            WD_LOG_DEBUG("video selection enabled after bootstrap presentation: epoch=%llu",
                         (unsigned long long)policy->video_bootstrap_content_epoch);
            policy->video_bootstrap_pending         = false;
            policy->video_bootstrap_refresh_started = false;
            policy->video_bootstrap_refresh_sent    = false;
            policy->video_bootstrap_wait_seconds    = 0;
        }
        else if (policy->video_bootstrap_refresh_sent && policy->video_bootstrap_wait_seconds < UINT32_MAX)
        {
            policy->video_bootstrap_wait_seconds++;
        }
        return;
    }

    const bool video_retry_cooldown_active = policy->video_retry_cooldown_seconds != 0;
    if (video_retry_cooldown_active)
    {
        policy->video_retry_cooldown_seconds--;
    }

    const uint64_t sample_count        = stats->stream_mode_frame_samples != 0 ? stats->stream_mode_frame_samples : 1ull;
    const double   dirty_avg_pct       = wd_stream_coverage_pct(stats->stream_mode_dirty_coverage_per_mille_sum / sample_count);
    const double   dirty_peak_pct      = wd_stream_coverage_pct(stats->stream_mode_dirty_coverage_per_mille_peak);
    const double   budget_pressure_pct = ((double)stats->stream_mode_budget_pressure_frames / (double)sample_count) * 100.0;

    const uint8_t min_dirty_pct =
        policy->video_min_dirty_percent != 0 ? policy->video_min_dirty_percent : WD_VIDEO_MIN_DIRTY_PERCENT_DEFAULT;
    const uint32_t fallback_wire_per_base = WD_BASE_TILE_WIDTH * WD_BASE_TILE_HEIGHT * WD_BYTES_PER_PIXEL + WD_UDP_TILE_HEADER_MAX_SIZE;
    const uint64_t estimated_tile_demand  = wd_tile_estimate_demand_bytes_per_second(
        stats->stream_mode_frame_samples, stats->stream_mode_dirty_coverage_per_mille_sum, stats->tile_choice_chosen_wire_sum,
        stats->tile_choice_covered_base_tiles, total_tiles, policy->requested_session_fps, fallback_wire_per_base);
    const struct wd_video_auto_entry_metrics entry_metrics = {
        .frame_samples                          = stats->stream_mode_frame_samples,
        .changed_frame_samples                  = stats->stream_mode_changed_frame_samples,
        .dirty_coverage_per_mille_sum           = stats->stream_mode_dirty_coverage_per_mille_sum,
        .dirty_coverage_per_mille_peak          = stats->stream_mode_dirty_coverage_per_mille_peak,
        .tile_wire_bytes                        = stats->udp_fresh_bytes_sent,
        .estimated_tile_demand_bytes_per_second = estimated_tile_demand,
        .tile_budget_bytes_per_second           = policy->adaptive_tile_fresh_bytes_per_second,
        .send_pressure_events                   = stats->udp_send_pressure_drops,
        .requested_session_fps                  = policy->requested_session_fps,
        .adaptive_capture_fps                   = policy->adaptive_capture_fps,
        .minimum_dirty_percent                  = min_dirty_pct,
        .selection_suppressed                   = stats->stream_mode_full_refresh_samples != 0,
    };
    const struct wd_video_auto_entry_result auto_entry = wd_video_auto_entry_evaluate(&entry_metrics);

    const uint8_t exit_dirty_pct =
        policy->video_exit_dirty_percent != 0 ? policy->video_exit_dirty_percent : WD_VIDEO_EXIT_DIRTY_PERCENT_DEFAULT;
    const uint16_t exit_seconds = policy->video_exit_seconds != 0 ? policy->video_exit_seconds : WD_VIDEO_EXIT_SECONDS_DEFAULT;

    const bool low_dirty = stats->stream_mode_frame_samples != 0 && dirty_avg_pct <= (double)exit_dirty_pct;
    const bool video_ready =
        wd_video_control_allows_entry(policy->video_mode, video_negotiated, video_channel_connected, video_encoder_available);
    const bool video_forced   = policy->video_mode == WD_VIDEO_MODE_FORCE;
    const bool video_disabled = policy->video_mode == WD_VIDEO_MODE_OFF;

    const enum wd_planned_video_resume_action planned_resume_action = wd_planned_video_resume_decide(
        policy->planned_recovery_resume_video, policy->stream_mode == WD_STREAM_MODE_TILE_RECOVERY, policy->video_bootstrap_pending,
        policy->video_mode, video_negotiated, video_channel_connected, video_encoder_available);
    if (planned_resume_action == WD_PLANNED_VIDEO_RESUME_CLEAR)
    {
        WD_LOG_DEBUG("planned video resume cleared: mode=%s negotiated=%s channel=%s encoder=%s", video_disabled ? "off" : "enabled",
                     video_negotiated ? "yes" : "no", video_channel_connected ? "yes" : "no", video_encoder_available ? "yes" : "no");
        policy->planned_recovery_resume_video = false;
        policy->planned_recovery_source_mode  = WD_STREAM_MODE_TILES;
    }
    else if (planned_resume_action == WD_PLANNED_VIDEO_RESUME_ENTER && policy->stream_mode == WD_STREAM_MODE_TILES)
    {
        const enum wd_stream_mode source_mode      = (enum wd_stream_mode)policy->planned_recovery_source_mode;
        policy->planned_recovery_resume_video      = false;
        policy->planned_recovery_source_mode       = WD_STREAM_MODE_TILES;
        policy->video_candidate_seconds            = 0;
        policy->tile_recovery_seconds              = 0;
        policy->tile_refresh_pending               = false;
        policy->tile_recovery_live_damage_deferred = false;
        wd_stream_policy_set_mode_locked(
            policy, WD_STREAM_MODE_VIDEO_READY, WD_VIDEO_RECOVERY_NONE,
            source_mode == WD_STREAM_MODE_VIDEO_READY ? "resume selected video after resize" : "resume video after resize", dirty_avg_pct,
            dirty_peak_pct, budget_pressure_pct, video_channel_connected, video_encoder_available);
        return;
    }
    const bool video_entry_candidate = !video_disabled &&
                                       wd_video_entry_allowed(policy->video_bootstrap_pending, false, video_retry_cooldown_active ? 1u : 0u,
                                                              video_forced, (enum wd_video_recovery_class)policy->video_recovery_class) &&
                                       (video_forced || auto_entry.candidate);

    if (auto_entry.candidate && policy->stream_mode != WD_STREAM_MODE_VIDEO_ACTIVE)
    {
        WD_LOG_DEBUG("video auto candidate: changed_frames=%u%% dirty_avg=%u%% observed_fresh=%u%% predicted_fresh=%u%% send_pressure=%llu",
                     (unsigned)auto_entry.changed_frame_percent, (unsigned)auto_entry.average_dirty_percent,
                     (unsigned)auto_entry.tile_budget_percent, (unsigned)auto_entry.predicted_demand_percent,
                     (unsigned long long)stats->udp_send_pressure_drops);
    }

    if (video_disabled || !video_ready)
    {
        policy->video_candidate_seconds = 0;
        policy->tile_recovery_seconds   = 0;
        if (policy->stream_mode != WD_STREAM_MODE_TILES)
        {
            wd_stream_policy_set_mode_locked(
                policy, wd_stream_mode_video_owns_display(policy->stream_mode) ? WD_STREAM_MODE_TILE_RECOVERY : WD_STREAM_MODE_TILES,
                wd_stream_mode_video_owns_display(policy->stream_mode) ? WD_VIDEO_RECOVERY_FAILURE : WD_VIDEO_RECOVERY_NONE,
                video_disabled ? "video disabled" : "video unavailable", dirty_avg_pct, dirty_peak_pct, budget_pressure_pct,
                video_channel_connected, video_encoder_available);
        }
        return;
    }

    if (video_entry_candidate)
    {
        policy->tile_recovery_seconds = 0;

        if (policy->stream_mode == WD_STREAM_MODE_VIDEO_ACTIVE || policy->stream_mode == WD_STREAM_MODE_VIDEO_READY)
        {
            return;
        }

        if (policy->video_candidate_seconds < UINT32_MAX)
        {
            policy->video_candidate_seconds++;
        }

        const uint16_t enter_seconds = policy->video_enter_seconds != 0 ? policy->video_enter_seconds : WD_VIDEO_ENTER_SECONDS_DEFAULT;
        if (video_forced || policy->video_candidate_seconds >= enter_seconds)
        {
            wd_stream_policy_set_mode_locked(policy, WD_STREAM_MODE_VIDEO_READY, WD_VIDEO_RECOVERY_NONE,
                                             video_forced ? "video forced" : "sustained tile cost", dirty_avg_pct, dirty_peak_pct,
                                             budget_pressure_pct, video_channel_connected, video_encoder_available);
        }
        else
        {
            wd_stream_policy_set_mode_locked(policy, WD_STREAM_MODE_VIDEO_CANDIDATE, WD_VIDEO_RECOVERY_NONE, "sustained tile cost observed",
                                             dirty_avg_pct, dirty_peak_pct, budget_pressure_pct, video_channel_connected,
                                             video_encoder_available);
        }
        return;
    }

    if (policy->stream_mode == WD_STREAM_MODE_TILES)
    {
        policy->video_candidate_seconds = 0;
        policy->tile_recovery_seconds   = 0;
        return;
    }

    policy->video_candidate_seconds = 0;

    if (video_forced)
    {
        policy->tile_recovery_seconds = 0;
        return;
    }

    if (!low_dirty)
    {
        policy->tile_recovery_seconds = 0;
        return;
    }

    if (policy->tile_recovery_seconds < UINT32_MAX)
    {
        policy->tile_recovery_seconds++;
    }

    if (policy->tile_recovery_seconds >= exit_seconds)
    {
        wd_stream_policy_set_mode_locked(policy, WD_STREAM_MODE_TILE_RECOVERY, WD_VIDEO_RECOVERY_PLANNED, "tile exit criteria stable",
                                         dirty_avg_pct, dirty_peak_pct, budget_pressure_pct, video_channel_connected,
                                         video_encoder_available);
        policy->tile_recovery_seconds = 0;
    }
}

void wd_stream_policy_set_link_rate(struct wd_stream_policy* policy, uint64_t bytes_per_second, bool audio_enabled,
                                    uint32_t audio_bitrate_bits_per_second) {
    if (!policy)
    {
        return;
    }

    const uint64_t rate                  = wd_bandwidth_clamp_link_rate(bytes_per_second);
    policy->safe_link_bytes_per_second   = rate;
    policy->recent_link_bytes_per_second = rate;
    policy->bandwidth_audio_enabled      = audio_enabled;
    policy->bandwidth_audio_bitrate      = audio_enabled ? audio_bitrate_bits_per_second : 0;
    policy->link_good_seconds            = 0;
    policy->link_loss_seconds            = 0;
    wd_stream_policy_rebuild_bandwidth_plan_locked(policy, WD_BANDWIDTH_MODE_TILES);
    wd_stream_policy_reset_tokens(policy);
}

static uint64_t wd_stream_policy_tile_media_rate_floor(const struct wd_stream_policy* policy) {
    uint64_t floor = policy ? policy->tile_media_floor_bytes_per_second : 0;
    if (floor == 0)
    {
        floor = WD_UDP_RATE_MIN_BYTES_PER_SECOND;
    }
    return wd_bandwidth_clamp_link_rate(floor);
}

static uint64_t wd_stream_policy_tile_media_rate_ceiling(const struct wd_stream_policy* policy) {
    uint64_t ceiling = policy ? policy->tile_media_ceiling_bytes_per_second : 0;
    if (ceiling == 0)
    {
        ceiling = WD_UDP_RATE_MAX_BYTES_PER_SECOND;
    }
    return wd_bandwidth_clamp_link_rate(ceiling);
}

static void wd_stream_policy_set_tile_media_rate_locked(struct wd_stream_policy* policy, uint64_t rate) {
    if (!policy)
    {
        return;
    }

    uint64_t floor   = wd_stream_policy_tile_media_rate_floor(policy);
    uint64_t ceiling = wd_stream_policy_tile_media_rate_ceiling(policy);

    rate = wd_bandwidth_clamp_link_rate(rate);
    if (rate < floor)
    {
        rate = floor;
    }
    if (rate > ceiling)
    {
        rate = ceiling;
    }

    if (rate == policy->tile_media_bytes_per_second)
    {
        return;
    }

    policy->tile_media_bytes_per_second = rate;
    policy->adaptive_tile_fresh_bytes_per_second =
        rate > policy->tile_repair_bytes_per_second ? rate - policy->tile_repair_bytes_per_second : 0;
    wd_bandwidth_bucket_reset(&policy->fresh_tile_bucket);
}

uint16_t wd_stream_policy_effective_fps_locked(const struct wd_stream_policy* policy) {
    uint16_t fps = policy ? policy->adaptive_capture_fps : 0;
    if (fps == 0 && policy)
    {
        fps = policy->requested_session_fps;
    }
    if (fps == 0)
    {
        fps = WD_DEFAULT_SESSION_FPS;
    }
    if (fps < WD_STREAM_FPS_MIN)
    {
        fps = WD_STREAM_FPS_MIN;
    }
    if (fps > WD_MAX_SESSION_FPS)
    {
        fps = WD_MAX_SESSION_FPS;
    }
    return fps;
}

uint16_t wd_stream_policy_capture_pacing_fps_locked(const struct wd_stream_policy* policy, uint16_t output_refresh_hz) {
    uint16_t fps = wd_stream_policy_effective_fps_locked(policy);

    if (policy && policy->stream_mode == WD_STREAM_MODE_VIDEO_ACTIVE)
    {
        /* Limit redundant readback/copy work, not the negotiated framerate:
         * changing config.target_fps would repeatedly reopen libaom. */
        fps = wd_video_encode_pacing_cap(fps, policy->video_encode_ewma_ns, policy->video_encode_pacing_samples);
    }

    if (policy && !policy->client_render_visible && fps > WD_STREAM_HIDDEN_CLIENT_FPS)
    {
        fps = WD_STREAM_HIDDEN_CLIENT_FPS;
    }

    if (fps < WD_STREAM_FPS_MIN)
    {
        fps = WD_STREAM_FPS_MIN;
    }

    if (policy)
    {
        fps = wd_video_encode_pacing_cap(fps, policy->capture_service_ewma_ns, policy->capture_service_samples);
    }
    return wd_cap_periodic_capture_fps(fps, output_refresh_hz);
}

static bool wd_stream_client_packet_loss_sample(const struct wd_stats* stats) {
    if (!stats || stats->client_stats_rx == 0 || stats->client_udp_packets_rx < WD_STREAM_CLIENT_COMPLETION_MIN_PACKETS)
    {
        return false;
    }

    return stats->client_completed_packets * 100ull < stats->client_udp_packets_rx * (uint64_t)WD_STREAM_CLIENT_COMPLETION_LOSS_PERCENT;
}

static bool wd_stream_client_render_pressure_sample(const struct wd_stream_policy* policy, const struct wd_stats* stats) {
    if (!policy || !stats || stats->client_stats_rx == 0)
    {
        return false;
    }

    if (stats->client_render_hidden_reports != 0 || stats->client_render_visible_reports == 0)
    {
        return false;
    }

    const uint16_t effective_fps = wd_stream_policy_effective_fps_locked(policy);
    if (effective_fps == 0 || stats->stream_mode_changed_frame_samples == 0)
    {
        return false;
    }

    /* A tile client has no reason to present at the configured FPS when the
     * scene is static. Compare remote presentations only with scene frames
     * that actually produced changed pixels. Cap demand by the number of FPS
     * slots covered by the received one-second reports so a delayed health
     * sample cannot manufacture impossible demand. */
    const uint64_t report_capacity = (uint64_t)effective_fps * (uint64_t)stats->client_stats_rx;
    const uint64_t render_demand =
        stats->stream_mode_changed_frame_samples < report_capacity ? stats->stream_mode_changed_frame_samples : report_capacity;

    if (render_demand != 0 && stats->client_render_frames * 100ull < render_demand * WD_STREAM_CLIENT_RENDER_FPS_PRESSURE_PERCENT)
    {
        return true;
    }

    /* Present latency is useful telemetry, but a client can report high
     * SDL_RenderPresent() samples because it was allowed to over-present local
     * dirty updates, because the window system briefly blocked, or because a
     * single visible sample spiked. Input-to-present latency is even broader
     * telemetry because it includes server scheduling, application damage
     * behavior, link/repair delays, and input-sequence correlation. Neither
     * latency metric should ratchet the sender down by itself. */
    return false;
}

static bool wd_stream_client_reporting_tile_loss_locked(const struct wd_stream_policy* policy, const struct wd_stats* stats) {
    if (stats &&
        (stats->client_partial_tiles_timed_out != 0 || stats->client_retx_requests_tx != 0 || wd_stream_client_packet_loss_sample(stats)))
    {
        return true;
    }

    return policy && policy->multipacket_loss_cooldown_seconds != 0;
}

static void wd_stream_policy_update_frame_rate_locked(struct wd_stream_policy* policy, struct wd_stats* stats, bool frame_pressure,
                                                      bool strong_pressure, const char* pressure_reason) {
    if (!policy || !stats)
    {
        return;
    }

    (void)pressure_reason;

    if (policy->requested_session_fps == 0)
    {
        policy->requested_session_fps = WD_DEFAULT_SESSION_FPS;
    }
    if (policy->adaptive_capture_fps == 0)
    {
        policy->adaptive_capture_fps = policy->requested_session_fps;
    }

    uint16_t old_fps = wd_stream_policy_effective_fps_locked(policy);

    if (frame_pressure)
    {
        policy->frame_rate_good_seconds = 0;

        uint32_t decrease_percent = strong_pressure ? WD_STREAM_FPS_PRESSURE_DECREASE_PERCENT : WD_STREAM_FPS_DECREASE_PERCENT;
        uint32_t new_fps          = ((uint32_t)old_fps * decrease_percent) / 100u;
        if (new_fps >= old_fps && old_fps > WD_STREAM_FPS_MIN)
        {
            new_fps = old_fps - 1u;
        }
        if (new_fps < WD_STREAM_FPS_MIN)
        {
            new_fps = WD_STREAM_FPS_MIN;
        }

        if ((uint16_t)new_fps != old_fps)
        {
            policy->adaptive_capture_fps = (uint16_t)new_fps;
            wd_frame_pacing_reset(&policy->frame_pacing);
            stats->frame_rate_downshifts++;
            WD_LOG_DEBUG("stream capture rate down: %u -> %u fps due to %s", old_fps, (unsigned)new_fps,
                         pressure_reason ? pressure_reason : "stream pressure");
        }
        return;
    }

    bool useful_activity = stats->udp_tiles_sent != 0 || stats->dirty_tiles != 0 || stats->client_tiles_completed != 0;
    if (!useful_activity)
    {
        policy->frame_rate_good_seconds = 0;
        return;
    }

    if (old_fps >= policy->requested_session_fps)
    {
        policy->adaptive_capture_fps    = policy->requested_session_fps;
        policy->frame_rate_good_seconds = 0;
        return;
    }

    policy->frame_rate_good_seconds++;
    if (policy->frame_rate_good_seconds < WD_STREAM_FPS_GOOD_SECONDS_TO_INCREASE)
    {
        return;
    }

    policy->frame_rate_good_seconds = 0;

    uint32_t percent_fps = ((uint32_t)old_fps * WD_STREAM_FPS_INCREASE_PERCENT) / 100u;
    uint32_t new_fps     = percent_fps > (uint32_t)old_fps ? percent_fps : (uint32_t)old_fps + 1u;
    if (new_fps > policy->requested_session_fps)
    {
        new_fps = policy->requested_session_fps;
    }

    if ((uint16_t)new_fps != old_fps)
    {
        policy->adaptive_capture_fps = (uint16_t)new_fps;
        wd_frame_pacing_reset(&policy->frame_pacing);
        stats->frame_rate_upshifts++;
        WD_LOG_DEBUG("stream capture rate up: %u -> %u fps", old_fps, (unsigned)new_fps);
    }
}

static void wd_stream_policy_update_tile_media_rate_locked(struct wd_stream_policy* policy, struct wd_stats* stats, bool rate_pressure) {
    if (!policy || !stats)
    {
        return;
    }

    const bool useful_tile_activity = stats->udp_tiles_sent != 0 || stats->dirty_tiles != 0 || stats->client_tiles_completed != 0;
    uint64_t   old_rate             = wd_bandwidth_clamp_link_rate(policy->tile_media_bytes_per_second);
    uint64_t   new_rate             = old_rate;

    if (rate_pressure)
    {
        policy->link_good_seconds = 0;
        if (policy->link_loss_seconds < UINT32_MAX)
        {
            policy->link_loss_seconds++;
        }

        if (policy->link_loss_seconds < WD_STREAM_LINK_LOSS_SECONDS_TO_DECREASE)
        {
            return;
        }

        policy->link_loss_seconds = 0;

        new_rate = old_rate * (uint64_t)WD_STREAM_RATE_PRESSURE_DECREASE_PERCENT / 100ull;

        wd_stream_policy_set_tile_media_rate_locked(policy, new_rate);
        if (policy->tile_media_bytes_per_second != old_rate)
        {
            stats->rate_decreases++;
            WD_LOG_DEBUG("stream tile-media budget down: %llu -> %llu KiB/s due to UDP send pressure",
                         (unsigned long long)(old_rate / 1024ull), (unsigned long long)(policy->tile_media_bytes_per_second / 1024ull));
        }
        return;
    }

    policy->link_loss_seconds = 0;
    if (!useful_tile_activity)
    {
        policy->link_good_seconds = 0;
        return;
    }

    if (policy->link_good_seconds < UINT32_MAX)
    {
        policy->link_good_seconds++;
    }
    if (policy->link_good_seconds < WD_STREAM_LINK_GOOD_SECONDS_TO_INCREASE)
    {
        return;
    }

    policy->link_good_seconds = 0;

    uint64_t percent_rate = old_rate * (uint64_t)WD_STREAM_RATE_INCREASE_PERCENT / 100ull;
    uint64_t step_rate    = old_rate + WD_STREAM_RATE_INCREASE_MIN_BYTES;
    new_rate              = percent_rate > step_rate ? percent_rate : step_rate;

    wd_stream_policy_set_tile_media_rate_locked(policy, new_rate);
    if (policy->tile_media_bytes_per_second != old_rate)
    {
        stats->rate_increases++;
        WD_LOG_DEBUG("stream tile-media budget up: %llu -> %llu KiB/s", (unsigned long long)(old_rate / 1024ull),
                     (unsigned long long)(policy->tile_media_bytes_per_second / 1024ull));
    }
}

static void wd_stream_policy_update_video_frame_rate_locked(struct wd_stream_policy* policy, struct wd_stats* stats,
                                                            enum wd_client_video_health_class health) {
    if (!policy || !stats)
    {
        return;
    }
    const uint16_t current_fps       = wd_stream_policy_effective_fps_locked(policy);
    uint64_t       average_decode_ns = 0;
    if (stats->client_video_decode_samples != 0)
    {
        average_decode_ns = stats->client_video_decode_sum_ns / stats->client_video_decode_samples;
    }
    if (average_decode_ns != 0)
    {
        policy->video_decode_ewma_ns =
            wd_video_decode_ewma_update(policy->video_decode_ewma_ns, average_decode_ns, WD_STREAM_VIDEO_DECODE_EWMA_NEW_NUMERATOR,
                                        WD_STREAM_VIDEO_DECODE_EWMA_DENOMINATOR);
    }

    const uint16_t safe_decode_fps =
        wd_video_safe_decode_fps(policy->video_decode_ewma_ns, policy->requested_session_fps, WD_STREAM_VIDEO_DECODE_HEADROOM_PERCENT);
    policy->video_decode_safe_fps = safe_decode_fps;

    const bool sustained_present_pressure =
        wd_video_present_overflow_pressure(stats->client_video_queue_overflow_drops, stats->client_video_frames_presented);
    const bool decode_queue_pressure =
        wd_video_decode_queue_pressure(stats->client_video_decode_queue_depth_max, stats->client_video_decode_queue_capacity);
    const bool cadence_pressure = wd_video_cadence_window_pressure(
        policy->client_render_visible, policy->client_window_focused, sustained_present_pressure, decode_queue_pressure,
        stats->client_video_decode_queue_drops != 0 || health == WD_CLIENT_VIDEO_HEALTH_DECODER_OVERLOADED);
    const uint16_t downshift_target =
        wd_video_cadence_downshift_target(current_fps, policy->requested_session_fps, safe_decode_fps, cadence_pressure, WD_STREAM_FPS_MIN,
                                          WD_STREAM_VIDEO_FPS_DEADBAND, WD_STREAM_VIDEO_OVERLOAD_DECREASE_PERCENT);
    if (downshift_target < current_fps)
    {
        policy->video_frame_rate_good_seconds = 0;
        policy->adaptive_capture_fps          = downshift_target;
        wd_frame_pacing_reset(&policy->frame_pacing);
        stats->frame_rate_downshifts++;
        WD_LOG_DEBUG("stream video cadence down: %u -> %u fps reason=%s decode_ewma_ms=%.2f safe_fps=%u", current_fps, downshift_target,
                     health == WD_CLIENT_VIDEO_HEALTH_DECODER_OVERLOADED ? "decoder overload"
                     : sustained_present_pressure                        ? "sustained presentation replacements"
                     : decode_queue_pressure                             ? "decode queue pressure"
                                                                         : "decode capacity",
                     (double)policy->video_decode_ewma_ns / 1000000.0, safe_decode_fps);
        return;
    }
    if (!wd_video_cadence_window_can_upshift(policy->client_render_visible, policy->client_window_focused) ||
        health != WD_CLIENT_VIDEO_HEALTH_NORMAL || stats->client_video_frames_presented == 0 ||
        current_fps >= policy->requested_session_fps)
    {
        policy->video_frame_rate_good_seconds = 0;
        return;
    }
    if (++policy->video_frame_rate_good_seconds < WD_STREAM_VIDEO_FPS_GOOD_SECONDS_TO_INCREASE)
    {
        return;
    }
    policy->video_frame_rate_good_seconds = 0;
    const uint16_t next = wd_video_cadence_upshift_target(current_fps, policy->requested_session_fps, safe_decode_fps,
                                                          WD_STREAM_VIDEO_FPS_DEADBAND, WD_STREAM_VIDEO_FPS_INCREASE_STEP);
    if (next != current_fps)
    {
        policy->adaptive_capture_fps = next;
        wd_frame_pacing_reset(&policy->frame_pacing);
        stats->frame_rate_upshifts++;
        WD_LOG_DEBUG("stream video cadence up: %u -> %u fps after sustained decoder health decode_ewma_ms=%.2f safe_fps=%u", current_fps,
                     next, (double)policy->video_decode_ewma_ns / 1000000.0, safe_decode_fps);
    }
}

void wd_stream_policy_update_health_locked(struct wd_stream_policy* policy, struct wd_stats* stats, bool probing_tile_budget) {
    if (!policy || !stats)
    {
        return;
    }

    if (stats->client_render_hidden_reports != 0)
    {
        policy->client_render_visible = false;
    }
    else if (stats->client_render_visible_reports != 0)
    {
        policy->client_render_visible = true;
    }
    /* Treat a mixed interval conservatively as unfocused. New reports from a
     * restored window will allow normal rate increases on the next tick. */
    if (stats->client_window_unfocused_reports != 0)
    {
        policy->client_window_focused = false;
    }
    else if (stats->client_window_focused_reports != 0)
    {
        policy->client_window_focused = true;
    }

    if (policy->stream_mode == WD_STREAM_MODE_TILE_RECOVERY)
    {
        const enum wd_tile_recovery_action recovery_action = wd_tile_recovery_decide(
            policy->tile_recovery_refresh_sent, policy->tile_recovery_content_epoch, stats->client_tile_content_epoch_presented,
            policy->tile_recovery_wait_seconds, WD_STREAM_TILE_RECOVERY_TIMEOUT_SECONDS);
        if (recovery_action != WD_TILE_RECOVERY_WAIT)
        {
            const bool resume_planned_video      = recovery_action == WD_TILE_RECOVERY_COMPLETE_PRESENTED &&
                                                   policy->video_recovery_class == WD_VIDEO_RECOVERY_PLANNED &&
                                                   policy->planned_recovery_resume_video;
            policy->video_retry_cooldown_seconds = resume_planned_video ? 0 : WD_STREAM_VIDEO_RETRY_COOLDOWN_SECONDS;
            if (recovery_action == WD_TILE_RECOVERY_COMPLETE_TIMEOUT)
            {
                policy->video_recovery_class          = WD_VIDEO_RECOVERY_FAILURE;
                policy->planned_recovery_resume_video = false;
                policy->planned_recovery_source_mode  = WD_STREAM_MODE_TILES;
            }
            if (policy->tile_recovery_live_damage_deferred)
            {
                /* If video cannot resume on the same controller tick, force a
                 * fresh tile snapshot so damage coalesced behind the recovery
                 * barrier is not lost. The planned-resume path clears this
                 * request before entering VIDEO_READY. */
                policy->tile_refresh_pending = true;
            }
            wd_stream_policy_set_mode_locked(policy, WD_STREAM_MODE_TILES, WD_VIDEO_RECOVERY_NONE,
                                             recovery_action == WD_TILE_RECOVERY_COMPLETE_PRESENTED ? "client presented recovery tiles"
                                                                                                    : "tile recovery presentation timeout",
                                             0.0, 0.0, 0.0, true, true);
        }
        else if (policy->tile_recovery_refresh_sent && policy->tile_recovery_wait_seconds < UINT32_MAX)
        {
            policy->tile_recovery_wait_seconds++;
        }
        policy->video_client_failure_seconds = 0;
        return;
    }

    const bool send_pressure = stats->udp_send_pressure_drops != 0;
    /*
     * dirty_budget_blocked means the sender had fresh dirty work ready, but
     * the current fresh-tile allocation could not admit the next tile.
     * That is different from socket send pressure: the link may be healthy,
     * but the requested FPS is too high for the available stream budget and
     * frame size.  Treat it as frame-rate pressure so the sender accumulates
     * more byte tokens per output frame instead of visually dribbling partial
     * frame coverage at the nominal FPS.  Keep byte-budget adaptation tied to
     * real UDP send pressure below.
     */
    const uint64_t normal_dirty_budget_blocked = stats->dirty_budget_blocked > stats->dirty_budget_blocked_full_refresh
                                                     ? stats->dirty_budget_blocked - stats->dirty_budget_blocked_full_refresh
                                                     : 0;
    const bool     budget_frame_pressure =
        !probing_tile_budget && normal_dirty_budget_blocked != 0 && (stats->dirty_tiles != 0 || stats->udp_fresh_tiles_sent != 0);
    const bool client_render_pressure_sample = wd_stream_client_render_pressure_sample(policy, stats);
    if (!policy->client_render_visible || !client_render_pressure_sample)
    {
        policy->client_render_pressure_seconds = 0;
    }
    else if (policy->client_render_pressure_seconds < UINT32_MAX)
    {
        policy->client_render_pressure_seconds++;
    }
    const bool client_render_pressure = policy->client_render_pressure_seconds >= WD_STREAM_CLIENT_RENDER_PRESSURE_SECONDS_TO_DECREASE;
    const bool client_render_pressure_warming = client_render_pressure_sample && !client_render_pressure;
    const bool client_packet_loss             = wd_stream_client_packet_loss_sample(stats);
    const bool client_tile_repair             = stats->client_partial_tiles_timed_out != 0 || stats->client_retx_requests_tx != 0;

    const bool video_frame_mode = wd_stream_mode_uses_video_frames(policy->stream_mode);

    if (video_frame_mode)
    {
        const uint32_t immediate_feedback_flags = policy->video_feedback_flags;
        policy->video_feedback_pending          = false;
        policy->video_feedback_flags            = 0;

        const enum wd_video_feedback_action immediate_feedback_action = wd_video_feedback_action_classify(immediate_feedback_flags);
        if (policy->stream_mode == WD_STREAM_MODE_VIDEO_ACTIVE && immediate_feedback_action == WD_VIDEO_FEEDBACK_ACTION_FALLBACK_TILES)
        {
            wd_stream_log_video_health_decision_locked(policy, stats, WD_CLIENT_VIDEO_HEALTH_HARD_FAILURE, 1, immediate_feedback_flags,
                                                       "fallback-tiles");
            wd_stream_policy_set_mode_locked(policy, WD_STREAM_MODE_TILE_RECOVERY, WD_VIDEO_RECOVERY_FAILURE,
                                             "client reported a hard video failure", 0.0, 0.0, 0.0, true, true);
            return;
        }

        if (policy->stream_mode == WD_STREAM_MODE_VIDEO_ACTIVE && immediate_feedback_action == WD_VIDEO_FEEDBACK_ACTION_RECOVER_IN_VIDEO)
        {
            wd_stream_policy_update_video_frame_rate_locked(policy, stats, WD_CLIENT_VIDEO_HEALTH_DECODER_OVERLOADED);
            policy->video_frame_rate_good_seconds  = 0;
            policy->video_recovery_attempts        = 1;
            policy->video_recovery_wait_seconds    = 0;
            policy->video_recovery_keyframe_queued = false;
            policy->video_recovery_keyframe_id     = 0;
            wd_stream_log_video_health_decision_locked(policy, stats, WD_CLIENT_VIDEO_HEALTH_DECODER_OVERLOADED, 1,
                                                       immediate_feedback_flags, "recover-in-video");
            wd_stream_policy_set_mode_locked(policy, WD_STREAM_MODE_VIDEO_RECOVERING, WD_VIDEO_RECOVERY_FAILURE,
                                             "client decoder overloaded; recovering in video", 0.0, 0.0, 0.0, true, true);
            return;
        }

        if (policy->stream_mode == WD_STREAM_MODE_VIDEO_RECOVERING)
        {
            const enum wd_video_recovery_action action = wd_video_recovery_decide(
                policy->video_recovery_keyframe_queued, policy->video_recovery_keyframe_id, stats->client_video_last_frame_id_presented,
                policy->video_recovery_wait_seconds, WD_STREAM_VIDEO_RECOVERY_TIMEOUT_SECONDS, policy->video_recovery_attempts,
                WD_STREAM_VIDEO_RECOVERY_MAX_ATTEMPTS);
            if (action == WD_VIDEO_RECOVERY_ACTION_PRESENTED)
            {
                wd_stream_policy_set_mode_locked(policy, WD_STREAM_MODE_VIDEO_ACTIVE, WD_VIDEO_RECOVERY_NONE,
                                                 "client presented recovery keyframe", 0.0, 0.0, 0.0, true, true);
                policy->video_recovery_attempts        = 0;
                policy->video_recovery_wait_seconds    = 0;
                policy->video_recovery_keyframe_queued = false;
                policy->video_recovery_keyframe_id     = 0;
            }
            else if (action == WD_VIDEO_RECOVERY_ACTION_RETRY_KEYFRAME)
            {
                policy->video_recovery_attempts++;
                policy->video_recovery_wait_seconds    = 0;
                policy->video_recovery_keyframe_queued = false;
                policy->video_recovery_keyframe_id     = 0;
                WD_LOG_WARN("video recovery keyframe retry: attempt=%u/%u", policy->video_recovery_attempts,
                            WD_STREAM_VIDEO_RECOVERY_MAX_ATTEMPTS);
            }
            else if (action == WD_VIDEO_RECOVERY_ACTION_FALLBACK_TILES)
            {
                wd_stream_log_video_health_decision_locked(policy, stats, WD_CLIENT_VIDEO_HEALTH_PIPELINE_STALL,
                                                           policy->video_recovery_wait_seconds, 0, "fallback-tiles");
                wd_stream_policy_set_mode_locked(policy, WD_STREAM_MODE_TILE_RECOVERY, WD_VIDEO_RECOVERY_FAILURE,
                                                 "video recovery keyframe was not presented", 0.0, 0.0, 0.0, true, true);
                policy->video_recovery_attempts     = 0;
                policy->video_recovery_wait_seconds = 0;
            }
            else if (policy->video_recovery_wait_seconds < UINT32_MAX)
            {
                policy->video_recovery_wait_seconds++;
            }
            policy->video_client_failure_seconds = 0;
            return;
        }

        const struct wd_client_video_health_metrics video_health_metrics = {
            .server_frames_tx                        = stats->video_frames_tx,
            .client_reports                          = stats->client_stats_rx,
            .client_frames_seen                      = stats->client_video_data_frames_rx + stats->client_video_frames_rx,
            .client_frames_decoded                   = stats->client_video_frames_decoded,
            .client_frames_presented                 = stats->client_video_frames_presented,
            .client_decode_failures                  = stats->client_video_decode_failed,
            .client_publish_failures                 = stats->client_video_publish_failed,
            .client_need_keyframe_drops              = stats->client_video_need_keyframe_drops,
            .client_audio_video_sync_holds           = stats->client_audio_video_sync_holds,
            .client_decode_queue_drops               = stats->client_video_decode_queue_drops,
            .client_decode_queue_depth               = stats->client_video_decode_queue_depth,
            .client_decode_queue_depth_max           = stats->client_video_decode_queue_depth_max,
            .client_decode_queue_capacity            = stats->client_video_decode_queue_capacity,
            .client_audio_video_startup_timeouts     = stats->client_audio_video_startup_timeouts,
            .client_audio_video_startup_hold_ms      = stats->client_audio_video_startup_hold_ms,
            .client_audio_playback_state             = stats->client_audio_playback_state,
            .client_queue_depth                      = stats->client_video_queue_depth,
            .client_queue_depth_max                  = stats->client_video_queue_depth_max,
            .client_audio_video_sync_hold_current_ms = stats->client_audio_video_sync_hold_current_ms,
        };
        const enum wd_client_video_health_class video_health = wd_video_health_for_window(
            wd_client_video_health_classify(&video_health_metrics), policy->client_render_visible, policy->client_window_focused);
        wd_stream_policy_update_video_frame_rate_locked(policy, stats, video_health);

        if (video_health == WD_CLIENT_VIDEO_HEALTH_DECODER_OVERLOADED || video_health == WD_CLIENT_VIDEO_HEALTH_AWAITING_KEYFRAME)
        {
            policy->video_recovery_attempts        = 1;
            policy->video_recovery_wait_seconds    = 0;
            policy->video_recovery_keyframe_queued = false;
            policy->video_recovery_keyframe_id     = 0;
            wd_stream_log_video_health_decision_locked(policy, stats, video_health, 1, 0, "recover-in-video");
            wd_stream_policy_set_mode_locked(policy, WD_STREAM_MODE_VIDEO_RECOVERING, WD_VIDEO_RECOVERY_FAILURE,
                                             wd_client_video_health_name(video_health), 0.0, 0.0, 0.0, true, true);
            policy->video_client_failure_seconds = 0;
            policy->video_client_failure_class   = WD_CLIENT_VIDEO_HEALTH_IDLE;
            return;
        }

        const struct wd_video_health_streak failure_streak = wd_video_health_streak_update(
            (struct wd_video_health_streak){
                .health  = (enum wd_client_video_health_class)policy->video_client_failure_class,
                .seconds = policy->video_client_failure_seconds,
            },
            video_health);
        policy->video_client_failure_class   = (uint8_t)failure_streak.health;
        policy->video_client_failure_seconds = failure_streak.seconds;

        if (policy->video_client_failure_seconds >= WD_STREAM_VIDEO_CLIENT_FAILURE_SECONDS)
        {
            wd_stream_log_video_health_decision_locked(policy, stats, video_health, policy->video_client_failure_seconds, 0,
                                                       "fallback-tiles");
            wd_stream_policy_set_mode_locked(policy, WD_STREAM_MODE_TILE_RECOVERY, WD_VIDEO_RECOVERY_FAILURE,
                                             video_health == WD_CLIENT_VIDEO_HEALTH_HARD_FAILURE
                                                 ? "client video hard failure"
                                                 : "client video presentation pipeline stalled",
                                             0.0, 0.0, 0.0, true, true);
            policy->video_client_failure_seconds = 0;
            policy->video_client_failure_class   = WD_CLIENT_VIDEO_HEALTH_IDLE;
            return;
        }

        policy->multipacket_loss_cooldown_seconds = 0;
        policy->link_loss_seconds                 = 0;
        policy->link_good_seconds                 = 0;
        policy->client_render_pressure_seconds    = 0;
        return;
    }

    if (client_tile_repair || client_packet_loss)
    {
        policy->multipacket_loss_cooldown_seconds = WD_STREAM_MULTIPACKET_LOSS_COOLDOWN_SECONDS;
    }
    else if (policy->multipacket_loss_cooldown_seconds != 0)
    {
        policy->multipacket_loss_cooldown_seconds--;
    }

    /* Tile loss is a repair signal, not a congestion signal.  It temporarily
     * disables fragmented 128x64 tiles through multipacket_loss_cooldown, but
     * it must not shrink the byte budget or frame rate by itself.  Otherwise a
     * few stale/superseded repair requests can force the sender into many more
     * tiny tiles, which creates the downward spiral seen on small-MTU links. */
    if (client_render_pressure_warming && !send_pressure && !budget_frame_pressure)
    {
        /* Client render samples are quantized to the one-second feedback cadence.
         * A capped client can occasionally report one short sample below the
         * threshold because the sample window and local present interval are not
         * phase-aligned.  Hold the current FPS while this warms up instead of
         * ratcheting down or immediately counting it as a good second. */
        policy->frame_rate_good_seconds = 0;
    }
    else
    {
        const bool  stream_frame_pressure = send_pressure || budget_frame_pressure;
        const bool  tile_frame_pressure   = stream_frame_pressure;
        const char* pressure_reason       = NULL;
        if (!video_frame_mode && send_pressure)
        {
            pressure_reason = "UDP send pressure";
        }
        else if (!video_frame_mode && budget_frame_pressure)
        {
            pressure_reason = "tile budget pressure";
        }
        else if (client_render_pressure)
        {
            pressure_reason = "client render pressure";
        }

        wd_stream_policy_update_frame_rate_locked(policy, stats, tile_frame_pressure || client_render_pressure, tile_frame_pressure,
                                                  pressure_reason);
    }
    wd_stream_policy_update_tile_media_rate_locked(policy, stats, send_pressure);
}

uint32_t wd_stream_frame_service_interval_ms(struct wd_server* server) {
    if (!server)
    {
        return WD_SERVER_FRAME_SERVICE_MAX_INTERVAL_MS;
    }

    pthread_mutex_lock(&server->net.lock);
    const uint16_t output_refresh_hz = (uint16_t)((server->output_refresh_mhz + 500u) / 1000u);
    const uint16_t fps               = wd_stream_policy_capture_pacing_fps_locked(&server->net.stream_policy, output_refresh_hz);
    pthread_mutex_unlock(&server->net.lock);

    return wd_frame_service_interval_ms(fps, WD_SERVER_FRAME_SERVICE_MIN_INTERVAL_MS, WD_SERVER_FRAME_SERVICE_MAX_INTERVAL_MS);
}

bool wd_stream_policy_should_render_now(struct wd_server* server, uint64_t now_ns) {
    if (!server)
    {
        return false;
    }

    struct wd_net_state* net = &server->net;

    pthread_mutex_lock(&net->lock);

    bool                     client_connected = net->client_connected;
    struct wd_stream_policy* policy           = &net->stream_policy;

    if (!client_connected || net->config_update_pending)
    {
        pthread_mutex_unlock(&net->lock);
        return false;
    }

    if (!server->scene_dirty)
    {
        pthread_mutex_unlock(&net->lock);
        return false;
    }

    bool should = false;

    const uint16_t output_refresh_hz = (uint16_t)((server->output_refresh_mhz + 500u) / 1000u);
    uint16_t       fps               = wd_stream_policy_capture_pacing_fps_locked(policy, output_refresh_hz);
    const bool     interactive = net->input_since_last_fresh_tile && net->last_input_inject_ns > policy->frame_pacing.last_admitted_ns &&
                                 policy->stream_mode == WD_STREAM_MODE_TILES && !net->tcp_tile_backlog &&
                                 policy->fresh_tile_bucket.tokens >= (double)WD_NET_MTU_PROBE_PAYLOAD_HIGH;
    if (wd_frame_pacing_admit(&policy->frame_pacing, now_ns, fps, interactive))
    {
        should = true;
    }

    pthread_mutex_unlock(&net->lock);

    return should;
}

void wd_stream_invalidate_all_tiles_locked(struct wd_server* server) {
    if (!server)
    {
        return;
    }

    struct wd_net_state* net = &server->net;

    if (net->tiles)
    {
        for (uint16_t i = 0; i < server->total_tiles; ++i)
        {
            net->tiles[i].input_sequence = 0;
        }
    }

    /* Scene damage and framebuffer-shadow ownership belong exclusively to
     * the Wayland/compositor thread. Callers running on other threads request
     * a compositor-side refresh separately. */
}

bool wd_stream_init(struct wd_server* server) {
    server->net.tiles = calloc(server->total_tiles, sizeof(*server->net.tiles));
    if (!server->net.tiles)
    {
        return false;
    }

    server->damage_tiles = calloc(server->total_base_tiles, sizeof(*server->damage_tiles));
    if (!server->damage_tiles)
    {
        wd_stream_destroy(server);
        return false;
    }
    server->damage_all_tiles         = true;
    server->damage_tile_count        = 0;
    server->framebuffer_shadow_valid = false;

    if (!wd_stream_video_worker_init(server))
    {
        WD_LOG_ERROR("failed to create video encoder worker");
        wd_stream_destroy(server);
        return false;
    }
    if (!wd_stream_frame_worker_init(server))
    {
        WD_LOG_ERROR("failed to create stream frame worker");
        wd_stream_destroy(server);
        return false;
    }

    return true;
}

void wd_stream_destroy(struct wd_server* server) {
    if (!server)
    {
        return;
    }

    wd_stream_frame_worker_destroy(server);
    wd_stream_video_worker_destroy(server);
    wd_stream_encoder_pool_destroy(server);
    wd_stream_encode_workspace_destroy(server);

    if (!server->net.tiles)
    {
        return;
    }

    free(server->net.tiles);
    server->net.tiles = NULL;

    free(server->damage_tiles);
    server->damage_tiles      = NULL;
    server->damage_all_tiles  = false;
    server->damage_tile_count = 0;
}

static void wd_stream_free_tile_states(struct wd_tile_state* tiles, uint16_t total_tiles) {
    (void)total_tiles;
    free(tiles);
}

static void wd_stream_free_protocol_tile_state(struct wd_server* server, uint16_t tile_state_count) {
    if (!server)
    {
        return;
    }

    wd_stream_free_tile_states(server->net.tiles, tile_state_count);
    server->net.tiles = NULL;

    wd_dirty_region_scheduler_destroy(server->net.dirty_region_scheduler);
    server->net.dirty_region_scheduler = NULL;

    free(server->net.dirty_regions);
    server->net.dirty_regions = NULL;
    free(server->net.dirty_region_queued);
    server->net.dirty_region_queued = NULL;
    server->net.dirty_region_count  = 0;
    free(server->net.dirty_epochs);
    server->net.dirty_epochs = NULL;
    free(server->net.dirty_queue);
    server->net.dirty_queue = NULL;
    free(server->net.dirty_queued);
    server->net.dirty_queued = NULL;
    free(server->net.dirty_queue_enqueued_ns);
    server->net.dirty_queue_enqueued_ns = NULL;
    free(server->net.retransmit_queue);
    server->net.retransmit_queue = NULL;
    free(server->net.retransmit_queued);
    server->net.retransmit_queued = NULL;
    free(server->net.retransmit_queue_enqueued_ns);
    server->net.retransmit_queue_enqueued_ns = NULL;
    free(server->net.retransmit_requested_generation);
    server->net.retransmit_requested_generation = NULL;
    free(server->net.summary_dirty_tiles);
    server->net.summary_dirty_tiles = NULL;

    free(server->net.summary_dirty_queue);
    server->net.summary_dirty_queue = NULL;
    free(server->damage_tiles);
    server->damage_tiles      = NULL;
    server->damage_all_tiles  = false;
    server->damage_tile_count = 0;
}

bool wd_server_reconfigure_tile_size_locked(struct wd_server* server, uint16_t tile_width, uint16_t tile_height) {
    if (!server || tile_width == 0 || tile_height == 0)
    {
        return false;
    }

    if (tile_width == server->tile_width && tile_height == server->tile_height)
    {
        return true;
    }

    const uint16_t old_total_tiles = server->total_tiles;

    if (!wd_server_set_tile_size(server, tile_width, tile_height) ||
        !wd_server_set_geometry(server, server->display_width, server->display_height))
    {
        return false;
    }

    wd_stream_free_protocol_tile_state(server, old_total_tiles);

    server->net.dirty_regions                   = calloc(server->total_tiles, sizeof(*server->net.dirty_regions));
    server->net.dirty_region_queued             = calloc(server->total_tiles, sizeof(*server->net.dirty_region_queued));
    server->net.dirty_region_count              = 0;
    server->net.dirty_epochs                    = calloc(server->total_tiles, sizeof(*server->net.dirty_epochs));
    server->net.dirty_queue                     = calloc(server->total_tiles, sizeof(*server->net.dirty_queue));
    server->net.dirty_queued                    = calloc(server->total_tiles, sizeof(*server->net.dirty_queued));
    server->net.dirty_queue_enqueued_ns         = calloc(server->total_tiles, sizeof(*server->net.dirty_queue_enqueued_ns));
    server->net.retransmit_queue                = calloc(server->total_tiles, sizeof(*server->net.retransmit_queue));
    server->net.retransmit_queued               = calloc(server->total_tiles, sizeof(*server->net.retransmit_queued));
    server->net.retransmit_queue_enqueued_ns    = calloc(server->total_tiles, sizeof(*server->net.retransmit_queue_enqueued_ns));
    server->net.retransmit_requested_generation = calloc(server->total_tiles, sizeof(*server->net.retransmit_requested_generation));
    server->net.summary_dirty_tiles             = calloc(server->total_tiles, sizeof(*server->net.summary_dirty_tiles));
    server->net.summary_dirty_queue             = calloc(server->total_tiles, sizeof(*server->net.summary_dirty_queue));

    if (!server->net.dirty_regions || !server->net.dirty_region_queued || !server->net.dirty_epochs || !server->net.dirty_queue ||
        !server->net.dirty_queued || !server->net.dirty_queue_enqueued_ns || !server->net.retransmit_queue ||
        !server->net.retransmit_queued || !server->net.retransmit_queue_enqueued_ns || !server->net.retransmit_requested_generation ||
        !server->net.summary_dirty_tiles || !server->net.summary_dirty_queue)
    {
        wd_stream_free_protocol_tile_state(server, server->total_tiles);
        return false;
    }

    if (!wd_stream_init(server))
    {
        wd_stream_free_protocol_tile_state(server, server->total_tiles);
        return false;
    }

    server->net.config_epoch++;
    if (server->net.config_epoch == 0)
    {
        server->net.config_epoch = 1;
    }
    wd_stream_video_reset_locked(server, "tile geometry reconfigure", true, true);

    server->net.dirty_queue_read       = 0;
    server->net.dirty_queue_write      = 0;
    server->net.dirty_queue_count      = 0;
    server->net.retransmit_queue_count = 0;
    server->net.summary_dirty_count    = 0;
    server->last_summary_ns            = 0;
    server->last_delta_summary_ns      = 0;
    server->scene_dirty                = true;

    return true;
}

static void wd_note_udp_send_pressure_locked(struct wd_net_state* net, int send_errno) {
    if (!net)
    {
        return;
    }

    net->udp_send_pressure_drops++;
    net->stats.udp_send_pressure_drops++;

    uint64_t now = wd_now_ns();
    if (!wd_log_rate_limit_should_log(&net->udp_send_pressure_log_ns, now, WD_LOG_RATE_LIMIT_INTERVAL_NS))
    {
        return;
    }

    uint64_t drops               = net->udp_send_pressure_drops;
    net->udp_send_pressure_drops = 0;

    WD_LOG_DEBUG("dropped %llu UDP tile packets under send pressure: %s", (unsigned long long)drops, strerror(send_errno));
}

static void wd_stream_mark_summary_dirty_locked(struct wd_server* server, uint16_t tile_id) {
    if (!server || tile_id >= server->total_tiles)
    {
        return;
    }

    struct wd_net_state* net = &server->net;

    if (net->tile_transport == WD_TILE_TCP || !net->summary_dirty_tiles || !net->summary_dirty_queue)
    {
        return;
    }

    if (!net->summary_dirty_tiles[tile_id])
    {
        if (WD_UNLIKELY(net->summary_dirty_count >= server->total_tiles))
        {
            return;
        }

        net->summary_dirty_tiles[tile_id]                    = true;
        net->summary_dirty_queue[net->summary_dirty_count++] = tile_id;
    }
}

static uint32_t wd_stream_tile_wire_bytes_for_payload(uint32_t payload_size, uint16_t udp_payload_target, uint64_t input_sequence,
                                                      bool compressed_payload) {
    (void)compressed_payload;
    udp_payload_target = wd_tile_normalize_udp_payload_target(udp_payload_target, WD_UDP_PAYLOAD_TARGET, WD_UDP_TILE_PAYLOAD_MAX);
    return wd_tile_wire_bytes_for_payload(payload_size, udp_payload_target, WD_UDP_TILE_HEADER_MIN_SIZE,
                                          input_sequence ? WD_UDP_TILE_HEADER_MAX_SIZE : WD_UDP_TILE_HEADER_MIN_SIZE);
}

static void wd_stream_note_tile_choice_locked(struct wd_net_state* net, uint32_t compressed_size, uint32_t uncompressed_size,
                                              uint16_t udp_payload_target, uint64_t input_sequence, bool compressed_payload,
                                              uint16_t tile_width, uint16_t tile_height, uint16_t covered_base_tiles) {
    if (!net)
    {
        return;
    }

    uint32_t compressed_wire   = wd_stream_tile_wire_bytes_for_payload(compressed_size, udp_payload_target, input_sequence, true);
    uint32_t uncompressed_wire = wd_stream_tile_wire_bytes_for_payload(uncompressed_size, udp_payload_target, input_sequence, false);
    uint32_t chosen_wire       = compressed_payload ? compressed_wire : uncompressed_wire;
    uint32_t alternate_wire    = compressed_payload ? uncompressed_wire : compressed_wire;

    if (compressed_payload)
    {
        net->stats.tile_choice_compressed++;
    }
    else
    {
        net->stats.tile_choice_uncompressed++;
    }

    if (tile_width == WD_TILE_SIZE_LARGE_WIDTH && tile_height == WD_TILE_SIZE_LARGE_HEIGHT)
    {
        net->stats.tile_size_128x64_sent++;
    }
    else if (tile_width == WD_TILE_SIZE_MEDIUM_WIDTH && tile_height == WD_TILE_SIZE_MEDIUM_HEIGHT)
    {
        net->stats.tile_size_64x64_sent++;
    }
    else if (tile_width == WD_TILE_SIZE_SMALL_WIDTH && tile_height == WD_TILE_SIZE_SMALL_HEIGHT)
    {
        net->stats.tile_size_32x32_sent++;
    }
    else if (tile_width == WD_TILE_SIZE_BASE_WIDTH && tile_height == WD_TILE_SIZE_BASE_HEIGHT)
    {
        net->stats.tile_size_16x16_sent++;
    }

    net->stats.tile_choice_compressed_payload_sum += compressed_size;
    net->stats.tile_choice_uncompressed_payload_sum += uncompressed_size;
    net->stats.tile_choice_compressed_wire_sum += compressed_wire;
    net->stats.tile_choice_uncompressed_wire_sum += uncompressed_wire;
    net->stats.tile_choice_chosen_wire_sum += chosen_wire;
    net->stats.tile_choice_covered_base_tiles += covered_base_tiles;
    if (alternate_wire > chosen_wire)
    {
        net->stats.tile_choice_saved_wire_sum += alternate_wire - chosen_wire;
    }
}

enum wd_stream_bandwidth_class {
    WD_STREAM_BANDWIDTH_FRESH = 0,
    WD_STREAM_BANDWIDTH_REPAIR,
    WD_STREAM_BANDWIDTH_CONTROL,
};

static struct wd_bandwidth_bucket* wd_stream_bandwidth_bucket(struct wd_stream_policy*       policy,
                                                              enum wd_stream_bandwidth_class traffic_class) {
    if (!policy)
    {
        return NULL;
    }
    switch (traffic_class)
    {
    case WD_STREAM_BANDWIDTH_FRESH:
        return &policy->fresh_tile_bucket;
    case WD_STREAM_BANDWIDTH_REPAIR:
        return &policy->repair_bucket;
    case WD_STREAM_BANDWIDTH_CONTROL:
        return &policy->control_bucket;
    default:
        return NULL;
    }
}

static uint64_t wd_stream_bandwidth_rate(const struct wd_stream_policy* policy, enum wd_stream_bandwidth_class traffic_class) {
    if (!policy)
    {
        return 0;
    }
    switch (traffic_class)
    {
    case WD_STREAM_BANDWIDTH_FRESH:
        return policy->adaptive_tile_fresh_bytes_per_second;
    case WD_STREAM_BANDWIDTH_REPAIR:
        return policy->tile_repair_bytes_per_second;
    case WD_STREAM_BANDWIDTH_CONTROL:
        return policy->control_bytes_per_second;
    default:
        return 0;
    }
}

static uint64_t wd_stream_class_budget_locked(struct wd_stream_policy* policy, enum wd_stream_bandwidth_class traffic_class,
                                              enum wd_stream_bandwidth_class borrow_class, bool allow_borrow, uint64_t now_ns) {
    struct wd_bandwidth_bucket* bucket    = wd_stream_bandwidth_bucket(policy, traffic_class);
    const uint64_t              rate      = wd_stream_bandwidth_rate(policy, traffic_class);
    const uint64_t              available = wd_bandwidth_bucket_available(bucket, rate, wd_stream_byte_burst_cap_for_rate(rate), now_ns);
    if (!allow_borrow)
    {
        return available;
    }

    struct wd_bandwidth_bucket* borrow_bucket = wd_stream_bandwidth_bucket(policy, borrow_class);
    const uint64_t              borrow_rate   = wd_stream_bandwidth_rate(policy, borrow_class);
    const uint64_t              borrowed =
        wd_bandwidth_bucket_available(borrow_bucket, borrow_rate, wd_stream_byte_burst_cap_for_rate(borrow_rate), now_ns);
    return UINT64_MAX - available < borrowed ? UINT64_MAX : available + borrowed;
}

static void wd_stream_class_consume_locked(struct wd_stream_policy* policy, enum wd_stream_bandwidth_class traffic_class,
                                           enum wd_stream_bandwidth_class borrow_class, bool allow_borrow, uint64_t bytes) {
    struct wd_bandwidth_bucket* bucket   = wd_stream_bandwidth_bucket(policy, traffic_class);
    const uint64_t              consumed = wd_bandwidth_bucket_consume(bucket, bytes);
    if (allow_borrow && consumed < bytes)
    {
        (void)wd_bandwidth_bucket_consume(wd_stream_bandwidth_bucket(policy, borrow_class), bytes - consumed);
    }
}

static void wd_stream_class_refund_locked(struct wd_stream_policy* policy, enum wd_stream_bandwidth_class traffic_class, uint64_t bytes) {
    const uint64_t rate = wd_stream_bandwidth_rate(policy, traffic_class);
    wd_bandwidth_bucket_refund(wd_stream_bandwidth_bucket(policy, traffic_class), bytes, wd_stream_byte_burst_cap_for_rate(rate));
}

static uint64_t wd_stream_tile_byte_budget_locked(struct wd_net_state* net, bool repair) {
    if (!net)
    {
        return 0;
    }
    /* Budget checks within one send pass are interleaved with encoding and
     * packet submission. Sample the monotonic clock here so an outer loop cannot
     * reuse a timestamp older than a per-result check and reset the bucket. */
    const uint64_t now_ns       = wd_now_ns();
    const bool     allow_borrow = repair ? net->dirty_queue_count == 0 : net->retransmit_queue_count == 0;
    return wd_stream_class_budget_locked(&net->stream_policy, repair ? WD_STREAM_BANDWIDTH_REPAIR : WD_STREAM_BANDWIDTH_FRESH,
                                         repair ? WD_STREAM_BANDWIDTH_FRESH : WD_STREAM_BANDWIDTH_REPAIR, allow_borrow, now_ns);
}

static void wd_stream_consume_tile_bytes_locked(struct wd_net_state* net, bool repair, uint64_t bytes) {
    if (!net || bytes == 0)
    {
        return;
    }
    const bool allow_borrow = repair ? net->dirty_queue_count == 0 : net->retransmit_queue_count == 0;
    wd_stream_class_consume_locked(&net->stream_policy, repair ? WD_STREAM_BANDWIDTH_REPAIR : WD_STREAM_BANDWIDTH_FRESH,
                                   repair ? WD_STREAM_BANDWIDTH_FRESH : WD_STREAM_BANDWIDTH_REPAIR, allow_borrow, bytes);
}

bool wd_stream_try_consume_tcp_control_budget_locked(struct wd_net_state* net, uint32_t bytes, uint64_t now_ns) {
    if (!net || bytes == 0)
    {
        return true;
    }

    uint64_t budget =
        wd_stream_class_budget_locked(&net->stream_policy, WD_STREAM_BANDWIDTH_CONTROL, WD_STREAM_BANDWIDTH_CONTROL, false, now_ns);
    if (budget < (uint64_t)bytes)
    {
        net->stats.tcp_budget_blocked++;
        return false;
    }

    wd_stream_class_consume_locked(&net->stream_policy, WD_STREAM_BANDWIDTH_CONTROL, WD_STREAM_BANDWIDTH_CONTROL, false, bytes);
    net->stats.tcp_control_bytes_sent += bytes;
    return true;
}

void wd_stream_account_tcp_control_bytes_locked(struct wd_net_state* net, uint32_t bytes) {
    if (!net || bytes == 0)
    {
        return;
    }

    wd_stream_class_consume_locked(&net->stream_policy, WD_STREAM_BANDWIDTH_CONTROL, WD_STREAM_BANDWIDTH_CONTROL, false, bytes);
    net->stats.tcp_control_bytes_sent += bytes;
}

static void wd_stream_refund_tcp_control_budget_locked(struct wd_net_state* net, uint64_t bytes) {
    if (!net || bytes == 0)
    {
        return;
    }

    wd_stream_class_refund_locked(&net->stream_policy, WD_STREAM_BANDWIDTH_CONTROL, bytes);
    net->stats.tcp_control_bytes_refunded += bytes;
}

static void wd_stream_init_send_result(struct wd_udp_tile_send_result* result) {
    if (!result)
    {
        return;
    }

    memset(result, 0, sizeof(*result));
}

struct wd_udp_tile_delivery {
    struct wd_server*               server;
    struct wd_tile_delivery_status  status;
    struct wd_stream_epoch_identity epoch;
    uint64_t                        generation;
    uint64_t                        input_sequence;
    uint64_t                        input_inject_ns;
    struct wd_buffer*               encoded_payload;
    uint16_t                        covered_base_ids[WD_WIRE_TILE_MAX_BASE_TILES];
    uint16_t                        covered_base_count;
};

static void wd_stream_finish_udp_tile_delivery(struct wd_udp_tile_delivery* delivery, bool failed) {
    if (!delivery)
    {
        return;
    }
    if (delivery->server)
    {
        struct wd_server*                     server  = delivery->server;
        struct wd_net_state*                  net     = &server->net;
        const struct wd_stream_epoch_identity current = {
            .connection_epoch       = net->connection_epoch,
            .config_epoch           = net->config_epoch,
            .content_epoch          = net->content_epoch,
            .framebuffer_generation = server->framebuffer_generation,
        };
        if (WD_LIKELY(wd_stream_epoch_identity_equal(&delivery->epoch, &current)))
        {
            if (delivery->input_sequence != 0)
            {
                wd_stream_note_input_delivery_locked(net, delivery->input_sequence, delivery->input_inject_ns, wd_now_ns(), !failed);
            }
            if (WD_UNLIKELY(failed))
            {
                for (uint16_t i = 0; i < delivery->covered_base_count; ++i)
                {
                    const uint16_t tile_id = delivery->covered_base_ids[i];
                    if (tile_id < server->total_tiles && net->tiles && net->tiles[tile_id].generation <= delivery->generation)
                    {
                        wd_detect_one_dirty_tile_into_queue_locked(server, tile_id, wd_now_ns(), true);
                    }
                }
            }
        }
    }
    wd_buffer_release(delivery->encoded_payload);
    delivery->encoded_payload = NULL;
    free(delivery);
}

static void wd_stream_udp_tile_packet_completion(void* user_data, bool success) {
    struct wd_udp_tile_delivery* delivery = user_data;
    bool                         failed   = false;
    if (delivery && wd_tile_delivery_status_complete(&delivery->status, success, &failed))
    {
        wd_stream_finish_udp_tile_delivery(delivery, failed);
    }
}

static void wd_stream_seal_udp_tile_delivery(struct wd_udp_tile_delivery* delivery, bool failed) {
    if (!delivery)
    {
        return;
    }
    delivery->status.failed = delivery->status.failed || failed;
    bool final_failed       = false;
    if (wd_tile_delivery_status_seal(&delivery->status, &final_failed))
    {
        wd_stream_finish_udp_tile_delivery(delivery, final_failed);
    }
}

#if WD_SECURITY_BACKEND_BUILT
struct wd_secure_tile_fill {
    struct wd_net_state*                     net;
    const struct wd_udp_tile_packet_decoded* header;
    const struct wd_security_tile*           tile;
    struct wd_buffer*                        encoded_payload;
    uint32_t*                                packet_size;
};

static enum wd_async_udp_send_status wd_stream_fill_secure_tile(void* context, uint8_t* output, size_t capacity, size_t* bytes) {
    struct wd_secure_tile_fill* fill = context;
    struct wd_net_state*        net  = fill->net;
    const int rc = wd_security_tile_seal(net->secure_main_path, fill->tile, fill->encoded_payload, 0, fill->header->tile_payload_size,
                                         fill->header->tile_pkt_id, output, capacity, bytes, wd_now_ns() / WD_NSEC_PER_MSEC);
    if (!rc)
    {
        *fill->packet_size = (uint32_t)*bytes;
        return WD_ASYNC_UDP_SEND_QUEUED;
    }
    if (rc == -EAGAIN)
    {
        (void)wd_eventfd_signal(net->secure_wake_fd);
        return WD_ASYNC_UDP_SEND_SATURATED;
    }
    if (rc == -ETIMEDOUT || rc == -EKEYEXPIRED)
    {
        net->secure_transport_failed = true;
        (void)wd_eventfd_signal(net->secure_wake_fd);
    }
    return WD_ASYNC_UDP_SEND_FAILED;
}

static enum wd_async_udp_send_status wd_stream_send_secure_tile_locked(struct wd_net_state*                     net,
                                                                       const struct wd_udp_tile_packet_decoded* header,
                                                                       struct wd_udp_tile_delivery* delivery, uint32_t* packet_size) {
    if (!net->secure_main_path || !net->secure_control || net->config_update_pending)
        return WD_ASYNC_UDP_SEND_SATURATED;
    const struct wd_security_tile tile = {
        .content_epoch  = header->content_epoch,
        .generation     = header->tile_generation,
        .input_sequence = header->input_sequence,
        .tile_id        = header->tile_id,
        .tile_size      = header->tile_size,
        .compressed     = (header->flags & WD_UDP_TILE_FLAG_COMPRESSED) != 0,
    };
    int rc = wd_security_control_advance_tile_content(net->secure_control, tile.content_epoch);
    if (rc)
    {
        net->secure_transport_failed = true;
        (void)wd_eventfd_signal(net->secure_wake_fd);
        return WD_ASYNC_UDP_SEND_FAILED;
    }
    const uint32_t             capacity = *packet_size + WD_SECURITY_UDP_OVERHEAD_BYTES;
    struct wd_secure_tile_fill fill     = {net, header, &tile, delivery->encoded_payload, packet_size};
    return wd_async_udp_send_packet_generated(net->udp_tx, net->udp_fd, &net->client_udp_addr, capacity, wd_stream_fill_secure_tile, &fill,
                                              wd_stream_udp_tile_packet_completion, delivery);
}
#endif

static bool wd_stream_send_tile_payload_sized_locked(struct wd_server* server, uint16_t tile_id, uint16_t tile_width, uint16_t tile_height,
                                                     uint64_t generation, uint64_t input_sequence, uint64_t input_inject_ns,
                                                     struct wd_buffer** tile_payload_io, uint32_t tile_payload_size,
                                                     bool compressed_payload, struct wd_udp_tile_send_result* result) {
    struct wd_net_state* net          = &server->net;
    struct wd_buffer*    tile_owner   = tile_payload_io ? *tile_payload_io : NULL;
    const uint8_t*       tile_payload = tile_owner ? wd_buffer_const_data(tile_owner) : NULL;

    wd_stream_init_send_result(result);

    const uint16_t packet_tiles_x     = wd_tiles_for_width_with_tile(server->display_width, tile_width);
    const uint16_t packet_tiles_y     = wd_tiles_for_height_with_tile(server->display_height, tile_height);
    const uint32_t packet_total_tiles = (uint32_t)packet_tiles_x * (uint32_t)packet_tiles_y;
    if (WD_UNLIKELY(tile_width == 0 || tile_height == 0 || packet_tiles_x == 0 || packet_tiles_y == 0 || tile_id >= packet_total_tiles ||
                    packet_total_tiles > UINT16_MAX))
    {
        return false;
    }

    if (WD_UNLIKELY(!net->client_connected || tile_payload_size == 0 || !tile_payload))
    {
        return true;
    }
    if (WD_UNLIKELY(wd_buffer_size(tile_owner) < tile_payload_size))
    {
        return false;
    }

    struct wd_udp_tile_delivery* delivery = calloc(1, sizeof(*delivery));
    if (WD_UNLIKELY(!delivery))
    {
        return false;
    }
    delivery->server                       = server;
    delivery->epoch.connection_epoch       = net->connection_epoch;
    delivery->epoch.config_epoch           = net->config_epoch;
    delivery->epoch.content_epoch          = net->content_epoch;
    delivery->epoch.framebuffer_generation = server->framebuffer_generation;
    delivery->generation                   = generation;
    if (!wd_stream_collect_wire_tile_base_ids(server, tile_id, tile_width, tile_height, delivery->covered_base_ids,
                                              &delivery->covered_base_count,
                                              (uint16_t)(sizeof(delivery->covered_base_ids) / sizeof(delivery->covered_base_ids[0]))))
    {
        free(delivery);
        return false;
    }
    delivery->encoded_payload = tile_owner;
    if (tile_payload_io)
    {
        *tile_payload_io = NULL;
    }

    const uint16_t udp_payload_target =
        wd_tile_normalize_udp_payload_target(net->udp_payload_target, WD_UDP_PAYLOAD_TARGET, WD_UDP_TILE_PAYLOAD_MAX);
    const uint16_t packet_count = wd_tile_packet_count_for_payload(tile_payload_size, udp_payload_target);
    if (WD_UNLIKELY(packet_count == 0 || packet_count > UINT8_MAX || tile_payload_size > UINT16_MAX))
    {
        if (delivery)
        {
            wd_stream_finish_udp_tile_delivery(delivery, true);
        }
        return false;
    }
    if (delivery && input_sequence != 0)
    {
        delivery->input_sequence                 = input_sequence;
        delivery->input_inject_ns                = input_inject_ns;
        net->input_correlation_inflight_sequence = input_sequence;
        if (WD_UNLIKELY(server->performance_trace))
        {
            wd_log_status("perf-tile-input: sequence=%llu injected_ns=%llu enqueue_ns=%llu",
                          (unsigned long long)input_sequence, (unsigned long long)input_inject_ns, (unsigned long long)wd_now_ns());
        }
    }
    const uint64_t udp_send_start_ns  = wd_now_ns();
    uint16_t       packets_sent       = 0;
    bool           fatal_send_failure = false;

    for (uint16_t packet_id = 0; packet_id < packet_count; ++packet_id)
    {
        uint32_t offset = (uint32_t)packet_id * udp_payload_target;

        uint16_t payload_size =
            (uint16_t)(((tile_payload_size - offset) > udp_payload_target) ? udp_payload_target : (tile_payload_size - offset));

        uint8_t header_buf[WD_UDP_TILE_HEADER_MAX_SIZE];
        memset(header_buf, 0, sizeof(header_buf));

        uint8_t tile_size = 0;
        if (WD_UNLIKELY(!wd_tile_size_code_for_dimensions(tile_width, tile_height, &tile_size)))
        {
            WD_LOG_ERROR("refusing to send unsupported tile geometry %ux%u", tile_width, tile_height);
            fatal_send_failure = true;
            break;
        }

        struct wd_udp_tile_packet_decoded header;
        memset(&header, 0, sizeof(header));
        header.session_id       = net->session_id;
        header.connection_token = net->connection_token;
        header.content_epoch    = net->content_epoch;
        header.flags            = compressed_payload ? WD_UDP_TILE_FLAG_COMPRESSED : 0;
        if (packet_id == 0 && input_sequence != 0)
        {
            header.flags |= WD_UDP_TILE_FLAG_INPUT_SEQUENCE;
            header.input_sequence = input_sequence;
        }
        header.tile_size         = tile_size;
        header.tile_pkt_id       = (uint8_t)packet_id;
        header.tile_id           = tile_id;
        header.tile_pkt_count    = (uint8_t)packet_count;
        header.payload_size      = payload_size;
        header.tile_payload_size = (uint16_t)tile_payload_size;
        header.tile_generation   = generation;
        header.header_size       = wd_udp_tile_header_size_for_flags(header.flags);
        if (WD_UNLIKELY(!wd_udp_tile_packet_encode_header(header_buf, sizeof(header_buf), &header)))
        {
            fatal_send_failure = true;
            break;
        }
        const uint16_t header_size = header.header_size;

        uint32_t packet_wire_size = (uint32_t)header_size + (uint32_t)payload_size;
        if (delivery)
        {
            wd_tile_delivery_status_add(&delivery->status);
        }
        enum wd_async_udp_send_status async_status;
        if (net->tile_transport == WD_TILE_TCP)
        {
            // Leave queue space for control traffic. Only complete tiles go
            // on TCP. Saturation uses the normal dirty-tile retry path.
            const uint64_t limit = wd_tcp_tile_queue_limit(net->stream_policy.recent_link_bytes_per_second);
            packet_wire_size += WD_TCP_HEADER_WIRE_SIZE;
            int pressure_fd = net->tcp_fd;
#if WD_SECURITY_BACKEND_BUILT
            // The protected sender uses a generation handle for writes. Sample
            // its live socket under the same lock without retaining the fd.
            if (net->security)
                pressure_fd = wd_security_control_fd(net->secure_control);
#endif
            wd_linux_tcp_sample(&net->tcp_pressure, pressure_fd, limit, udp_send_start_ns);
            if (WD_UNLIKELY(packet_count != 1 || !net->control_tx))
                async_status = WD_ASYNC_UDP_SEND_FAILED;
            else if (net->config_update_pending || wd_linux_tcp_full(wd_async_tcp_sender_pending_bytes(net->control_tx),
                                                                     net->tcp_pressure.unsent, packet_wire_size, limit))
            {
                if (!net->config_update_pending)
                    net->tcp_tile_backlog = true;
                async_status = WD_ASYNC_UDP_SEND_SATURATED;
            }
            else
                async_status = wd_async_tcp_send_owned_message_ex(net->control_tx, net->tcp_fd, WD_MSG_TCP_TILE,
                    header_buf, header_size, delivery->encoded_payload, offset, payload_size,
                    wd_stream_udp_tile_packet_completion, delivery) ? WD_ASYNC_UDP_SEND_QUEUED : WD_ASYNC_UDP_SEND_FAILED;
        }
        else
#if WD_SECURITY_BACKEND_BUILT
        if (net->security)
            async_status = wd_stream_send_secure_tile_locked(net, &header, delivery, &packet_wire_size);
        else
#endif
            async_status = wd_async_udp_send_packet_owned(net->udp_tx, net->udp_fd, &net->client_udp_addr, header_buf, header_size,
                                                          delivery->encoded_payload, offset, payload_size,
                                                          wd_stream_udp_tile_packet_completion, delivery);
        const bool async_queued = async_status == WD_ASYNC_UDP_SEND_QUEUED;
        if (WD_UNLIKELY(!async_queued && delivery))
        {
            bool ignored_failed = false;
            (void)wd_tile_delivery_status_complete(&delivery->status, async_status == WD_ASYNC_UDP_SEND_FAILED, &ignored_failed);
        }
        if (async_status == WD_ASYNC_UDP_SEND_SATURATED)
        {
            /* Never bypass an older asynchronous backlog with a synchronous
             * send. Treat saturation as congestion and retry the whole tile
             * from the normal dirty queue after completions make progress. */
            wd_note_udp_send_pressure_locked(net, EAGAIN);
            if (result)
            {
                result->send_blocked = true;
            }
            break;
        }
        if (WD_UNLIKELY(!async_queued))
        {
            net->stats.udp_async_send_failed++;
            fatal_send_failure = true;
            break;
        }

        packets_sent++;
        if (result)
        {
            result->any_packet_sent = true;
            result->packets_sent    = packets_sent;
            result->bytes_sent += packet_wire_size;
        }

        net->stats.udp_packets_sent++;
        net->stats.udp_bytes_sent += (uint64_t)packet_wire_size;
    }

    const bool delivery_incomplete = fatal_send_failure || packets_sent != packet_count;
    wd_stream_seal_udp_tile_delivery(delivery, delivery_incomplete);
    if (WD_UNLIKELY(fatal_send_failure))
    {
        net->stats.udp_send_ns += wd_now_ns() - udp_send_start_ns;
        return false;
    }

    if (result)
    {
        result->all_packets_sent = packets_sent == packet_count;
        if (result->any_packet_sent && !result->all_packets_sent)
        {
            net->stats.partial_tile_sends++;
            net->stats.partial_tile_packets_sent += result->packets_sent;
        }
    }

    if (WD_LIKELY(!result || result->all_packets_sent))
    {
        net->stats.udp_tiles_sent++;
        if (compressed_payload)
        {
            net->stats.udp_compressed_tiles_sent++;
            net->stats.udp_compressed_tile_bytes_sent += tile_payload_size;
        }
        else
        {
            net->stats.udp_uncompressed_tiles_sent++;
            net->stats.udp_uncompressed_tile_bytes_sent += tile_payload_size;
        }
        if (tile_width == server->tile_width && tile_height == server->tile_height)
        {
            wd_stream_mark_summary_dirty_locked(server, tile_id);
        }
    }

    net->stats.udp_send_ns += wd_now_ns() - udp_send_start_ns;
    return true;
}

static void wd_dirty_queue_note_cleared_locked(struct wd_net_state* net, uint16_t tile_id, uint16_t total_tiles) {
    if (!net || !net->dirty_queued || tile_id >= total_tiles || !net->dirty_queued[tile_id])
    {
        return;
    }

    net->dirty_queued[tile_id] = false;
    if (net->dirty_queue_count > 0)
    {
        net->dirty_queue_count--;
    }
    if (net->dirty_queue_enqueued_ns)
    {
        net->dirty_queue_enqueued_ns[tile_id] = 0;
    }
}

static void wd_stream_note_queue_age_locked(uint64_t enqueued_ns, uint64_t* samples, uint64_t* sum_ns) {
    if (!enqueued_ns || !samples || !sum_ns)
    {
        return;
    }

    uint64_t now = wd_now_ns();
    if (now < enqueued_ns)
    {
        return;
    }

    (*samples)++;
    *sum_ns += now - enqueued_ns;
}

static bool wd_dirty_queue_push_locked(struct wd_net_state* net, uint16_t tile_id, uint16_t total_tiles, uint64_t now) {
    if (WD_UNLIKELY(!net || tile_id >= total_tiles || !net->dirty_queued))
    {
        return false;
    }

    if (net->dirty_queued[tile_id])
    {
        return true;
    }

    if (WD_UNLIKELY(net->dirty_queue_count >= total_tiles))
    {
        return false;
    }

    /* Fresh content supersedes any queued repair for the same base tile. */
    if (WD_UNLIKELY(net->retransmit_queued && net->retransmit_queued[tile_id]))
    {
        net->retransmit_queued[tile_id] = false;
        if (net->retransmit_queue_enqueued_ns)
        {
            net->retransmit_queue_enqueued_ns[tile_id] = 0;
        }
        if (net->retransmit_requested_generation)
        {
            net->retransmit_requested_generation[tile_id] = 0;
        }
        net->stats.retx_tiles_superseded_by_fresh++;
    }

    net->dirty_queued[tile_id] = true;
    net->dirty_queue_count++;
    if (net->dirty_queue_enqueued_ns)
    {
        net->dirty_queue_enqueued_ns[tile_id] = now;
    }

    return true;
}

bool wd_stream_queue_retransmit_tile_locked(struct wd_server* server, uint16_t tile_id, uint64_t requested_generation) {
    if (!server || tile_id >= server->total_tiles)
    {
        return false;
    }

    struct wd_net_state* net = &server->net;

    if (wd_stream_mode_video_owns_display(net->stream_policy.stream_mode))
    {
        net->stats.retx_req_ignored_live++;
        return false;
    }

    if (!net->retransmit_queue || !net->retransmit_queued)
    {
        return false;
    }

    if (net->dirty_queued && net->dirty_queued[tile_id])
    {
        net->stats.retx_tiles_superseded_by_fresh++;
        return false;
    }

    if (net->retransmit_queued[tile_id])
    {
        if (net->retransmit_requested_generation && net->retransmit_requested_generation[tile_id] < requested_generation)
        {
            net->retransmit_requested_generation[tile_id] = requested_generation;
        }
        return false;
    }

    if (net->retransmit_queue_count >= server->total_tiles)
    {
        return false;
    }

    net->retransmit_queue[net->retransmit_queue_count++] = tile_id;
    net->retransmit_queued[tile_id]                      = true;
    if (net->retransmit_requested_generation)
    {
        net->retransmit_requested_generation[tile_id] = requested_generation;
    }
    if (net->retransmit_queue_enqueued_ns)
    {
        net->retransmit_queue_enqueued_ns[tile_id] = wd_now_ns();
    }
    return true;
}

/* Consume the compositor-owned damage snapshot without touching the live
 * damage accumulator. The compositor may record the next frame while this
 * worker processes the previous one. */
static uint16_t wd_stream_take_video_damage_sample_locked(const struct wd_server* server, const struct wd_stream_damage_view* damage) {
    if (!server || !damage)
    {
        return 0;
    }

    if (damage->all_tiles || !damage->tiles)
    {
        return server->total_tiles;
    }
    if (damage->dirty_tile_count == 0 || damage->tile_count == 0)
    {
        return 0;
    }

    uint64_t       seen[(UINT16_MAX + 1u + 63u) / 64u] = {0};
    uint16_t       dirty_tiles                         = 0;
    const uint32_t limit = damage->tile_count < server->total_base_tiles ? damage->tile_count : server->total_base_tiles;
    for (uint32_t base_tile_id = 0; base_tile_id < limit; ++base_tile_id)
    {
        if (!damage->tiles[base_tile_id])
        {
            continue;
        }
        uint16_t protocol_tile_id = 0;
        if (!wd_stream_protocol_tile_for_base_tile(server, base_tile_id, &protocol_tile_id))
        {
            continue;
        }
        const uint32_t word = protocol_tile_id >> 6u;
        const uint64_t mask = 1ull << (protocol_tile_id & 63u);
        if ((seen[word] & mask) == 0)
        {
            seen[word] |= mask;
            dirty_tiles++;
        }
    }
    return dirty_tiles;
}

static bool wd_stream_has_queued_tile_work_locked(const struct wd_server* server) {
    if (!server)
    {
        return false;
    }

    const struct wd_net_state* net = &server->net;
    return net->dirty_queue_count != 0 || net->dirty_region_count != 0 || net->retransmit_queue_count != 0 || net->summary_dirty_count != 0;
}

static bool wd_stream_has_queued_framebuffer_work_locked(const struct wd_server* server) {
    if (!server)
    {
        return false;
    }

    const struct wd_net_state* net = &server->net;
    return net->dirty_queue_count != 0 || net->dirty_region_count != 0 || net->retransmit_queue_count != 0;
}

static void wd_stream_collapse_tile_queues_for_video_locked(struct wd_server* server) {
    if (!server)
    {
        return;
    }

    struct wd_net_state* net = &server->net;
    if (net->dirty_queued)
    {
        memset(net->dirty_queued, 0, (size_t)server->total_tiles * sizeof(*net->dirty_queued));
    }
    if (net->dirty_queue_enqueued_ns)
    {
        memset(net->dirty_queue_enqueued_ns, 0, (size_t)server->total_tiles * sizeof(*net->dirty_queue_enqueued_ns));
    }
    if (net->dirty_region_queued)
    {
        memset(net->dirty_region_queued, 0, (size_t)server->total_tiles * sizeof(*net->dirty_region_queued));
    }
    net->dirty_queue_read  = 0;
    net->dirty_queue_write = 0;
    net->dirty_queue_count = 0;
    wd_dirty_region_scheduler_reset(net->dirty_region_scheduler);
    net->dirty_region_count = 0;

    if (net->retransmit_queued)
    {
        memset(net->retransmit_queued, 0, (size_t)server->total_tiles * sizeof(*net->retransmit_queued));
    }
    if (net->retransmit_requested_generation)
    {
        memset(net->retransmit_requested_generation, 0, (size_t)server->total_tiles * sizeof(*net->retransmit_requested_generation));
    }
    if (net->retransmit_queue_enqueued_ns)
    {
        memset(net->retransmit_queue_enqueued_ns, 0, (size_t)server->total_tiles * sizeof(*net->retransmit_queue_enqueued_ns));
    }
    net->retransmit_queue_count = 0;

    if (net->summary_dirty_tiles)
    {
        memset(net->summary_dirty_tiles, 0, (size_t)server->total_tiles * sizeof(*net->summary_dirty_tiles));
    }
    net->summary_dirty_count = 0;
}

static void wd_stream_mark_dirty_top_region_locked(struct wd_server* server, uint16_t base_tile_id);
static void wd_stream_maybe_clear_dirty_top_region_for_base_locked(struct wd_server* server, uint16_t base_tile_id);

static void wd_detect_one_dirty_tile_into_queue_locked(struct wd_server* server, uint16_t tile_id, uint64_t now, bool mark_region) {
    if (!server || tile_id >= server->total_tiles)
    {
        return;
    }

    struct wd_net_state* net = &server->net;
    if (net->dirty_epochs)
    {
        net->dirty_epochs[tile_id]++;
        if (WD_UNLIKELY(net->dirty_epochs[tile_id] == 0))
        {
            net->dirty_epochs[tile_id] = 1;
        }
    }
    if (wd_dirty_queue_push_locked(net, tile_id, server->total_tiles, now) && mark_region)
    {
        wd_stream_mark_dirty_top_region_locked(server, tile_id);
    }
}

static bool wd_framebuffer_tile_changed(struct wd_server* server, uint16_t tile_id, bool force_changed, bool rotated) {
    if (WD_UNLIKELY(!server || !server->frames.live.pixels || !server->frames.shadow.pixels || tile_id >= server->total_base_tiles ||
                    server->base_tiles_x == 0))
    {
        return true;
    }

    const uint32_t tile_x = (uint32_t)(tile_id % server->base_tiles_x) * server->base_tile_width;
    const uint32_t tile_y = (uint32_t)(tile_id / server->base_tiles_x) * server->base_tile_height;
    if (WD_UNLIKELY(tile_x >= server->display_width || tile_y >= server->display_height))
    {
        return false;
    }

    uint32_t width  = server->base_tile_width;
    uint32_t height = server->base_tile_height;
    if (WD_UNLIKELY(tile_x + width > server->display_width))
    {
        width = server->display_width - tile_x;
    }
    if (WD_UNLIKELY(tile_y + height > server->display_height))
    {
        height = server->display_height - tile_y;
    }

    bool changed = force_changed;
    if (!changed)
    {
        for (uint32_t row = 0; row < height; ++row)
        {
            const uint32_t* current = server->frames.live.pixels + (size_t)(tile_y + row) * server->display_width + tile_x;
            const uint32_t* shadow  = server->frames.shadow.pixels + (size_t)(tile_y + row) * server->display_width + tile_x;
            if (wd_tile_xrgb_row_changed(current, shadow, width))
            {
                changed = true;
                break;
            }
        }
    }

    if (changed && !rotated)
    {
        for (uint32_t row = 0; row < height; ++row)
        {
            const uint32_t* current = server->frames.live.pixels + (size_t)(tile_y + row) * server->display_width + tile_x;
            uint32_t*       shadow  = server->frames.shadow.pixels + (size_t)(tile_y + row) * server->display_width + tile_x;
            memcpy(shadow, current, (size_t)width * sizeof(*current));
        }
    }

    return changed;
}

static bool wd_stream_protocol_tile_for_base_tile(const struct wd_server* server, uint32_t base_tile_id, uint16_t* out_tile_id) {
    if (!server || !out_tile_id || base_tile_id >= server->total_base_tiles || server->base_tiles_x == 0)
    {
        return false;
    }

    const uint32_t x = wd_tile_start_x_for_tile((uint16_t)base_tile_id, server->base_tiles_x, server->base_tile_width);
    const uint32_t y = wd_tile_start_y_for_tile((uint16_t)base_tile_id, server->base_tiles_x, server->base_tile_height);
    return wd_tile_id_for_pixel(x, y, server->tiles_x, server->total_tiles, server->tile_width, server->tile_height, out_tile_id);
}

bool wd_stream_frame_force_full_refresh(struct wd_server* server) {
    if (!server)
    {
        return false;
    }

    pthread_mutex_lock(&server->net.lock);
    const bool force =
        server->net.stream_policy.tile_refresh_pending ||
        (server->net.stream_policy.stream_mode == WD_STREAM_MODE_TILE_RECOVERY && !server->net.stream_policy.tile_recovery_refresh_started);
    pthread_mutex_unlock(&server->net.lock);
    return force;
}

bool wd_stream_analyze_frame(struct wd_server* server, const struct wd_stream_damage_view* damage, bool force_full_refresh,
                             bool cpu_framebuffer_refreshed, bool rotated, bool* changed_tiles, uint32_t changed_capacity,
                             struct wd_stream_frame_analysis* analysis) {
    if (!server || !changed_tiles || !analysis || changed_capacity < server->total_base_tiles)
    {
        return false;
    }

    memset(analysis, 0, sizeof(*analysis));
    /* This framebuffer shadow is only useful for tile ownership. During
     * video-active/recovering the controller samples compositor damage
     * metadata instead. Do not compare/copy tiles that will be discarded.
     * Leave changed_tiles NULL: a concurrent mode handoff must request an
     * actual compositor-owned full refresh, never accept an empty analysis. */
    pthread_mutex_lock(&server->net.lock);
    const bool video_owns_display    = wd_stream_mode_video_owns_display(server->net.stream_policy.stream_mode);
    const bool tile_refresh_pending  = server->net.stream_policy.tile_refresh_pending;
    const bool config_update_pending = server->net.config_update_pending;
    const bool skip_shadow = wd_video_shadow_skip_diff(video_owns_display, force_full_refresh, tile_refresh_pending, config_update_pending);
    const bool cpu_capture_required = wd_video_shadow_cpu_capture_required(video_owns_display, force_full_refresh, tile_refresh_pending,
                                                                           config_update_pending, cpu_framebuffer_refreshed);
    pthread_mutex_unlock(&server->net.lock);
    if (skip_shadow)
    {
        server->framebuffer_shadow_valid = false;
        return true;
    }

    /* DRM-PRIME video capture can intentionally skip CPU readback. If video
     * ownership changes while that GPU-only item is waiting in the worker
     * mailbox, it cannot become the authoritative tile-recovery snapshot. */
    if (cpu_capture_required)
    {
        wd_server_request_full_refresh(server);
        return false;
    }

    memset(changed_tiles, 0, (size_t)server->total_base_tiles * sizeof(*changed_tiles));
    const uint64_t diff_start_ns       = wd_now_ns();
    const bool     shadow_valid        = server->framebuffer_shadow_valid && !force_full_refresh;
    const bool     full_candidate_pass = !shadow_valid || !damage || damage->all_tiles || !damage->tiles;
    const uint32_t damage_domain       = full_candidate_pass || !damage ? server->total_base_tiles : damage->tile_count;
    const uint32_t limit               = damage_domain < server->total_base_tiles ? damage_domain : server->total_base_tiles;

    for (uint32_t base_tile_id = 0; base_tile_id < limit; ++base_tile_id)
    {
        if (!full_candidate_pass && !damage->tiles[base_tile_id])
        {
            continue;
        }

        analysis->candidate_count++;
        if (wd_framebuffer_tile_changed(server, (uint16_t)base_tile_id, !shadow_valid, rotated))
        {
            analysis->changed_base_tile_count++;
            uint16_t protocol_tile_id = 0;
            if (WD_UNLIKELY(!wd_stream_protocol_tile_for_base_tile(server, base_tile_id, &protocol_tile_id)))
            {
                return false;
            }
            if (!changed_tiles[protocol_tile_id])
            {
                changed_tiles[protocol_tile_id] = true;
                analysis->changed_tile_count++;
            }
        }
        else
        {
            analysis->unchanged_count++;
        }
    }

    if (server->frames.shadow.pixels)
    {
        server->framebuffer_shadow_valid = true;
    }
    analysis->changed_tiles = changed_tiles;
    analysis->full_refresh  = !shadow_valid;
    analysis->diff_ns       = wd_now_ns() - diff_start_ns;
    return true;
}

static uint16_t wd_stream_apply_frame_analysis_locked(struct wd_server* server, const struct wd_stream_frame_analysis* analysis) {
    if (!server || !analysis || !analysis->changed_tiles)
    {
        return 0;
    }

    struct wd_net_state* net = &server->net;
    net->stats.framebuffer_diff_candidates += analysis->candidate_count;
    net->stats.framebuffer_diff_changed += analysis->changed_base_tile_count;
    net->stats.framebuffer_diff_unchanged += analysis->unchanged_count;
    net->stats.framebuffer_diff_ns += analysis->diff_ns;
    if (analysis->full_refresh)
    {
        net->stats.framebuffer_diff_full_refreshes++;
    }

    // One admission time per damage snapshot. For an entirely changed
    // aligned grid, only the upper-left tile needs to enqueue each region.
    const uint64_t now   = wd_now_ns();
    const bool     dense = analysis->changed_tile_count == server->total_tiles && server->tiles_x && server->tile_width &&
                           server->tile_height && WD_WIRE_TILE_MAX_WIDTH % server->tile_width == 0 &&
                           WD_WIRE_TILE_MAX_HEIGHT % server->tile_height == 0;
    for (uint32_t tile_id = 0; tile_id < server->total_tiles; ++tile_id)
    {
        if (analysis->changed_tiles[tile_id])
        {
            const bool mark = !dense || ((tile_id % server->tiles_x) * server->tile_width % WD_WIRE_TILE_MAX_WIDTH == 0 &&
                                         (tile_id / server->tiles_x) * server->tile_height % WD_WIRE_TILE_MAX_HEIGHT == 0);
            wd_detect_one_dirty_tile_into_queue_locked(server, (uint16_t)tile_id, now, mark);
        }
    }
    return analysis->changed_tile_count;
}

static void wd_stream_note_mode_frame_locked(struct wd_net_state* net, uint16_t dirty_tiles, uint16_t pending_tiles, uint32_t total_tiles,
                                             bool budget_pressure, bool full_refresh) {
    if (!net)
    {
        return;
    }

    if (net->stream_policy.video_bootstrap_pending)
    {
        net->stats.stream_mode_bootstrap_suppressed_samples++;
        return;
    }

    if (full_refresh)
    {
        net->stats.stream_mode_full_refresh_samples++;
        if (budget_pressure)
        {
            net->stats.stream_mode_full_refresh_budget_pressure_frames++;
        }
        return;
    }

    const uint64_t dirty_coverage   = wd_stream_coverage_per_mille(dirty_tiles, total_tiles);
    const uint64_t pending_coverage = wd_stream_coverage_per_mille(pending_tiles, total_tiles);

    net->stats.stream_mode_frame_samples++;
    if (dirty_tiles != 0)
    {
        net->stats.stream_mode_changed_frame_samples++;
    }
    net->stats.stream_mode_dirty_coverage_per_mille_sum += dirty_coverage;
    if (dirty_coverage > net->stats.stream_mode_dirty_coverage_per_mille_peak)
    {
        net->stats.stream_mode_dirty_coverage_per_mille_peak = dirty_coverage;
    }

    net->stats.stream_mode_pending_coverage_per_mille_sum += pending_coverage;
    if (pending_coverage > net->stats.stream_mode_pending_coverage_per_mille_peak)
    {
        net->stats.stream_mode_pending_coverage_per_mille_peak = pending_coverage;
    }

    if (budget_pressure)
    {
        net->stats.stream_mode_budget_pressure_frames++;
    }
}

struct wd_wire_tile_candidate {
    uint16_t width;
    uint16_t height;
    uint16_t tile_id;
    uint16_t covered_base_ids[WD_WIRE_TILE_MAX_BASE_TILES];
    uint16_t covered_base_count;
    uint32_t uncompressed_size;
    uint32_t compressed_size;
    uint32_t wire_size;
    bool     compressed_payload;
};

struct wd_parallel_encode_result {
    bool                          valid;
    bool                          budget_blocked;
    uint16_t                      top_region_id;
    struct wd_wire_tile_candidate candidate;
    uint64_t                      covered_dirty_epochs[WD_WIRE_TILE_MAX_BASE_TILES];
    struct wd_buffer*             payload;
    uint32_t                      payload_size;
    uint64_t                      worker_encode_ns;
    uint64_t                      framebuffer_generation;
};

struct wd_parallel_encode_job {
    struct wd_server*                 server;
    const uint32_t*                   framebuffer_xrgb8888;
    uint32_t                          display_width;
    uint32_t                          display_height;
    uint16_t                          tile_width;
    uint16_t                          tile_height;
    uint16_t                          tiles_x;
    uint16_t                          tiles_y;
    uint16_t                          total_tiles;
    uint16_t                          top_region_id;
    uint64_t                          input_sequence;
    uint64_t                          remaining_byte_budget;
    uint64_t                          framebuffer_generation;
    uint16_t                          udp_payload_target;
    uint8_t                           compression_benchmark_mode;
    bool                              compare_damage_extent;
    struct wd_tile_work_snapshot      work_snapshot;
    uint64_t                          compression_attempts;
    uint64_t                          compression_wins;
    uint64_t                          compression_entropy_skips;
    uint64_t                          compression_adaptive_skips;
    uint64_t                          compression_nonwins;
    uint64_t                          compression_forced_choices;
    uint64_t                          compression_ns;
    uint64_t                          compression_saved_wire_bytes;
    uint64_t                          tile_attempts[WD_SUPPORTED_TILE_SIZE_COUNT];
    uint64_t                          tile_payload_splits;
    struct wd_parallel_encode_result* result;
    uint16_t                          result_capacity;
    uint16_t                          result_count;
};

enum { WD_WORKER_PAYLOAD_SLOTS = 16 };

struct wd_encoder_worker_state {
    _Alignas(64) struct wd_encoder_pool* pool;
    struct wd_buffer*                  payload_slots[WD_WORKER_PAYLOAD_SLOTS];
    unsigned                           payload_cursor;
    pthread_t                          thread;
    uint8_t*                           tile_bytes;
    uint8_t*                           compressed_tile;
    size_t                             compressed_capacity;
    struct wd_zstd_compressor*         compressor;
    struct wd_tile_compression_advisor base_advisor;
    /* Keep the accepted single-packet payload while pricing a smaller square. */
    uint8_t original_payload[WD_WIRE_TILE_MAX_WIDTH * WD_WIRE_TILE_MAX_HEIGHT * WD_BYTES_PER_PIXEL];
};

struct wd_parallel_encode_batch {
    struct wd_parallel_encode_job* jobs;
    uint16_t                       job_count;
#ifdef WD_LOCK_TRACING
    uint64_t                       published_ns;
#endif
    /* Keep the network-lock budget at four completions per drain. */
    uint16_t ready[4];
    uint16_t ready_count;
    uint16_t ready_index;
};

struct wd_encoder_pool {
    pthread_mutex_t                  lock;
    pthread_cond_t                   work_cond;
    struct wd_encode_dispatch        dispatch;
    bool                             running;
    uint16_t                         thread_count;
    struct wd_parallel_encode_batch* batch;
    struct wd_encoder_worker_state   workers[WD_STREAM_ENCODER_MAX_THREADS];
};

struct wd_encode_workspace {
    uint16_t                          tile_capacity;
    uint16_t                          batch_capacity;
    uint16_t*                         regions;
    struct wd_parallel_encode_job*    jobs;
    struct wd_parallel_encode_result* results;
};

static void wd_stream_encode_workspace_free(struct wd_encode_workspace* workspace) {
    if (!workspace)
    {
        return;
    }
    free(workspace->regions);
    free(workspace->jobs);
    free(workspace->results);
    free(workspace);
}

static void wd_stream_encode_workspace_destroy(struct wd_server* server) {
    if (!server)
    {
        return;
    }
    wd_stream_encode_workspace_free(server->net.encode_workspace);
    server->net.encode_workspace = NULL;
}

static struct wd_encode_workspace* wd_stream_encode_workspace_ensure(struct wd_server* server, uint16_t tile_capacity,
                                                                     uint16_t batch_capacity) {
    if (!server || tile_capacity == 0 || batch_capacity == 0)
    {
        return NULL;
    }

    struct wd_encode_workspace* workspace = server->net.encode_workspace;
    if (!workspace || workspace->tile_capacity < tile_capacity || workspace->batch_capacity < batch_capacity)
    {
        const uint16_t next_tile_capacity =
            workspace && workspace->tile_capacity > tile_capacity ? workspace->tile_capacity : tile_capacity;
        const uint16_t next_batch_capacity =
            workspace && workspace->batch_capacity > batch_capacity ? workspace->batch_capacity : batch_capacity;
        struct wd_encode_workspace* next = calloc(1, sizeof(*next));
        if (!next)
        {
            return NULL;
        }
        next->tile_capacity      = next_tile_capacity;
        next->batch_capacity     = next_batch_capacity;
        next->regions            = calloc(next_tile_capacity, sizeof(*next->regions));
        next->jobs               = calloc(next_batch_capacity, sizeof(*next->jobs));
        next->results            = calloc((size_t)next_batch_capacity * WD_STREAM_ENCODER_MAX_RESULTS_PER_JOB, sizeof(*next->results));
        if (!next->regions || !next->jobs || !next->results)
        {
            wd_stream_encode_workspace_free(next);
            return NULL;
        }
        wd_stream_encode_workspace_free(workspace);
        server->net.encode_workspace = next;
        workspace                    = next;
    }

    /* Each admitted job initializes itself and owns only result_count
     * payloads. Leave the unused split capacity untouched. */
    return workspace;
}

static void*    wd_stream_encoder_worker_main(void* data);
static uint16_t wd_stream_encoder_thread_count(void);

static uint16_t wd_stream_encode_batch_capacity(const struct wd_server* server, uint16_t available_jobs, uint64_t fresh_budget) {
    uint16_t workers = wd_stream_encoder_thread_count();
    if (server && server->net.encoder_pool)
    {
        const struct wd_encoder_pool* pool = server->net.encoder_pool;
        if (pool->thread_count != 0)
        {
            workers = pool->thread_count;
        }
    }
    // Amortize worker wakeups on dense updates. Reserve a full datagram
    // per speculative job and keep repairs and constrained links shallow.
    const uint16_t waves = available_jobs > workers * WD_STREAM_ENCODER_QUEUE_WAVES &&
                                   fresh_budget >= (uint64_t)workers * WD_DENSE_QUEUE_WAVES * WD_UDP_PAYLOAD_TARGET
                               ? WD_DENSE_QUEUE_WAVES
                               : WD_STREAM_ENCODER_QUEUE_WAVES;
    return wd_tile_encode_pipeline_capacity(available_jobs, workers, waves);
}

static uint16_t wd_stream_encoder_thread_count(void) {
    return (uint16_t)wd_linux_encoder_count();
}

static void wd_stream_encoder_pool_destroy(struct wd_server* server) {
    if (!server || !server->net.encoder_pool)
    {
        return;
    }

    struct wd_encoder_pool* pool = server->net.encoder_pool;
    pthread_mutex_lock(&pool->lock);
    pool->running = false;
    pthread_cond_broadcast(&pool->work_cond);
    pthread_mutex_unlock(&pool->lock);

    for (uint16_t i = 0; i < pool->thread_count; ++i)
    {
        pthread_join(pool->workers[i].thread, NULL);
        for (unsigned slot = 0; slot < WD_WORKER_PAYLOAD_SLOTS; ++slot)
        {
            wd_buffer_release(pool->workers[i].payload_slots[slot]);
        }
        free(pool->workers[i].tile_bytes);
        pool->workers[i].tile_bytes = NULL;
        free(pool->workers[i].compressed_tile);
        pool->workers[i].compressed_tile = NULL;
        wd_zstd_compressor_destroy(pool->workers[i].compressor);
        pool->workers[i].compressor = NULL;
    }

    wd_encode_dispatch_destroy(&pool->dispatch);
    pthread_cond_destroy(&pool->work_cond);
    pthread_mutex_destroy(&pool->lock);
    free(pool);
    server->net.encoder_pool = NULL;
}

static bool wd_stream_encoder_pool_ensure(struct wd_server* server) {
    if (!server)
    {
        return false;
    }
    if (server->net.encoder_pool)
    {
        return true;
    }

    struct wd_encoder_pool* pool = aligned_alloc(_Alignof(struct wd_encoder_pool), sizeof(*pool));
    if (!pool)
    {
        return false;
    }
    memset(pool, 0, sizeof(*pool));
    if (pthread_mutex_init(&pool->lock, NULL) != 0)
    {
        free(pool);
        return false;
    }
    wd_trace_register(WD_LOCK_ENCODE_POOL, &pool->lock);
    if (pthread_cond_init(&pool->work_cond, NULL) != 0)
    {
        pthread_mutex_destroy(&pool->lock);
        free(pool);
        return false;
    }
    if (!wd_encode_dispatch_init(&pool->dispatch))
    {
        pthread_cond_destroy(&pool->work_cond);
        pthread_mutex_destroy(&pool->lock);
        free(pool);
        return false;
    }

    const uint32_t max_wire_tile_bytes = WD_WIRE_TILE_MAX_WIDTH * WD_WIRE_TILE_MAX_HEIGHT * WD_BYTES_PER_PIXEL;
    const size_t   compressed_capacity = wd_zstd_compress_bound(max_wire_tile_bytes);
    pool->thread_count                 = wd_stream_encoder_thread_count();
    if (pool->thread_count == 0)
    {
        pool->thread_count = 1;
    }
    pool->running            = true;
    server->net.encoder_pool = pool;

    for (uint16_t i = 0; i < pool->thread_count; ++i)
    {
        pool->workers[i].pool                = pool;
        pool->workers[i].compressed_capacity = compressed_capacity;
        pool->workers[i].tile_bytes          = malloc(max_wire_tile_bytes);
        pool->workers[i].compressed_tile     = malloc(compressed_capacity);
        pool->workers[i].compressor          = wd_zstd_compressor_create();
        if (!pool->workers[i].tile_bytes || !pool->workers[i].compressed_tile || !pool->workers[i].compressor ||
            pthread_create(&pool->workers[i].thread, NULL, wd_stream_encoder_worker_main, &pool->workers[i]) != 0)
        {
            free(pool->workers[i].tile_bytes);
            pool->workers[i].tile_bytes = NULL;
            free(pool->workers[i].compressed_tile);
            pool->workers[i].compressed_tile = NULL;
            wd_zstd_compressor_destroy(pool->workers[i].compressor);
            pool->workers[i].compressor = NULL;
            pool->thread_count          = i;
            wd_stream_encoder_pool_destroy(server);
            return false;
        }
    }

    return true;
}

static bool wd_stream_encoder_pool_start(struct wd_server* server, struct wd_parallel_encode_batch* batch,
                                         uint16_t* out_worker_threads) {
    if (out_worker_threads)
    {
        *out_worker_threads = 0;
    }
    if (!server || !batch || batch->job_count == 0 || !wd_stream_encoder_pool_ensure(server))
    {
        return false;
    }

    struct wd_encoder_pool* pool = server->net.encoder_pool;
    pthread_mutex_lock(&pool->lock);
    if (!pool->running || pool->batch || !wd_encode_dispatch_start(&pool->dispatch, batch->job_count))
    {
        pthread_mutex_unlock(&pool->lock);
        return false;
    }

    batch->ready_index = batch->ready_count = 0;
#ifdef WD_LOCK_TRACING
    batch->published_ns = wd_now_ns();
#endif
    pool->batch = batch;
    if (out_worker_threads)
    {
        *out_worker_threads = pool->thread_count;
    }
    if (batch->job_count >= pool->thread_count)
    {
        pthread_cond_broadcast(&pool->work_cond);
    }
    else
    {
        for (uint16_t i = 0; i < batch->job_count; ++i)
            pthread_cond_signal(&pool->work_cond);
    }
    pthread_mutex_unlock(&pool->lock);
    return true;
}

static bool wd_stream_encoder_pool_wait_completion(struct wd_server* server, struct wd_parallel_encode_batch* batch,
                                                   uint16_t* out_job_index) {
    if (!server || !batch || !out_job_index || !server->net.encoder_pool)
    {
        return false;
    }

    struct wd_encoder_pool* pool = server->net.encoder_pool;
    batch->ready_index = 0;
    batch->ready_count = wd_encode_dispatch_drain(&pool->dispatch, batch->ready,
                                                  sizeof(batch->ready) / sizeof(batch->ready[0]));
    if (!batch->ready_count)
        return false;
    *out_job_index = batch->ready[batch->ready_index++];
    return true;
}

static void wd_stream_encoder_pool_finish(struct wd_server* server, struct wd_parallel_encode_batch* batch) {
    if (!server || !batch || !server->net.encoder_pool)
    {
        return;
    }

    struct wd_encoder_pool* pool = server->net.encoder_pool;
    /* Normally already empty. Early exits must still retire every producer
     * before the caller frees payloads or reuses the job workspace. */
    while (wd_encode_dispatch_drain(&pool->dispatch, batch->ready, sizeof(batch->ready) / sizeof(batch->ready[0])))
    {
    }
    pthread_mutex_lock(&pool->lock);
    if (pool->batch == batch)
    {
        pool->batch = NULL;
    }
    pthread_mutex_unlock(&pool->lock);
}

void wd_stream_wait_for_encoder_idle_locked(struct wd_server* server) {
    if (!server)
    {
        return;
    }
    while (server->net.encoder_batch_active)
    {
        pthread_cond_wait(&server->net.encoder_idle_cond, &server->net.lock);
    }
}

static bool wd_stream_collect_wire_tile_base_ids(const struct wd_server* server, uint16_t tile_id, uint16_t tile_width,
                                                 uint16_t tile_height, uint16_t* out_ids, uint16_t* out_count, uint16_t max_count) {
    if (!server || !out_ids || !out_count || tile_width == 0 || tile_height == 0 || server->tile_width == 0 || server->tile_height == 0)
    {
        return false;
    }

    *out_count             = 0;
    const uint16_t tiles_x = wd_tiles_for_width_with_tile(server->display_width, tile_width);
    if (tiles_x == 0)
    {
        return false;
    }

    const uint32_t x = wd_tile_start_x_for_tile(tile_id, tiles_x, tile_width);
    const uint32_t y = wd_tile_start_y_for_tile(tile_id, tiles_x, tile_height);
    const uint32_t w = wd_tile_visible_width_for_tile(server->display_width, tile_id, tiles_x, tile_width);
    const uint32_t h = wd_tile_visible_height_for_tile(server->display_height, tile_id, tiles_x, tile_height);
    if (w == 0 || h == 0)
    {
        return false;
    }

    uint32_t bx0 = x / server->tile_width;
    uint32_t by0 = y / server->tile_height;
    uint32_t bx1 = (x + w - 1u) / server->tile_width;
    uint32_t by1 = (y + h - 1u) / server->tile_height;
    if (bx1 >= server->tiles_x)
    {
        bx1 = (uint32_t)server->tiles_x - 1u;
    }
    if (by1 >= server->tiles_y)
    {
        by1 = (uint32_t)server->tiles_y - 1u;
    }

    for (uint32_t by = by0; by <= by1; ++by)
    {
        for (uint32_t bx = bx0; bx <= bx1; ++bx)
        {
            uint32_t base_id = by * (uint32_t)server->tiles_x + bx;
            if (base_id >= server->total_tiles || *out_count >= max_count)
            {
                return false;
            }
            out_ids[(*out_count)++] = (uint16_t)base_id;
        }
    }
    return *out_count != 0;
}

static bool wd_stream_wire_tile_for_pixel(const struct wd_server* server, uint32_t x, uint32_t y, uint16_t tile_width, uint16_t tile_height,
                                          uint16_t* out_tile_id) {
    if (!server || !out_tile_id || tile_width == 0 || tile_height == 0 || x >= server->display_width || y >= server->display_height)
    {
        return false;
    }

    const uint16_t tiles_x = wd_tiles_for_width_with_tile(server->display_width, tile_width);
    const uint16_t tiles_y = wd_tiles_for_height_with_tile(server->display_height, tile_height);
    if (tiles_x == 0 || tiles_y == 0)
    {
        return false;
    }

    const uint32_t tx = x / tile_width;
    const uint32_t ty = y / tile_height;
    const uint32_t id = ty * (uint32_t)tiles_x + tx;
    if (tx >= tiles_x || ty >= tiles_y || id > UINT16_MAX)
    {
        return false;
    }

    *out_tile_id = (uint16_t)id;
    return true;
}

static bool wd_stream_top_region_for_base_tile(const struct wd_server* server, uint16_t base_tile_id, uint16_t* out_region_id) {
    if (!server || !out_region_id || base_tile_id >= server->total_tiles || server->tiles_x == 0)
    {
        return false;
    }

    const uint32_t bx = (uint32_t)base_tile_id % server->tiles_x;
    const uint32_t by = (uint32_t)base_tile_id / server->tiles_x;
    const uint32_t x  = bx * server->tile_width;
    const uint32_t y  = by * server->tile_height;
    return wd_stream_wire_tile_for_pixel(server, x, y, WD_WIRE_TILE_MAX_WIDTH, WD_WIRE_TILE_MAX_HEIGHT, out_region_id);
}

static struct wd_dirty_region_scheduler* wd_stream_dirty_region_scheduler_locked(struct wd_server* server) {
    if (!server)
    {
        return NULL;
    }
    if (!server->net.dirty_region_scheduler)
    {
        const uint16_t regions_x     = wd_tiles_for_width_with_tile(server->display_width, WD_WIRE_TILE_MAX_WIDTH);
        const uint16_t regions_total = wd_total_tiles_for_size_with_tile(server->display_width, server->display_height,
                                                                         WD_WIRE_TILE_MAX_WIDTH, WD_WIRE_TILE_MAX_HEIGHT);
        server->net.dirty_region_scheduler =
            wd_dirty_region_scheduler_create(regions_total, regions_x, WD_STREAM_DIRTY_REGION_STARVATION_NS);
    }
    return server->net.dirty_region_scheduler;
}

static void wd_stream_sync_dirty_region_count_locked(struct wd_server* server) {
    if (server)
    {
        server->net.dirty_region_count = wd_dirty_region_scheduler_count(server->net.dirty_region_scheduler);
    }
}

static void wd_stream_mark_dirty_top_region_locked(struct wd_server* server, uint16_t base_tile_id) {
    if (!server)
    {
        return;
    }

    uint16_t region_id = 0;
    if (!wd_stream_top_region_for_base_tile(server, base_tile_id, &region_id))
    {
        return;
    }

    struct wd_dirty_region_scheduler* scheduler = wd_stream_dirty_region_scheduler_locked(server);
    if (!scheduler)
    {
        return;
    }
    (void)wd_dirty_region_scheduler_enqueue(scheduler, region_id, wd_now_ns());
    wd_stream_sync_dirty_region_count_locked(server);
}

static void wd_stream_remove_dirty_top_region_locked(struct wd_server* server, uint16_t region_id) {
    if (!server || !server->net.dirty_region_scheduler)
    {
        return;
    }
    wd_dirty_region_scheduler_forget(server->net.dirty_region_scheduler, region_id);
    wd_stream_sync_dirty_region_count_locked(server);
}

static bool wd_stream_top_region_still_dirty_locked(struct wd_server* server, uint16_t region_id) {
    if (!server || !server->net.dirty_queued)
    {
        return false;
    }

    uint16_t ids[WD_WIRE_TILE_MAX_BASE_TILES];
    uint16_t count = 0;
    if (!wd_stream_collect_wire_tile_base_ids(server, region_id, WD_WIRE_TILE_MAX_WIDTH, WD_WIRE_TILE_MAX_HEIGHT, ids, &count,
                                              (uint16_t)(sizeof(ids) / sizeof(ids[0]))))
    {
        return false;
    }
    for (uint16_t i = 0; i < count; ++i)
    {
        if (ids[i] < server->total_tiles && server->net.dirty_queued[ids[i]])
        {
            return true;
        }
    }
    return false;
}

static void wd_stream_maybe_clear_dirty_top_region_for_base_locked(struct wd_server* server, uint16_t base_tile_id) {
    uint16_t region_id = 0;
    if (!wd_stream_top_region_for_base_tile(server, base_tile_id, &region_id))
    {
        return;
    }
    if (!wd_stream_top_region_still_dirty_locked(server, region_id))
    {
        wd_stream_remove_dirty_top_region_locked(server, region_id);
    }
}

/* Recheck the current path and header at send time. The probed payload
 * limit or the input sequence may have changed since worker dispatch. */
static bool wd_stream_result_fits_locked(const struct wd_server* server, const struct wd_parallel_encode_result* result,
                                         uint64_t remaining_bytes, uint64_t input_sequence) {
    const struct wd_wire_tile_candidate* candidate = &result->candidate;
    const uint16_t target =
        wd_tile_normalize_udp_payload_target(server->net.udp_payload_target, WD_UDP_PAYLOAD_TARGET, WD_UDP_TILE_PAYLOAD_MAX);
    const uint32_t wire = wd_stream_tile_wire_bytes_for_payload(result->payload_size, target, input_sequence, candidate->compressed_payload);
    const bool base = candidate->width == server->tile_width && candidate->height == server->tile_height;
    return wd_tile_candidate_fits(result->payload_size, target, wire, remaining_bytes, base);
}

static bool wd_stream_job_collect_wire_tile_base_ids(const struct wd_parallel_encode_job* job, uint16_t tile_id, uint16_t tile_width,
                                                     uint16_t tile_height, uint16_t* out_ids, uint16_t* out_count, uint16_t max_count) {
    if (!job || !out_ids || !out_count || tile_width == 0 || tile_height == 0 || job->tile_width == 0 || job->tile_height == 0)
    {
        return false;
    }

    *out_count             = 0;
    const uint16_t tiles_x = wd_tiles_for_width_with_tile(job->display_width, tile_width);
    if (tiles_x == 0)
    {
        return false;
    }

    const uint32_t x = wd_tile_start_x_for_tile(tile_id, tiles_x, tile_width);
    const uint32_t y = wd_tile_start_y_for_tile(tile_id, tiles_x, tile_height);
    const uint32_t w = wd_tile_visible_width_for_tile(job->display_width, tile_id, tiles_x, tile_width);
    const uint32_t h = wd_tile_visible_height_for_tile(job->display_height, tile_id, tiles_x, tile_height);
    if (w == 0 || h == 0)
    {
        return false;
    }

    uint32_t bx0 = x / job->tile_width;
    uint32_t by0 = y / job->tile_height;
    uint32_t bx1 = (x + w - 1u) / job->tile_width;
    uint32_t by1 = (y + h - 1u) / job->tile_height;
    if (bx1 >= job->tiles_x)
    {
        bx1 = (uint32_t)job->tiles_x - 1u;
    }
    if (by1 >= job->tiles_y)
    {
        by1 = (uint32_t)job->tiles_y - 1u;
    }

    for (uint32_t by = by0; by <= by1; ++by)
    {
        for (uint32_t bx = bx0; bx <= bx1; ++bx)
        {
            uint32_t base_id = by * (uint32_t)job->tiles_x + bx;
            if (WD_UNLIKELY(base_id >= job->total_tiles || *out_count >= max_count))
            {
                return false;
            }
            out_ids[(*out_count)++] = (uint16_t)base_id;
        }
    }
    return *out_count != 0;
}

static bool wd_stream_job_wire_tile_for_pixel(const struct wd_parallel_encode_job* job, uint32_t x, uint32_t y, uint16_t tile_width,
                                              uint16_t tile_height, uint16_t* out_tile_id) {
    if (!job || !out_tile_id || tile_width == 0 || tile_height == 0 || x >= job->display_width || y >= job->display_height)
    {
        return false;
    }

    const uint16_t tiles_x = wd_tiles_for_width_with_tile(job->display_width, tile_width);
    const uint16_t tiles_y = wd_tiles_for_height_with_tile(job->display_height, tile_height);
    if (tiles_x == 0 || tiles_y == 0)
    {
        return false;
    }

    const uint32_t tx = x / tile_width;
    const uint32_t ty = y / tile_height;
    const uint32_t id = ty * (uint32_t)tiles_x + tx;
    if (tx >= tiles_x || ty >= tiles_y || id > UINT16_MAX)
    {
        return false;
    }

    *out_tile_id = (uint16_t)id;
    return true;
}

static bool wd_stream_snapshot_region_has_dirty(const struct wd_parallel_encode_job* job, uint16_t wire_tile_id, uint16_t tile_width,
                                                uint16_t tile_height, uint16_t* out_ids, uint16_t* out_count, uint16_t max_count) {
    if (!job || !out_ids || !out_count)
    {
        return false;
    }
    if (!wd_stream_job_collect_wire_tile_base_ids(job, wire_tile_id, tile_width, tile_height, out_ids, out_count, max_count))
    {
        return false;
    }
    return wd_tile_work_snapshot_any_selected(&job->work_snapshot, out_ids, *out_count);
}

static uint8_t wd_stream_tile_bucket(uint16_t tile_width, uint16_t tile_height) {
    if (WD_LIKELY(tile_width == WD_TILE_SIZE_LARGE_WIDTH && tile_height == WD_TILE_SIZE_LARGE_HEIGHT))
    {
        return 0;
    }
    if (tile_width == WD_TILE_SIZE_MEDIUM_WIDTH && tile_height == WD_TILE_SIZE_MEDIUM_HEIGHT)
    {
        return 1;
    }
    if (tile_width == WD_TILE_SIZE_SMALL_WIDTH && tile_height == WD_TILE_SIZE_SMALL_HEIGHT)
    {
        return 2;
    }
    return 3;
}

static bool wd_stream_try_encode_candidate_for_snapshot(struct wd_parallel_encode_job* job, struct wd_encoder_worker_state* worker,
                                                        uint16_t wire_tile_id, uint16_t tile_width, uint16_t tile_height,
                                                        bool allow_compression, uint8_t* tile_bytes, uint8_t* compressed_tile,
                                                        size_t compressed_capacity, struct wd_wire_tile_candidate* out,
                                                        const uint16_t* covered_ids, uint16_t covered_count) {
    if (WD_UNLIKELY(!job || !worker || !job->server || !job->framebuffer_xrgb8888 || !tile_bytes || !compressed_tile || !out ||
        !covered_ids || !covered_count || covered_count > WD_WIRE_TILE_MAX_BASE_TILES))
    {
        return false;
    }

    const uint32_t uncompressed_size = (uint32_t)tile_width * (uint32_t)tile_height * WD_BYTES_PER_PIXEL;
    const uint16_t wire_tiles_x      = wd_tiles_for_width_with_tile(job->display_width, tile_width);
    const uint16_t wire_total_tiles  = wd_total_tiles_for_size_with_tile(job->display_width, job->display_height, tile_width, tile_height);
    if (WD_UNLIKELY(!wd_extract_tile_xrgb8888_for_tile_sized(job->framebuffer_xrgb8888, job->display_width, job->display_height, wire_tiles_x,
                                                 wire_total_tiles, wire_tile_id, tile_width, tile_height, tile_bytes,
                                                 (size_t)WD_WIRE_TILE_MAX_WIDTH * WD_WIRE_TILE_MAX_HEIGHT * WD_BYTES_PER_PIXEL)))
    {
        return false;
    }

    job->tile_attempts[wd_stream_tile_bucket(tile_width, tile_height)]++;
    const uint32_t raw_wire = wd_stream_tile_wire_bytes_for_payload(uncompressed_size, job->udp_payload_target, job->input_sequence, false);
    uint32_t compressed_wire = 0;
    uint32_t compressed_size    = 0;
    bool     compressed_payload = false;
    if (allow_compression)
    {
        const uint8_t benchmark_mode = job->compression_benchmark_mode;
        /* When raw data would fragment, measure this tile even after a
         * streak of incompressible frames. Only a raw single-packet base
         * tile can safely use the entropy and history shortcuts. */
        const bool needs_fit = uncompressed_size > job->udp_payload_target;
        const bool use_advisor = benchmark_mode == WD_TILE_COMPRESSION_BENCH_AUTO && !needs_fit &&
                                 tile_width == job->tile_width && tile_height == job->tile_height;
        const bool entropy_ok = !use_advisor ||
                                wd_tile_xrgb_payload_may_compress(tile_bytes, uncompressed_size);
        struct wd_tile_compression_advisor* advisor = &worker->base_advisor;
        bool advisor_ok = true;
        if (use_advisor && entropy_ok)
        {
            advisor_ok = wd_tile_compression_advisor_should_attempt(advisor);
        }

        if (benchmark_mode == WD_TILE_COMPRESSION_BENCH_AUTO && !entropy_ok)
        {
            job->compression_entropy_skips++;
        }
        else if (benchmark_mode == WD_TILE_COMPRESSION_BENCH_AUTO && !advisor_ok)
        {
            job->compression_adaptive_skips++;
        }
        else if (wd_tile_compression_benchmark_should_attempt(benchmark_mode, entropy_ok, advisor_ok))
        {
            job->compression_attempts++;
            const uint64_t compression_start_ns = wd_now_ns();
            const bool     compressed = wd_zstd_compress_with_context(worker->compressor, tile_bytes, uncompressed_size, compressed_tile,
                                                                      compressed_capacity, WD_ZSTD_LEVEL, &compressed_size);
            job->compression_ns += wd_now_ns() - compression_start_ns;
            if (WD_LIKELY(compressed))
                compressed_wire = wd_stream_tile_wire_bytes_for_payload(compressed_size, job->udp_payload_target, job->input_sequence, true);
            const bool avoids_split = needs_fit && compressed_size <= job->udp_payload_target;
            const bool worthwhile = compressed && compressed_size < uncompressed_size &&
                (avoids_split || wd_tile_wire_savings_sufficient(compressed_wire, raw_wire, WD_STREAM_TILE_COMPRESSION_MIN_SAVINGS_BYTES,
                                                                 WD_STREAM_TILE_COMPRESSION_MIN_SAVINGS_PERCENT));
            compressed_payload    = wd_tile_compression_benchmark_choose_compressed(benchmark_mode, compressed, worthwhile);

            if (use_advisor)
            {
                wd_tile_compression_advisor_record(advisor, worthwhile);
            }
            if (worthwhile)
            {
                job->compression_wins++;
                job->compression_saved_wire_bytes += raw_wire - compressed_wire;
            }
            else
            {
                job->compression_nonwins++;
                if (compressed_payload)
                {
                    job->compression_forced_choices++;
                }
            }
        }
    }

    memset(out, 0, sizeof(*out));
    out->width   = tile_width;
    out->height  = tile_height;
    out->tile_id = wire_tile_id;
    memcpy(out->covered_base_ids, covered_ids, (size_t)covered_count * sizeof(covered_ids[0]));
    out->covered_base_count = covered_count;
    out->uncompressed_size  = uncompressed_size;
    out->compressed_size    = compressed_size;
    out->wire_size = compressed_payload ? compressed_wire : raw_wire;
    out->compressed_payload = compressed_payload;
    return true;
}

/* The normal largest-first search has already found a packet that fits.
 * Price one smaller alternative only when it covers all the same damage.
 * Never trade a single packet for several, or assume a smaller raw area
 * gives a smaller compressed payload. */
static const uint8_t* wd_stream_choose_damage_payload(struct wd_parallel_encode_job* job, struct wd_encoder_worker_state* worker,
                                                      struct wd_wire_tile_candidate* candidate, const uint8_t* payload) {
    uint16_t anchor, side, id;
    if (!wd_tile_work_snapshot_damage_square(&job->work_snapshot, candidate->covered_base_ids, candidate->covered_base_count,
                                              job->tiles_x, &anchor, &side) ||
        side >= candidate->width ||
        !wd_stream_job_wire_tile_for_pixel(job, (anchor % job->tiles_x) * job->tile_width, (anchor / job->tiles_x) * job->tile_height,
                                           side, side, &id))
        return payload;

    uint16_t ids[WD_WIRE_TILE_MAX_BASE_TILES];
    uint16_t count = 0;
    if (!wd_stream_job_collect_wire_tile_base_ids(job, id, side, side, ids, &count, WD_WIRE_TILE_MAX_BASE_TILES))
        return payload;

    const uint32_t bytes = candidate->compressed_payload ? candidate->compressed_size : candidate->uncompressed_size;
    if (WD_UNLIKELY(bytes > sizeof(worker->original_payload)))
        return payload;
    memcpy(worker->original_payload, payload, bytes);

    struct wd_wire_tile_candidate smaller;
    if (wd_stream_try_encode_candidate_for_snapshot(job, worker, id, side, side, true, worker->tile_bytes, worker->compressed_tile,
                                                    worker->compressed_capacity, &smaller, ids, count) &&
        smaller.wire_size < candidate->wire_size)
    {
        *candidate = smaller;
        return smaller.compressed_payload ? worker->compressed_tile : worker->tile_bytes;
    }
    return worker->original_payload;
}

static bool wd_stream_append_snapshot_result(struct wd_parallel_encode_job* job, struct wd_encoder_worker_state* worker,
                                             const struct wd_wire_tile_candidate* candidate, const uint8_t* payload) {
    if (WD_UNLIKELY(!job || !candidate || !payload || !job->result || job->result_count >= job->result_capacity))
    {
        return false;
    }

    const uint32_t payload_size              = candidate->compressed_payload ? candidate->compressed_size : candidate->uncompressed_size;
    struct wd_parallel_encode_result* result = &job->result[job->result_count];
    memset(result, 0, sizeof(*result));
    if (!wd_tile_work_snapshot_copy_epochs(&job->work_snapshot, candidate->covered_base_ids, candidate->covered_base_count,
                                            result->covered_dirty_epochs))
    {
        return false;
    }
    result->top_region_id          = job->top_region_id;
    result->framebuffer_generation = job->framebuffer_generation;
    const unsigned slot = worker->payload_cursor++ % WD_WORKER_PAYLOAD_SLOTS;
    result->payload = wd_buffer_copy_cached(&worker->payload_slots[slot], payload, payload_size);
    if (WD_UNLIKELY(!result->payload))
    {
        return false;
    }

    result->payload_size = payload_size;
    result->candidate    = *candidate;
    result->valid = true;
    job->result_count++;
    return true;
}

static bool wd_stream_encode_region_recursive_snapshot(struct wd_parallel_encode_job* job, struct wd_encoder_worker_state* worker,
                                                       uint16_t wire_tile_id, uint16_t tile_width, uint16_t tile_height,
                                                       uint8_t* tile_bytes, uint8_t* compressed_tile, size_t compressed_capacity,
                                                       bool* out_budget_blocked) {
    if (out_budget_blocked)
    {
        *out_budget_blocked = false;
    }
    if (!job || !worker || !job->server || !tile_bytes || !compressed_tile)
    {
        return false;
    }
    if (job->result_count >= job->result_capacity)
    {
        return false;
    }

    uint16_t covered_count = 0;
    uint16_t covered_ids[WD_WIRE_TILE_MAX_BASE_TILES];
    if (!wd_stream_snapshot_region_has_dirty(job, wire_tile_id, tile_width, tile_height, covered_ids, &covered_count,
                                             (uint16_t)(sizeof(covered_ids) / sizeof(covered_ids[0]))))
    {
        return false;
    }

    const bool                    is_base_tile      = tile_width == job->tile_width && tile_height == job->tile_height;
    const bool                    allow_compression = true;
    struct wd_wire_tile_candidate candidate;
    /* Only wire_size is consulted when extraction fails. */
    candidate.wire_size = 0;
    if (wd_stream_try_encode_candidate_for_snapshot(job, worker, wire_tile_id, tile_width, tile_height, allow_compression, tile_bytes,
                                                    compressed_tile, compressed_capacity, &candidate, covered_ids, covered_count))
    {
        const uint32_t payload = candidate.compressed_payload ? candidate.compressed_size : candidate.uncompressed_size;
        if (wd_tile_candidate_fits(payload, job->udp_payload_target, candidate.wire_size, job->remaining_byte_budget, is_base_tile))
        {
            const uint8_t* bytes = candidate.compressed_payload ? compressed_tile : tile_bytes;
            if (job->compare_damage_extent && !is_base_tile)
                bytes = wd_stream_choose_damage_payload(job, worker, &candidate, bytes);
            return wd_stream_append_snapshot_result(job, worker, &candidate, bytes);
        }
        if (!is_base_tile && payload > job->udp_payload_target)
            job->tile_payload_splits++;
    }

    if (is_base_tile)
    {
        if (candidate.wire_size > job->remaining_byte_budget && out_budget_blocked)
        {
            *out_budget_blocked = true;
        }
        return false;
    }

    const uint16_t parent_tiles_x = wd_tiles_for_width_with_tile(job->display_width, tile_width);
    const uint32_t start_x        = wd_tile_start_x_for_tile(wire_tile_id, parent_tiles_x, tile_width);
    const uint32_t start_y        = wd_tile_start_y_for_tile(wire_tile_id, parent_tiles_x, tile_height);
    uint16_t       child_width    = 0;
    uint16_t       child_height   = 0;
    uint16_t       child_count    = 0;
    uint16_t       child_ids[4];

    if (tile_width == WD_WIRE_TILE_MAX_WIDTH && tile_height == WD_WIRE_TILE_MAX_HEIGHT)
    {
        child_width          = WD_TILE_SIZE_MEDIUM_WIDTH;
        child_height         = WD_TILE_SIZE_MEDIUM_HEIGHT;
        const uint32_t xs[2] = {start_x, start_x + child_width};
        for (uint16_t i = 0; i < 2; ++i)
        {
            if (xs[i] < job->display_width && start_y < job->display_height &&
                wd_stream_job_wire_tile_for_pixel(job, xs[i], start_y, child_width, child_height, &child_ids[child_count]))
            {
                child_count++;
            }
        }
    }
    else if (tile_width == WD_TILE_SIZE_MEDIUM_WIDTH && tile_height == WD_TILE_SIZE_MEDIUM_HEIGHT)
    {
        child_width          = WD_TILE_SIZE_SMALL_WIDTH;
        child_height         = WD_TILE_SIZE_SMALL_HEIGHT;
        const uint32_t xs[2] = {start_x, start_x + child_width};
        const uint32_t ys[2] = {start_y, start_y + child_height};
        for (uint16_t y = 0; y < 2; ++y)
        {
            for (uint16_t x = 0; x < 2; ++x)
            {
                if (xs[x] < job->display_width && ys[y] < job->display_height &&
                    wd_stream_job_wire_tile_for_pixel(job, xs[x], ys[y], child_width, child_height, &child_ids[child_count]))
                {
                    child_count++;
                }
            }
        }
    }
    else if (tile_width == WD_TILE_SIZE_SMALL_WIDTH && tile_height == WD_TILE_SIZE_SMALL_HEIGHT)
    {
        child_width          = job->tile_width;
        child_height         = job->tile_height;
        const uint32_t xs[2] = {start_x, start_x + child_width};
        const uint32_t ys[2] = {start_y, start_y + child_height};
        for (uint16_t y = 0; y < 2; ++y)
        {
            for (uint16_t x = 0; x < 2; ++x)
            {
                if (xs[x] < job->display_width && ys[y] < job->display_height &&
                    wd_stream_job_wire_tile_for_pixel(job, xs[x], ys[y], child_width, child_height, &child_ids[child_count]))
                {
                    child_count++;
                }
            }
        }
    }
    else
    {
        return false;
    }

    bool any_encoded        = false;
    bool any_budget_blocked = false;
    for (uint16_t i = 0; i < child_count; ++i)
    {
        bool child_budget_blocked = false;
        if (wd_stream_encode_region_recursive_snapshot(job, worker, child_ids[i], child_width, child_height, tile_bytes, compressed_tile,
                                                       compressed_capacity, &child_budget_blocked))
        {
            any_encoded = true;
        }
        if (child_budget_blocked)
        {
            any_budget_blocked = true;
        }
        if (job->result_count >= job->result_capacity)
        {
            break;
        }
    }
    if (any_budget_blocked && out_budget_blocked)
    {
        *out_budget_blocked = true;
    }
    return any_encoded;
}

static void wd_stream_parallel_encode_one_job(struct wd_parallel_encode_job* job, struct wd_encoder_worker_state* worker) {
    if (!job || !job->result || !job->result_capacity)
    {
        return;
    }
    job->result_count = 0;

    const uint64_t start_ns       = wd_now_ns();
    bool           budget_blocked = false;
    if (WD_LIKELY(worker && job->server && worker->tile_bytes && worker->compressed_tile))
    {
        /* Fresh damage and repairs both start at the largest bucket,
         * including sparse updates. Recursion visits only selected children. */
        (void)wd_stream_encode_region_recursive_snapshot(job, worker, job->top_region_id, WD_WIRE_TILE_MAX_WIDTH, WD_WIRE_TILE_MAX_HEIGHT,
                                                        worker->tile_bytes, worker->compressed_tile, worker->compressed_capacity,
                                                        &budget_blocked);
    }
    if (!job->result_count)
    {
        /* Both consumers inspect slot zero for a blocked or empty job. */
        job->result[0] = (struct wd_parallel_encode_result){
            .budget_blocked = budget_blocked, .top_region_id = job->top_region_id, .framebuffer_generation = job->framebuffer_generation};
    }
    const uint64_t end_ns = wd_now_ns();
    job->result[0].worker_encode_ns = end_ns - start_ns;
    wd_trace_span(WD_TRACE_ENCODE_JOB, start_ns, end_ns);
}

static void* wd_stream_encoder_worker_main(void* data) {
    struct wd_encoder_worker_state* worker = data;
    if (!worker || !worker->pool)
    {
        return NULL;
    }

    struct wd_encoder_pool* pool = worker->pool;
    wd_linux_thread(WD_CPU_ENCODER, (unsigned)(worker - pool->workers), "wd-encode");
    pthread_mutex_lock(&pool->lock);
    for (;;)
    {
        uint16_t index = 0;
        while (pool->running && (!pool->batch || !wd_encode_dispatch_claim(&pool->dispatch, &index)))
        {
            pthread_cond_wait(&pool->work_cond, &pool->lock);
        }

        if (WD_UNLIKELY(!pool->running))
        {
            pthread_mutex_unlock(&pool->lock);
            break;
        }

        struct wd_parallel_encode_batch* batch = pool->batch;
        pthread_mutex_unlock(&pool->lock);
        wd_trace_span(WD_TRACE_POOL_DISPATCH, batch->published_ns, wd_now_ns());

        for (;;)
        {
            wd_stream_parallel_encode_one_job(&batch->jobs[index], worker);

            /* Reserve the next job before publishing. Once our last result
             * is visible, the consumer may immediately retire this batch. */
            uint16_t next = 0;
            const bool more = wd_encode_dispatch_claim(&pool->dispatch, &next);
            wd_encode_dispatch_publish(&pool->dispatch, index);
            if (!more)
                break;
            index = next;
        }
        pthread_mutex_lock(&pool->lock);
    }
    return NULL;
}

static void wd_stream_compact_retransmit_queue_locked(struct wd_server* server) {
    if (!server || !server->net.retransmit_queue || !server->net.retransmit_queued)
    {
        return;
    }

    struct wd_net_state* net       = &server->net;
    uint16_t             out_count = 0;
    for (uint16_t i = 0; i < net->retransmit_queue_count; ++i)
    {
        const uint16_t tile_id = net->retransmit_queue[i];
        if (tile_id < server->total_tiles && net->retransmit_queued[tile_id])
        {
            net->retransmit_queue[out_count++] = tile_id;
        }
    }
    net->retransmit_queue_count = out_count;
}

static bool wd_stream_region_list_contains(const uint16_t* regions, uint16_t count, uint16_t region_id) {
    if (!regions)
    {
        return false;
    }
    for (uint16_t i = 0; i < count; ++i)
    {
        if (regions[i] == region_id)
        {
            return true;
        }
    }
    return false;
}

static bool wd_stream_update_base_tile_metadata_locked(struct wd_server* server, uint16_t base_tile_id, uint64_t generation,
                                                       uint64_t timestamp_ns, uint64_t input_sequence) {
    if (!server || base_tile_id >= server->total_tiles)
    {
        return false;
    }

    struct wd_tile_state* tile = &server->net.tiles[base_tile_id];
    tile->generation           = generation;
    tile->timestamp_ns         = timestamp_ns;
    tile->input_sequence       = input_sequence;
    return true;
}

enum wd_encode_selection_source {
    WD_ENCODE_SELECTION_FRESH = 0,
    WD_ENCODE_SELECTION_RETRANSMIT,
};

static bool wd_stream_retransmit_tile_selected_locked(const struct wd_server* server, uint16_t tile_id) {
    if (!server || tile_id >= server->total_tiles)
    {
        return false;
    }

    const struct wd_net_state* net = &server->net;
    if (!net->retransmit_queued || !net->retransmit_queued[tile_id])
    {
        return false;
    }
    if (net->dirty_queued && net->dirty_queued[tile_id])
    {
        return false;
    }

    const uint64_t requested_generation = net->retransmit_requested_generation ? net->retransmit_requested_generation[tile_id] : 0;
    return requested_generation == 0 || net->tiles[tile_id].generation >= requested_generation;
}

static bool wd_stream_capture_job_snapshot_locked(struct wd_parallel_encode_job* job, const struct wd_server* server,
                                                  enum wd_encode_selection_source source) {
    if (!job || !server)
    {
        return false;
    }

    uint16_t ids[WD_WIRE_TILE_MAX_BASE_TILES];
    uint16_t count = 0;
    if (!wd_stream_collect_wire_tile_base_ids(server, job->top_region_id, WD_WIRE_TILE_MAX_WIDTH, WD_WIRE_TILE_MAX_HEIGHT, ids, &count,
                                              (uint16_t)(sizeof(ids) / sizeof(ids[0]))))
    {
        return false;
    }

    wd_tile_work_snapshot_reset(&job->work_snapshot);
    bool has_clean = false;
    bool other_queue = false;
    for (uint16_t i = 0; i < count; ++i)
    {
        const uint16_t base_id = ids[i];
        const bool selected    = source == WD_ENCODE_SELECTION_RETRANSMIT ? wd_stream_retransmit_tile_selected_locked(server, base_id)
                                                                          : (server->net.dirty_queued && server->net.dirty_queued[base_id]);
        if (!selected)
        {
            has_clean = true;
            /* A larger candidate can also clear work from the other queue. */
            other_queue |= (server->net.dirty_queued && server->net.dirty_queued[base_id]) ||
                           (server->net.retransmit_queued && server->net.retransmit_queued[base_id]);
        }
        const uint64_t dirty_epoch = server->net.dirty_epochs ? server->net.dirty_epochs[base_id] : 0;
        if (!wd_tile_work_snapshot_add(&job->work_snapshot, base_id, selected, dirty_epoch))
        {
            return false;
        }
    }
    job->compare_damage_extent = has_clean && !other_queue && job->tile_width == WD_BASE_TILE_WIDTH &&
                                 job->tile_height == WD_BASE_TILE_HEIGHT && job->compression_benchmark_mode == WD_TILE_COMPRESSION_BENCH_AUTO;
    return true;
}

static bool wd_stream_init_encode_job_locked(struct wd_parallel_encode_job* job, struct wd_server* server, uint16_t top_region_id,
                                             uint64_t input_sequence, uint64_t remaining_byte_budget,
                                             enum wd_encode_selection_source source, struct wd_parallel_encode_result* result,
                                             uint16_t result_capacity) {
    if (!job || !server)
    {
        return false;
    }

    memset(job, 0, sizeof(*job));
    job->server                     = server;
    job->framebuffer_xrgb8888       = server->frames.live.pixels;
    job->display_width              = server->display_width;
    job->display_height             = server->display_height;
    job->tile_width                 = server->tile_width;
    job->tile_height                = server->tile_height;
    job->tiles_x                    = server->tiles_x;
    job->tiles_y                    = server->tiles_y;
    job->total_tiles                = server->total_tiles;
    job->top_region_id              = top_region_id;
    job->input_sequence             = input_sequence;
    job->remaining_byte_budget      = remaining_byte_budget;
    job->framebuffer_generation     = server->framebuffer_generation;
    job->udp_payload_target =
        wd_tile_normalize_udp_payload_target(server->net.udp_payload_target, WD_UDP_PAYLOAD_TARGET, WD_UDP_TILE_PAYLOAD_MAX);
    job->compression_benchmark_mode = server->tile_compression_benchmark_mode;
    job->result                     = result;
    job->result_capacity            = result_capacity;
    return wd_stream_capture_job_snapshot_locked(job, server, source);
}

static bool wd_stream_encode_result_stale_locked(const struct wd_server* server, const struct wd_parallel_encode_result* result) {
    if (!server || !result || result->framebuffer_generation != server->framebuffer_generation)
    {
        return true;
    }

    const struct wd_net_state* net = &server->net;
    for (uint16_t i = 0; i < result->candidate.covered_base_count; ++i)
    {
        const uint16_t covered_id = result->candidate.covered_base_ids[i];
        if (covered_id >= server->total_tiles)
        {
            return true;
        }
        if (net->dirty_epochs && net->dirty_epochs[covered_id] != result->covered_dirty_epochs[i])
        {
            return true;
        }
    }
    return false;
}

static uint64_t wd_stream_next_generation_for_result_locked(const struct wd_server*                 server,
                                                            const struct wd_parallel_encode_result* result) {
    uint64_t next_generation = 1;
    if (!server || !result)
    {
        return next_generation;
    }

    const struct wd_net_state* net = &server->net;
    for (uint16_t i = 0; i < result->candidate.covered_base_count; ++i)
    {
        const uint16_t covered_id = result->candidate.covered_base_ids[i];
        if (covered_id < server->total_tiles && net->tiles[covered_id].generation >= next_generation)
        {
            next_generation = net->tiles[covered_id].generation + 1;
        }
    }
    return next_generation;
}

static void wd_stream_requeue_dirty_top_region_locked(struct wd_server* server, uint16_t top_region_id) {
    if (!server || !wd_stream_top_region_still_dirty_locked(server, top_region_id))
    {
        return;
    }

    uint16_t ids[WD_WIRE_TILE_MAX_BASE_TILES];
    uint16_t count = 0;
    if (wd_stream_collect_wire_tile_base_ids(server, top_region_id, WD_WIRE_TILE_MAX_WIDTH, WD_WIRE_TILE_MAX_HEIGHT, ids, &count,
                                             (uint16_t)(sizeof(ids) / sizeof(ids[0]))) &&
        count > 0)
    {
        wd_stream_mark_dirty_top_region_locked(server, ids[0]);
    }
}

static void wd_stream_free_encode_result_payload(struct wd_parallel_encode_result* result) {
    if (!result)
    {
        return;
    }
    wd_buffer_release(result->payload);
    result->payload = NULL;
}

static void wd_stream_release_batch_payloads(struct wd_parallel_encode_job* jobs, uint16_t job_count) {
    for (uint16_t i = 0; i < job_count; ++i)
    {
        for (uint16_t j = 0; j < jobs[i].result_count; ++j)
        {
            wd_stream_free_encode_result_payload(&jobs[i].result[j]);
        }
    }
}

static void wd_stream_note_encode_job_stats_locked(struct wd_net_state* net, const struct wd_parallel_encode_job* job) {
    if (!net || !job)
    {
        return;
    }

    const uint64_t worker_encode_ns = job->result ? job->result[0].worker_encode_ns : 0;
    net->stats.encode_worker_ns += worker_encode_ns;
    net->stats.tile_encode_ns += worker_encode_ns;
    net->stats.compression_attempts += job->compression_attempts;
    net->stats.compression_wins += job->compression_wins;
    net->stats.compression_entropy_skips += job->compression_entropy_skips;
    net->stats.compression_adaptive_skips += job->compression_adaptive_skips;
    net->stats.compression_nonwins += job->compression_nonwins;
    net->stats.compression_forced_choices += job->compression_forced_choices;
    net->stats.compression_ns += job->compression_ns;
    net->stats.compression_saved_wire_bytes += job->compression_saved_wire_bytes;
    for (unsigned i = 0; i < WD_SUPPORTED_TILE_SIZE_COUNT; ++i)
        net->stats.tile_attempts[i] += job->tile_attempts[i];
    net->stats.tile_payload_splits += job->tile_payload_splits;
}

static bool wd_stream_begin_encode_batch_locked(struct wd_server* server, struct wd_parallel_encode_batch* batch) {
    if (!server || !batch)
    {
        return false;
    }

    struct wd_net_state* net            = &server->net;
    uint16_t             worker_threads = 0;
    const uint64_t       wait_start_ns  = wd_now_ns();
    net->encoder_batch_active           = true;
    pthread_mutex_unlock(&net->lock);
    const bool started = wd_stream_encoder_pool_start(server, batch, &worker_threads);
    pthread_mutex_lock(&net->lock);
    net->stats.encode_wait_ns += wd_now_ns() - wait_start_ns;
    if (!started)
    {
        net->encoder_batch_active = false;
        pthread_cond_broadcast(&net->encoder_idle_cond);
        return false;
    }

    net->stats.encode_batches++;
    if (batch->job_count > net->stats.encode_batch_jobs_peak)
    {
        net->stats.encode_batch_jobs_peak = batch->job_count;
    }
    net->stats.encode_worker_threads += worker_threads;
    net->stats.encode_thread_wakeups += batch->job_count < worker_threads ? batch->job_count : worker_threads;
    return true;
}

static bool wd_stream_next_encode_completion_locked(struct wd_server* server, struct wd_parallel_encode_batch* batch,
                                                    uint16_t* out_job_index) {
    if (!server || !batch || !out_job_index)
    {
        return false;
    }

    struct wd_net_state* net = &server->net;
    if (batch->ready_index < batch->ready_count)
    {
        *out_job_index = batch->ready[batch->ready_index++];
    }
    else
    {
        const uint64_t wait_start_ns = wd_now_ns();
        pthread_mutex_unlock(&net->lock);
        const bool completed = wd_stream_encoder_pool_wait_completion(server, batch, out_job_index);
        wd_trace_span(WD_TRACE_COMPLETION, wait_start_ns, wd_now_ns());
        pthread_mutex_lock(&net->lock);
        net->stats.encode_wait_ns += wd_now_ns() - wait_start_ns;
        if (!completed)
            return false;
    }
    if (*out_job_index < batch->job_count)
    {
        wd_stream_note_encode_job_stats_locked(net, &batch->jobs[*out_job_index]);
        return true;
    }
    return false;
}

static void wd_stream_end_encode_batch_locked(struct wd_server* server, struct wd_parallel_encode_batch* batch) {
    if (!server || !batch)
    {
        return;
    }

    struct wd_net_state* net = &server->net;
    pthread_mutex_unlock(&net->lock);
    wd_stream_encoder_pool_finish(server, batch);
    pthread_mutex_lock(&net->lock);
    const struct wd_encoder_pool* pool = net->encoder_pool;
    const struct wd_encode_dispatch* dispatch = &pool->dispatch;
    net->stats.encode_completion_depth_samples += batch->job_count;
    net->stats.encode_completion_depth_sum += dispatch->depth_sum;
    if (dispatch->depth_peak > net->stats.encode_completion_depth_peak)
    {
        net->stats.encode_completion_depth_peak = dispatch->depth_peak;
    }
    net->encoder_batch_active = false;
    pthread_cond_broadcast(&net->encoder_idle_cond);
}

/* A single submitted tile can satisfy queued repairs for its neighbors.
 * Preserve requests for generations newer than the payload we submitted. */
static bool wd_stream_retire_covered_repair_locked(struct wd_server* server, uint16_t tile_id, uint64_t generation) {
    if (!server || tile_id >= server->total_tiles)
    {
        return false;
    }

    struct wd_net_state* net = &server->net;
    if (!net->retransmit_queued || !net->retransmit_queued[tile_id] ||
        (net->retransmit_requested_generation && net->retransmit_requested_generation[tile_id] > generation))
    {
        return false;
    }

    net->retransmit_queued[tile_id] = false;
    if (net->retransmit_requested_generation)
    {
        net->retransmit_requested_generation[tile_id] = 0;
    }
    if (net->retransmit_queue_enqueued_ns)
    {
        wd_stream_note_queue_age_locked(net->retransmit_queue_enqueued_ns[tile_id], &net->stats.retx_queue_age_samples,
                                        &net->stats.retx_queue_age_sum_ns);
        net->retransmit_queue_enqueued_ns[tile_id] = 0;
    }
    return true;
}

static bool wd_stream_tile_batch_current_locked(const struct wd_net_state* net, uint64_t epoch) {
    return wd_tile_batch_can_commit(epoch, net->content_epoch, wd_stream_mode_video_owns_display(net->stream_policy.stream_mode));
}

static void wd_stream_send_retransmits_locked(struct wd_server* server, uint64_t epoch) {
    if (!server)
    {
        return;
    }

    struct wd_net_state* net = &server->net;
    if (net->retransmit_queue_count == 0 || !net->retransmit_queued || !server->frames.live.pixels)
    {
        return;
    }

    while (net->retransmit_queue_count > 0 && wd_stream_tile_batch_current_locked(net, epoch))
    {
        uint64_t token_budget = wd_stream_tile_byte_budget_locked(net, true);
        if (token_budget == 0)
        {
            break;
        }

        const uint16_t              workspace_batch_capacity = wd_stream_encode_batch_capacity(server, net->retransmit_queue_count, 0);
        struct wd_encode_workspace* workspace = wd_stream_encode_workspace_ensure(server, server->total_tiles, workspace_batch_capacity);
        if (!workspace)
        {
            break;
        }
        uint16_t* regions = workspace->regions;

        uint16_t region_count = 0;
        for (uint16_t i = 0; i < net->retransmit_queue_count; ++i)
        {
            const uint16_t tile_id = net->retransmit_queue[i];
            if (tile_id >= server->total_tiles || !net->retransmit_queued[tile_id])
            {
                continue;
            }
            if (net->dirty_queued && net->dirty_queued[tile_id])
            {
                net->retransmit_queued[tile_id] = false;
                if (net->retransmit_queue_enqueued_ns)
                {
                    net->retransmit_queue_enqueued_ns[tile_id] = 0;
                }
                if (net->retransmit_requested_generation)
                {
                    net->retransmit_requested_generation[tile_id] = 0;
                }
                net->stats.retx_tiles_superseded_by_fresh++;
                continue;
            }

            const uint64_t requested_generation = net->retransmit_requested_generation ? net->retransmit_requested_generation[tile_id] : 0;
            if (requested_generation != 0 && net->tiles[tile_id].generation < requested_generation)
            {
                /* The request references a generation that has not reached this
                 * tile state yet. Keep it queued so a later fresh update can
                 * either satisfy it or supersede it instead of dropping the
                 * client's repair request. */
                continue;
            }

            uint16_t region_id = 0;
            if (!wd_stream_top_region_for_base_tile(server, tile_id, &region_id))
            {
                continue;
            }
            if (!wd_stream_region_list_contains(regions, region_count, region_id))
            {
                regions[region_count++] = region_id;
            }
        }

        wd_stream_compact_retransmit_queue_locked(server);
        if (region_count == 0)
        {
            break;
        }

        const uint64_t retx_input_sequence = 0;

        uint16_t batch_capacity = wd_stream_encode_batch_capacity(server, region_count, 0);
        if (batch_capacity == 0)
        {
            break;
        }

        struct wd_parallel_encode_job*    jobs    = workspace->jobs;
        struct wd_parallel_encode_result* results = workspace->results;

        uint16_t job_count = 0;
        for (uint16_t i = 0; i < region_count && job_count < batch_capacity; ++i)
        {
            if (wd_stream_init_encode_job_locked(
                    &jobs[job_count], server, regions[i], retx_input_sequence, token_budget, WD_ENCODE_SELECTION_RETRANSMIT,
                    &results[(size_t)job_count * WD_STREAM_ENCODER_MAX_RESULTS_PER_JOB], (uint16_t)WD_STREAM_ENCODER_MAX_RESULTS_PER_JOB))
            {
                job_count++;
            }
        }

        if (job_count == 0)
        {
            break;
        }

        struct wd_parallel_encode_batch batch;
        memset(&batch, 0, sizeof(batch));
        batch.jobs      = jobs;
        batch.job_count = job_count;

        const bool started = wd_stream_begin_encode_batch_locked(server, &batch);

        bool     stop_sending        = !started;
        uint16_t completed_job_index = 0;
        while (started && wd_stream_next_encode_completion_locked(server, &batch, &completed_job_index))
        {
            struct wd_parallel_encode_job* completed_job = &jobs[completed_job_index];
            if (stop_sending || !wd_stream_tile_batch_current_locked(net, epoch))
            {
                continue;
            }

            const uint16_t result_count = completed_job->result_count != 0 ? completed_job->result_count : 1;
            for (uint16_t local_result = 0; local_result < result_count; ++local_result)
            {
                struct wd_parallel_encode_result* result = &completed_job->result[local_result];
                if (!result->valid)
                {
                    if (result->budget_blocked)
                    {
                        stop_sending = true;
                    }
                    break;
                }

                if (wd_stream_encode_result_stale_locked(server, result))
                {
                    net->stats.encode_jobs_stale++;
                    wd_stream_free_encode_result_payload(result);
                    continue;
                }

                const uint64_t send_now              = wd_now_ns();
                uint64_t       current_budget        = wd_stream_tile_byte_budget_locked(net, true);
                if (!wd_stream_result_fits_locked(server, result, current_budget, retx_input_sequence))
                {
                    wd_stream_free_encode_result_payload(result);
                    stop_sending = true;
                    break;
                }

                const uint64_t next_generation = wd_stream_next_generation_for_result_locked(server, result);

                struct wd_udp_tile_send_result send_result;
                if (!wd_stream_send_tile_payload_sized_locked(
                        server, result->candidate.tile_id, result->candidate.width, result->candidate.height, next_generation,
                        retx_input_sequence, 0, &result->payload, result->payload_size, result->candidate.compressed_payload, &send_result))
                {
                    wd_stream_free_encode_result_payload(result);
                    continue;
                }

                if (!send_result.all_packets_sent)
                {
                    if (send_result.any_packet_sent)
                    {
                        wd_stream_consume_tile_bytes_locked(net, true, send_result.bytes_sent);
                    }
                    wd_stream_free_encode_result_payload(result);
                    stop_sending = true;
                    break;
                }

                wd_stream_note_tile_choice_locked(net, result->candidate.compressed_size, result->candidate.uncompressed_size,
                                                  net->udp_payload_target, retx_input_sequence, result->candidate.compressed_payload,
                                                  result->candidate.width, result->candidate.height, result->candidate.covered_base_count);

                for (uint16_t i = 0; i < result->candidate.covered_base_count; ++i)
                {
                    const uint16_t covered_id = result->candidate.covered_base_ids[i];
                    if (covered_id >= server->total_tiles)
                    {
                        continue;
                    }
                    (void)wd_stream_update_base_tile_metadata_locked(server, covered_id, next_generation, send_now, retx_input_sequence);
                    (void)wd_stream_retire_covered_repair_locked(server, covered_id, next_generation);
                    if (net->dirty_epochs && net->dirty_epochs[covered_id] == result->covered_dirty_epochs[i])
                    {
                        wd_dirty_queue_note_cleared_locked(net, covered_id, server->total_tiles);
                        wd_stream_maybe_clear_dirty_top_region_for_base_locked(server, covered_id);
                    }
                    wd_stream_mark_summary_dirty_locked(server, covered_id);
                }

                net->stats.udp_retx_tiles_sent++;
                net->stats.udp_retx_bytes_sent += send_result.bytes_sent;
                wd_stream_consume_tile_bytes_locked(net, true, send_result.bytes_sent);
                wd_stream_free_encode_result_payload(result);

                if (send_result.send_blocked)
                {
                    stop_sending = true;
                    break;
                }
            }
        }
        if (started)
        {
            wd_stream_end_encode_batch_locked(server, &batch);
        }

        wd_stream_release_batch_payloads(jobs, job_count);
        wd_stream_compact_retransmit_queue_locked(server);
        if (net->udp_tx)
        {
            (void)wd_async_udp_sender_flush(net->udp_tx);
        }

        if (stop_sending)
        {
            break;
        }
    }
}

static bool wd_stream_send_tiles(struct wd_server* server, bool detect_new_damage, const struct wd_stream_damage_view* damage,
                                 const struct wd_stream_frame_analysis* analysis, struct wd_stream_video_snapshot* video_snapshot) {
    struct wd_net_state* net = &server->net;

    if (!server->frames.live.pixels)
    {
        return false;
    }

    const uint64_t now = wd_now_ns();

    pthread_mutex_lock(&net->lock);

    if (!net->client_connected)
    {
        pthread_mutex_unlock(&net->lock);
        return true;
    }

    if (net->config_update_pending)
    {
        pthread_mutex_unlock(&net->lock);
        return true;
    }

    /* Video may have ceded ownership after the frame worker deliberately
     * skipped its shadow diff. Never publish an empty/stale tile analysis. */
    if (detect_new_damage && analysis && !analysis->changed_tiles && !wd_stream_mode_video_owns_display(net->stream_policy.stream_mode))
    {
        wd_server_request_full_refresh(server);
        pthread_mutex_unlock(&net->lock);
        return true;
    }

    bool recovery_refresh_started_this_pass = false;
    if (net->stream_policy.tile_refresh_pending ||
        (net->stream_policy.stream_mode == WD_STREAM_MODE_TILE_RECOVERY && !net->stream_policy.tile_recovery_refresh_started))
    {
        if (detect_new_damage && (!analysis || !analysis->full_refresh))
        {
            /* The controller may request recovery after this frame was
             * analyzed. Do not consume that transition with a partial diff;
             * request one compositor-owned full-refresh frame instead. */
            wd_server_request_full_refresh(server);
            pthread_mutex_unlock(&net->lock);
            return true;
        }
        if (!detect_new_damage)
        {
            /* A service-only pass has no captured scene snapshot to turn into
             * the required full refresh. Keep the transition pending and ask
             * the compositor for a frame; only that frame may start recovery. */
            wd_server_request_full_refresh(server);
            pthread_mutex_unlock(&net->lock);
            return true;
        }

        const bool recovering_from_video = net->stream_policy.stream_mode == WD_STREAM_MODE_TILE_RECOVERY;
        const bool bootstrap_refresh = net->stream_policy.video_bootstrap_pending && !net->stream_policy.video_bootstrap_refresh_started;
        if (recovering_from_video && wd_net_video_ready(net) && net->video_tx)
        {
            (void)wd_stream_queue_video_control_frame_locked(server, WD_VIDEO_FRAME_END_OF_STREAM);
        }
        wd_stream_collapse_tile_queues_for_video_locked(server);
        wd_stream_invalidate_all_tiles_locked(server);
        /* The frame analysis was prepared before entering the network
         * critical section and already forced every base tile through the
         * stable framebuffer diff for this recovery frame. */
        net->stream_policy.tile_refresh_pending          = false;
        net->stream_policy.tile_recovery_refresh_started = recovering_from_video;
        net->stream_policy.tile_recovery_refresh_sent    = false;
        net->stream_policy.tile_recovery_wait_seconds    = 0;
        if (recovering_from_video)
        {
            net->stream_policy.tile_recovery_content_epoch          = net->content_epoch;
            net->stream_policy.tile_recovery_framebuffer_generation = server->framebuffer_generation;
            net->stream_policy.tile_recovery_live_damage_deferred   = false;
            recovery_refresh_started_this_pass                      = true;
        }
        if (bootstrap_refresh)
        {
            net->stream_policy.video_bootstrap_refresh_started = true;
            net->stream_policy.video_bootstrap_refresh_sent    = false;
            net->stream_policy.video_bootstrap_wait_seconds    = 0;
            net->stream_policy.video_bootstrap_content_epoch   = net->content_epoch;
        }
        WD_LOG_INFO("stream mode ownership: owner=tiles refresh=%s epoch=%llu video_eos=%s "
                    "framebuffer_generation=%llu planned_resume=%s resume_from=%s",
                    recovering_from_video ? "recovery" : (bootstrap_refresh ? "bootstrap" : "full"), (unsigned long long)net->content_epoch,
                    recovering_from_video ? "sent" : "no",
                    (unsigned long long)(recovering_from_video ? net->stream_policy.tile_recovery_framebuffer_generation
                                                               : server->framebuffer_generation),
                    net->stream_policy.planned_recovery_resume_video ? "yes" : "no",
                    wd_stream_mode_name((enum wd_stream_mode)net->stream_policy.planned_recovery_source_mode));
    }

    if (wd_stream_mode_video_owns_display(net->stream_policy.stream_mode))
    {
        if (!detect_new_damage)
        {
            pthread_mutex_unlock(&net->lock);
            return true;
        }

        /* Video owns the display, so do not turn compositor damage into dirty
         * tile generations or regions that will immediately be discarded.
         * Forced video does not need tile coverage samples at all. Adaptive
         * video keeps only the cheap metadata count used by its exit policy. */
        if (net->stream_policy.video_mode != WD_VIDEO_MODE_FORCE)
        {
            const uint16_t dirty_frame_tiles = wd_stream_take_video_damage_sample_locked(server, damage);
            wd_stream_note_mode_frame_locked(net, dirty_frame_tiles, 0, server->total_tiles, false, false);
        }

        net->stats.video_tile_detection_skipped++;
        (void)wd_stream_try_publish_video_snapshot_locked(server, now, video_snapshot);

        /* Queues should normally already be empty after video ownership was
         * established. Only pay the memset cost if transition-era work remains. */
        if (wd_stream_has_queued_tile_work_locked(server))
        {
            wd_stream_collapse_tile_queues_for_video_locked(server);
        }

        pthread_mutex_unlock(&net->lock);
        return true;
    }

    /*
     * Normal tile-owner send pass. New/reconnected clients are handled through
     * the same dirty-tile pipeline by invalidating tile state and marking the
     * scene dirty. Avoid a separate full-frame catch-up path, because it
     * competes with current dirty tiles and explicit retransmits for the same
     * byte budget.
     */
    uint16_t       dirty_frame_tiles                   = 0;
    const uint16_t pending_tiles_at_frame_start        = net->dirty_queue_count;
    // A controller tick can rotate the counters while a batch runs unlocked.
    bool       budget_pressure_this_frame = false;
    const bool full_refresh_this_frame    = analysis && analysis->full_refresh;

    bool process_new_damage = detect_new_damage;
    if (process_new_damage && net->stream_policy.stream_mode == WD_STREAM_MODE_TILE_RECOVERY &&
        net->stream_policy.tile_recovery_refresh_started && !recovery_refresh_started_this_pass)
    {
        /* The recovery snapshot is a generation barrier, not an open-ended
         * tile session. Coalesce later compositor damage while its tiles
         * drain; either the selected video stream supersedes it or a follow-up
         * tile refresh is requested if video is no longer available. */
        process_new_damage                                    = false;
        net->stream_policy.tile_recovery_live_damage_deferred = true;
    }

    if (process_new_damage)
    {
        const uint64_t dirty_detect_start_ns = wd_now_ns();
        dirty_frame_tiles                    = wd_stream_apply_frame_analysis_locked(server, analysis);
        net->stats.dirty_detect_ns += wd_now_ns() - dirty_detect_start_ns;
        (void)wd_stream_try_publish_video_snapshot_locked(server, now, video_snapshot);
    }

    /* A first video keyframe can commit while either tile batch waits for
     * a worker. Drain and free late completions without stamping them with
     * the new video epoch, even if the UDP path beats the keyframe to TCP. */
    const uint64_t epoch = net->content_epoch;
    const bool client_loss = wd_stream_client_reporting_tile_loss_locked(&net->stream_policy, &net->stats);
    if (client_loss && net->retransmit_queue_count > 0)
    {
        wd_stream_send_retransmits_locked(server, epoch);
    }

    while (net->dirty_region_count > 0 && wd_stream_tile_batch_current_locked(net, epoch))
    {
        const uint64_t remaining_byte_budget = wd_stream_tile_byte_budget_locked(net, false);
        const uint64_t tile_input_sequence   = wd_input_correlation_select(net->input_since_last_fresh_tile, net->last_input_sequence,
                                                                           net->input_correlation_inflight_sequence);
        const uint64_t tile_input_inject_ns =
            tile_input_sequence != 0 && tile_input_sequence == net->last_input_sequence ? net->last_input_inject_ns : 0;
        /* Only require enough tokens for the smallest guaranteed-progress
         * fallback. The encoder may produce a highly compressed 128x64 tile;
         * gating on the 32 KiB uncompressed maximum needlessly delays terminal
         * and desktop updates while tokens accumulate. */
        const uint32_t base_uncompressed_bytes = (uint32_t)server->tile_width * (uint32_t)server->tile_height * WD_BYTES_PER_PIXEL;
        const uint32_t minimum_wire_bytes =
            wd_stream_tile_wire_bytes_for_payload(base_uncompressed_bytes, net->udp_payload_target, tile_input_sequence, false);
        if (minimum_wire_bytes == 0 || minimum_wire_bytes > remaining_byte_budget)
        {
            budget_pressure_this_frame = true;
            net->stats.dirty_budget_blocked++;
            if (process_new_damage && full_refresh_this_frame)
                net->stats.dirty_budget_blocked_full_refresh++;
            break;
        }

        uint16_t batch_capacity = wd_stream_encode_batch_capacity(server, net->dirty_region_count, remaining_byte_budget);
        if (batch_capacity == 0)
        {
            break;
        }

        struct wd_encode_workspace* workspace = wd_stream_encode_workspace_ensure(server, server->total_tiles, batch_capacity);
        if (!workspace)
        {
            break;
        }
        struct wd_parallel_encode_job*    jobs    = workspace->jobs;
        struct wd_parallel_encode_result* results = workspace->results;


        uint16_t job_count = 0;
        while (job_count < batch_capacity && net->dirty_region_count > 0)
        {
            const uint64_t select_start_ns = wd_now_ns();
            uint16_t top_id = 0;
            if (!net->dirty_region_scheduler ||
                !wd_dirty_region_scheduler_take(net->dirty_region_scheduler, net->dirty_region_cursor, select_start_ns, &top_id))
            {
                break;
            }
            wd_stream_sync_dirty_region_count_locked(server);
            if (!wd_stream_top_region_still_dirty_locked(server, top_id))
            {
                wd_stream_remove_dirty_top_region_locked(server, top_id);
                net->stats.dirty_region_select_ns += wd_now_ns() - select_start_ns;
                continue;
            }
            net->dirty_region_cursor = top_id;
            net->stats.dirty_region_select_ns += wd_now_ns() - select_start_ns;

            /* Any worker may finish first. Budget the input header for each job. */
            const uint64_t job_input_sequence = tile_input_sequence;
            if (wd_stream_init_encode_job_locked(
                    &jobs[job_count], server, top_id, job_input_sequence, remaining_byte_budget, WD_ENCODE_SELECTION_FRESH,
                    &results[(size_t)job_count * WD_STREAM_ENCODER_MAX_RESULTS_PER_JOB], (uint16_t)WD_STREAM_ENCODER_MAX_RESULTS_PER_JOB))
            {
                job_count++;
            }
        }

        if (job_count == 0)
        {
            break;
        }

        net->stats.encode_jobs_submitted += job_count;

        struct wd_parallel_encode_batch batch;
        memset(&batch, 0, sizeof(batch));
        batch.jobs      = jobs;
        batch.job_count = job_count;

        const bool started = wd_stream_begin_encode_batch_locked(server, &batch);
        if (!started)
        {
            for (uint16_t ri = 0; ri < job_count; ++ri)
            {
                wd_stream_requeue_dirty_top_region_locked(server, jobs[ri].top_region_id);
            }
            wd_stream_release_batch_payloads(jobs, job_count);
            break;
        }

        bool     stop_sending            = false;
        uint64_t pending_input_sequence  = tile_input_sequence;
        uint64_t pending_input_inject_ns = tile_input_inject_ns;
        uint16_t completed_job_index     = 0;
        while (wd_stream_next_encode_completion_locked(server, &batch, &completed_job_index))
        {
            struct wd_parallel_encode_job* completed_job = &jobs[completed_job_index];
            if (stop_sending || !wd_stream_tile_batch_current_locked(net, epoch))
            {
                continue;
            }

            const uint16_t result_count = completed_job->result_count != 0 ? completed_job->result_count : 1;
            for (uint16_t local_result = 0; local_result < result_count; ++local_result)
            {
                struct wd_parallel_encode_result* result = &completed_job->result[local_result];
                if (!result->valid)
                {
                    if (result->budget_blocked && net->dirty_region_count > 0)
                    {
                        budget_pressure_this_frame = true;
                        net->stats.dirty_budget_blocked++;
                        if (process_new_damage && full_refresh_this_frame)
                            net->stats.dirty_budget_blocked_full_refresh++;
                        stop_sending = true;
                    }
                    wd_stream_requeue_dirty_top_region_locked(server, result->top_region_id);
                    wd_stream_free_encode_result_payload(result);
                    break;
                }

                if (wd_stream_encode_result_stale_locked(server, result))
                {
                    net->stats.encode_jobs_stale++;
                    wd_stream_requeue_dirty_top_region_locked(server, result->top_region_id);
                    wd_stream_free_encode_result_payload(result);
                    continue;
                }

                const uint64_t send_now              = wd_now_ns();
                const uint64_t send_input_sequence   = pending_input_sequence;
                const uint64_t send_input_inject_ns  = pending_input_inject_ns;
                const uint64_t current_budget        = wd_stream_tile_byte_budget_locked(net, false);
                if (!wd_stream_result_fits_locked(server, result, current_budget, send_input_sequence))
                {
                    budget_pressure_this_frame = true;
                    net->stats.dirty_budget_blocked++;
                    if (process_new_damage && full_refresh_this_frame)
                        net->stats.dirty_budget_blocked_full_refresh++;
                    wd_stream_requeue_dirty_top_region_locked(server, result->top_region_id);
                    wd_stream_free_encode_result_payload(result);
                    stop_sending = true;
                    break;
                }

                const uint64_t next_generation = wd_stream_next_generation_for_result_locked(server, result);

                struct wd_udp_tile_send_result send_result;
                if (!wd_stream_send_tile_payload_sized_locked(server, result->candidate.tile_id, result->candidate.width,
                                                              result->candidate.height, next_generation, send_input_sequence,
                                                              send_input_inject_ns, &result->payload, result->payload_size,
                                                              result->candidate.compressed_payload, &send_result))
                {
                    wd_stream_requeue_dirty_top_region_locked(server, result->top_region_id);
                    wd_stream_free_encode_result_payload(result);
                    continue;
                }

                if (!send_result.all_packets_sent)
                {
                    if (send_result.any_packet_sent)
                    {
                        wd_stream_consume_tile_bytes_locked(net, false, send_result.bytes_sent);
                    }
                    wd_stream_requeue_dirty_top_region_locked(server, result->top_region_id);
                    wd_stream_free_encode_result_payload(result);
                    stop_sending = true;
                    break;
                }

                if (send_input_sequence != 0)
                {
                    pending_input_sequence  = 0;
                    pending_input_inject_ns = 0;
                }

                wd_stream_note_tile_choice_locked(net, result->candidate.compressed_size, result->candidate.uncompressed_size,
                                                  net->udp_payload_target, send_input_sequence, result->candidate.compressed_payload,
                                                  result->candidate.width, result->candidate.height, result->candidate.covered_base_count);

                for (uint16_t i = 0; i < result->candidate.covered_base_count; ++i)
                {
                    const uint16_t covered_id = result->candidate.covered_base_ids[i];
                    if (covered_id >= server->total_tiles)
                    {
                        continue;
                    }
                    (void)wd_stream_update_base_tile_metadata_locked(server, covered_id, next_generation, send_now, send_input_sequence);
                    if (wd_stream_retire_covered_repair_locked(server, covered_id, next_generation))
                        net->stats.retx_tiles_superseded_by_fresh++;
                    if (!net->dirty_epochs || net->dirty_epochs[covered_id] == result->covered_dirty_epochs[i])
                    {
                        wd_dirty_queue_note_cleared_locked(net, covered_id, server->total_tiles);
                    }
                    wd_stream_mark_summary_dirty_locked(server, covered_id);
                }

                net->stats.dirty_tiles++;
                net->stats.udp_fresh_tiles_sent++;
                net->stats.udp_fresh_bytes_sent += send_result.bytes_sent;
                net->stats.encode_jobs_completed++;
                wd_stream_consume_tile_bytes_locked(net, false, send_result.bytes_sent);
                wd_stream_free_encode_result_payload(result);

                if (send_result.send_blocked)
                {
                    stop_sending = true;
                    break;
                }
            }
        }
        wd_stream_end_encode_batch_locked(server, &batch);

        for (uint16_t ri = 0; ri < job_count; ++ri)
        {
            // Every split belongs to this one top region. Reconcile it once
            // after all its results, including stale and budget-limited jobs.
            const uint16_t top_id = jobs[ri].top_region_id;
            if (wd_stream_top_region_still_dirty_locked(server, top_id))
                wd_stream_requeue_dirty_top_region_locked(server, top_id);
            else
                wd_stream_remove_dirty_top_region_locked(server, top_id);
        }

        wd_stream_release_batch_payloads(jobs, job_count);
        if (net->udp_tx)
        {
            (void)wd_async_udp_sender_flush(net->udp_tx);
        }

        if (stop_sending)
        {
            break;
        }
    }

    if (!wd_stream_mode_video_owns_display(net->stream_policy.stream_mode))
    {
        wd_stream_send_retransmits_locked(server, epoch);
    }
    if (net->udp_tx)
    {
        (void)wd_async_udp_sender_flush(net->udp_tx);
    }

    if (process_new_damage)
    {
        wd_stream_note_mode_frame_locked(net, dirty_frame_tiles, pending_tiles_at_frame_start, server->total_tiles,
                                         budget_pressure_this_frame, full_refresh_this_frame);
    }

    const enum wd_tile_recovery_generation_action recovery_generation_action =
        net->stream_policy.stream_mode == WD_STREAM_MODE_TILE_RECOVERY
            ? wd_tile_recovery_generation_decide(net->stream_policy.tile_recovery_refresh_started,
                                                 net->stream_policy.tile_recovery_refresh_sent,
                                                 net->stream_policy.tile_recovery_framebuffer_generation, server->framebuffer_generation,
                                                 !wd_stream_has_queued_framebuffer_work_locked(server))
            : WD_TILE_RECOVERY_GENERATION_WAIT;
    if (recovery_generation_action == WD_TILE_RECOVERY_GENERATION_STALE)
    {
        const uint64_t stale_recovery_generation                = net->stream_policy.tile_recovery_framebuffer_generation;
        net->stream_policy.tile_refresh_pending                 = true;
        net->stream_policy.tile_recovery_refresh_started        = false;
        net->stream_policy.tile_recovery_refresh_sent           = false;
        net->stream_policy.tile_recovery_wait_seconds           = 0;
        net->stream_policy.tile_recovery_content_epoch          = 0;
        net->stream_policy.tile_recovery_framebuffer_generation = 0;
        wd_server_request_full_refresh(server);
        WD_LOG_DEBUG("discarded stale tile recovery generation: recovery=%llu current=%llu; "
                     "requesting current framebuffer refresh",
                     (unsigned long long)stale_recovery_generation, (unsigned long long)server->framebuffer_generation);
    }
    else if (recovery_generation_action == WD_TILE_RECOVERY_GENERATION_TRANSMITTED)
    {
        net->stream_policy.tile_recovery_refresh_sent = true;
        net->stream_policy.tile_recovery_wait_seconds = 0;
        WD_LOG_INFO("tile recovery refresh transmitted; waiting for client presentation epoch=%llu "
                    "framebuffer_generation=%llu planned_resume=%s",
                    (unsigned long long)net->stream_policy.tile_recovery_content_epoch,
                    (unsigned long long)net->stream_policy.tile_recovery_framebuffer_generation,
                    net->stream_policy.planned_recovery_resume_video ? "yes" : "no");
    }
    if (net->stream_policy.video_bootstrap_pending && net->stream_policy.video_bootstrap_refresh_started &&
        !net->stream_policy.video_bootstrap_refresh_sent && !wd_stream_has_queued_framebuffer_work_locked(server))
    {
        net->stream_policy.video_bootstrap_refresh_sent = true;
        net->stream_policy.video_bootstrap_wait_seconds = 0;
        WD_LOG_INFO("bootstrap refresh transmitted; waiting for client presentation epoch=%llu",
                    (unsigned long long)net->stream_policy.video_bootstrap_content_epoch);
    }

    pthread_mutex_unlock(&net->lock);

    return true;
}

bool wd_stream_process_frame(struct wd_server* server, const struct wd_stream_damage_view* damage,
                             const struct wd_stream_frame_analysis* analysis, struct wd_stream_video_snapshot* video_snapshot) {
    return wd_stream_send_tiles(server, true, damage, analysis, video_snapshot);
}

bool wd_stream_process_queued_work(struct wd_server* server) {
    return wd_stream_send_tiles(server, false, NULL, NULL, NULL);
}

struct wd_summary_completion_entry {
    uint16_t tile_id;
    uint64_t tile_generation;
};

struct wd_summary_completion {
    struct wd_server*                  server;
    bool                               full_summary;
    bool                               async_pending;
    uint64_t                           input_sequence;
    uint64_t                           server_timestamp_ns;
    uint64_t                           input_inject_ns;
    uint64_t                           summary_epoch;
    struct wd_stream_epoch_identity    epoch;
    uint64_t                           budget_bytes;
    uint16_t                           entry_count;
    struct wd_summary_completion_entry entries[];
};

static void wd_stream_rebuild_summary_dirty_queue_locked(struct wd_server* server, uint16_t served) {
    struct wd_net_state* net = &server->net;
    if (!net->summary_dirty_tiles || !net->summary_dirty_queue)
    {
        net->summary_dirty_count = 0;
        return;
    }

    // Preserve unsent work ahead of cells whose generation changed in flight.
    uint16_t count = 0;
    uint16_t retry[WD_GENERATION_BATCH];
    uint16_t retry_count = 0;
    for (uint16_t i = 0; i < net->summary_dirty_count; ++i)
    {
        uint16_t id = net->summary_dirty_queue[i];
        if (!net->summary_dirty_tiles[id])
            continue;
        if (i < served)
            retry[retry_count++] = id;
        else
            net->summary_dirty_queue[count++] = id;
    }
    memcpy(net->summary_dirty_queue + count, retry, retry_count * sizeof(*retry));
    count += retry_count;
    net->summary_dirty_count = count;
}

static void wd_stream_summary_completion(void* user_data, bool success) {
    struct wd_summary_completion* completion = user_data;
    if (!completion)
    {
        return;
    }

    if (completion->server)
    {
        struct wd_server*                     server  = completion->server;
        struct wd_net_state*                  net     = &server->net;
        const struct wd_stream_epoch_identity current = {
            .connection_epoch       = net->connection_epoch,
            .config_epoch           = net->config_epoch,
            .content_epoch          = net->content_epoch,
            .framebuffer_generation = server->framebuffer_generation,
        };
        const bool same_epoch = wd_stream_epoch_identity_equal(&completion->epoch, &current);

        /* Outstanding send accounting belongs to this sender, across sessions.
         * Session budgets, dirty tiles, and input telemetry do not. */
        if (completion->async_pending && net->summary_async_pending_count > 0)
        {
            net->summary_async_pending_count--;
            if (net->summary_async_pending_count == 0)
            {
                net->summary_async_pending_full = false;
            }
        }

        if (same_epoch && !success && completion->budget_bytes != 0)
        {
            wd_stream_refund_tcp_control_budget_locked(net, completion->budget_bytes);
            completion->budget_bytes = 0;
        }

        if (same_epoch && success && net->summary_dirty_tiles && net->summary_epoch == completion->summary_epoch)
        {
            for (uint16_t i = 0; i < completion->entry_count; ++i)
            {
                uint16_t tile_id = completion->entries[i].tile_id;
                if (tile_id < server->total_tiles && net->tiles[tile_id].generation == completion->entries[i].tile_generation)
                {
                    net->summary_dirty_tiles[tile_id] = false;
                }
            }
            wd_stream_rebuild_summary_dirty_queue_locked(server, completion->entry_count);
        }

        if (same_epoch && success && completion->input_sequence != 0 && completion->input_inject_ns != 0 &&
            completion->server_timestamp_ns >= completion->input_inject_ns)
        {
            net->stats.input_to_summary_samples++;
            net->stats.input_to_summary_sum_ns += completion->server_timestamp_ns - completion->input_inject_ns;
            if (net->input_since_last_summary && net->summary_input_sequence == completion->input_sequence)
            {
                net->input_since_last_summary = false;
            }
        }
    }

    free(completion);
}

static bool wd_stream_send_generation_summary_kind_locked(struct wd_server* server, bool full_summary) {
    struct wd_net_state* net = &server->net;
    if (net->tile_transport == WD_TILE_TCP)
        return true;

    if (!net->client_connected || !wd_net_control_ready(net))
    {
        return true;
    }

    if (net->config_update_pending)
    {
        return false;
    }

    // One outstanding batch. Never discard a queued sweep to schedule its successor.
    if (net->summary_async_pending_count || !net->summary_dirty_queue || !net->summary_dirty_tiles)
        return false;

    const uint64_t summary_build_start_ns = wd_now_ns();
    const uint64_t available = wd_stream_class_budget_locked(&net->stream_policy, WD_STREAM_BANDWIDTH_CONTROL, WD_STREAM_BANDWIDTH_CONTROL,
                                                             false, summary_build_start_ns);
    const size_t   overhead  = WD_TCP_HEADER_WIRE_SIZE + sizeof(struct wd_tile_summary_payload_header);
    if (available < overhead + sizeof(struct wd_tile_generation_entry))
        return false;

    // A full check is a sweep of the same reliable delta queue. A failed
    // send leaves every bit queued. Timestamp the sweep once it is scheduled.
    if (full_summary)
    {
        for (uint16_t i = 0; i < server->total_tiles; ++i)
            wd_stream_mark_summary_dirty_locked(server, i);
    }
    if (!net->summary_dirty_count)
        return true;
    size_t limit = (available - overhead) / sizeof(struct wd_tile_generation_entry);
    if (limit > WD_GENERATION_BATCH)
        limit = WD_GENERATION_BATCH;
    if (limit > net->summary_dirty_count)
        limit = net->summary_dirty_count;
    struct wd_tile_generation_entry entries[WD_GENERATION_BATCH];
    uint16_t entry_count = 0;
    for (uint16_t i = 0; i < net->summary_dirty_count && entry_count < limit; ++i)
    {
        const uint16_t id = net->summary_dirty_queue[i];
        if (id >= server->total_tiles || !net->summary_dirty_tiles[id])
            continue;
        entries[entry_count++] = (struct wd_tile_generation_entry){id, net->tiles[id].generation};
    }
    full_summary     = entry_count == server->total_tiles;
    uint8_t* payload = malloc(sizeof(struct wd_tile_summary_payload_header) + entry_count * sizeof(*entries));
    if (!payload)
        return false;
    if (entry_count == 0)
    {
        free(payload);
        net->summary_dirty_count = 0;
        net->stats.summary_build_ns += wd_now_ns() - summary_build_start_ns;
        return true;
    }

    struct wd_tile_summary_payload_header header;

    header.session_id          = net->session_id;
    header.connection_token    = net->connection_token;
    header.content_epoch       = net->content_epoch;
    header.server_timestamp_ns = wd_now_ns();
    header.tile_count          = entry_count;
    header.flags               = full_summary ? 0u : WD_TILE_SUMMARY_DELTA;

    memcpy(payload, &header, sizeof(header));

    size_t payload_size = sizeof(header);
    if (net->compact_generations)
        payload_size += wd_generation_pack(payload + sizeof(header), entries, entry_count);
    else
    {
        memcpy(payload + sizeof(header), entries, entry_count * sizeof(*entries));
        payload_size += entry_count * sizeof(*entries);
    }
    net->stats.summary_build_ns += wd_now_ns() - summary_build_start_ns;

    const uint64_t frame_size = (uint64_t)WD_TCP_HEADER_WIRE_SIZE + (uint64_t)payload_size;
    if (frame_size > UINT32_MAX || !wd_stream_try_consume_tcp_control_budget_locked(net, (uint32_t)frame_size, header.server_timestamp_ns))
    {
        free(payload);
        return false;
    }

    struct wd_summary_completion* completion = calloc(1, sizeof(*completion) + (size_t)entry_count * sizeof(completion->entries[0]));
    if (!completion)
    {
        wd_stream_refund_tcp_control_budget_locked(net, frame_size);
        free(payload);
        return false;
    }
    completion->server              = server;
    completion->full_summary        = full_summary;
    completion->input_sequence      = net->input_since_last_summary ? net->summary_input_sequence : 0;
    completion->server_timestamp_ns = header.server_timestamp_ns;
    completion->input_inject_ns =
        completion->input_sequence != 0 && completion->input_sequence == net->last_input_sequence ? net->last_input_inject_ns : 0;
    completion->summary_epoch = net->summary_epoch;
    completion->epoch         = (struct wd_stream_epoch_identity){
        .connection_epoch       = net->connection_epoch,
        .config_epoch           = net->config_epoch,
        .content_epoch          = net->content_epoch,
        .framebuffer_generation = server->framebuffer_generation,
    };
    completion->budget_bytes = frame_size;
    completion->entry_count  = entry_count;
    for (uint16_t i = 0; i < entry_count; ++i)
    {
        completion->entries[i].tile_id         = entries[i].tile_id;
        completion->entries[i].tile_generation = entries[i].tile_generation;
    }

    const bool ok = wd_async_tcp_send_message_ex(net->control_tx, net->tcp_fd, WD_MSG_TILE_GENERATION_SUMMARY, payload,
                                                 (uint32_t)payload_size, wd_stream_summary_completion, completion);
    if (ok)
    {
        completion->async_pending = true;
        net->summary_async_pending_count++;
        if (full_summary)
        {
            net->summary_async_pending_full = true;
        }
    }
    else
    {
        /* Summaries are repair metadata and can be rebuilt on the next
         * interval. Do not turn local async queue pressure into a control
         * channel disconnect; genuine transport errors are sampled from the
         * sender separately. */
        net->stats.tcp_async_send_failed++;
    }

    if (ok)
    {
        if (full_summary)
        {
            net->stats.tcp_summary_full_tx++;
        }
        else
        {
            net->stats.tcp_summary_delta_tx++;
            net->stats.tcp_summary_delta_tiles += entry_count;
        }
        net->stats.tcp_summary_tx++;
    }

    if (!ok && completion)
    {
        wd_stream_summary_completion(completion, false);
    }

    free(payload);

    return ok;
}

bool wd_stream_send_generation_summary_locked(struct wd_server* server) {
    if (server && wd_stream_mode_video_owns_display(server->net.stream_policy.stream_mode))
    {
        return false;
    }
    return wd_stream_send_generation_summary_kind_locked(server, true);
}

bool wd_stream_send_pending_generation_summary_locked(struct wd_server* server) {
    if (server && wd_stream_mode_video_owns_display(server->net.stream_policy.stream_mode))
    {
        return false;
    }
    return wd_stream_send_generation_summary_kind_locked(server, false);
}
