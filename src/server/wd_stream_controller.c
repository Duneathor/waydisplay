#include "wd_stream_pipeline_internal.h"
#include "wd_video_encoder.h"

void wd_stream_controller_tick(struct wd_server* server) {
    if (!server)
    {
        return;
    }

    struct wd_net_state* net = &server->net;
    pthread_mutex_lock(&net->lock);

    if (server->performance_trace && net->stream_policy.stream_mode == WD_STREAM_MODE_TILE_RECOVERY &&
        net->stream_policy.video_recovery_class == WD_VIDEO_RECOVERY_PLANNED && net->stream_policy.tile_recovery_refresh_sent)
    {
        wd_log_status("perf-recovery: expected=%llu presented=%llu reports=%llu",
                      (unsigned long long)net->stream_policy.tile_recovery_content_epoch,
                      (unsigned long long)net->stats.client_tile_content_epoch_presented,
                      (unsigned long long)net->stats.client_stats_rx);
    }
    const bool video_owned_before = wd_stream_mode_video_owns_display(net->stream_policy.stream_mode);
    bool       probing_tile_budget = false;
    if (net->client_connected && net->tile_transport == WD_TILE_TCP && !video_owned_before)
    {
        // Both tile transports feed the same receiver counters. Use the
        // client's delivery reports, not local write completion, even in TLS.
        struct wd_stream_policy* policy  = &net->stream_policy;
        const uint64_t           old     = policy->recent_link_bytes_per_second;
        const uint64_t           reports = net->stats.client_stats_rx;
        if (reports && net->stats.client_render_visible_reports)
        {
            uint64_t rate = wd_tcp_tile_estimate(old, net->stats.client_udp_bytes_rx / reports, net->stats.dirty_budget_blocked != 0,
                                                 net->tcp_tile_backlog, net->tcp_cap_kib);
            if (rate < old && policy->audio_required_bytes_per_second > rate / 10u)
                rate = policy->audio_required_bytes_per_second * 10u;
            if (rate != old)
            {
                probing_tile_budget                  = rate > old;
                policy->recent_link_bytes_per_second = rate;
                wd_stream_policy_rebuild_bandwidth_plan_locked(policy, WD_BANDWIDTH_MODE_TILES);
                WD_LOG_DEBUG("TCP tile estimate=%llu KiB/s queue_limit=%llu bytes", (unsigned long long)(rate / 1024u),
                             (unsigned long long)wd_tcp_tile_queue_limit(rate));
            }
        }
        // The first report can be partial and the report following a step
        // can still describe the previous rate. Keep token and queue limits
        // active while waiting for a full interval of receiver feedback.
        if (probing_tile_budget)
            net->tcp_probe_ticks = 1;
        else if (net->tcp_probe_ticks)
        {
            net->tcp_probe_ticks--;
            probing_tile_budget = !net->tcp_tile_backlog && (!net->tcp_cap_kib || old < (uint64_t)net->tcp_cap_kib * 1024u);
        }
        net->tcp_tile_backlog = false;
    }
    wd_stream_policy_update_health_locked(&net->stream_policy, &net->stats, probing_tile_budget);
    const bool video_runtime_available = net->video_stream_negotiated && net->video_worker != NULL;
    wd_stream_policy_update_mode_locked(&net->stream_policy, &net->stats, server->total_tiles, net->video_stream_negotiated,
                                        wd_net_video_ready(net), video_runtime_available);
    const bool video_owned_after = wd_stream_mode_video_owns_display(net->stream_policy.stream_mode);
    if (video_owned_before != video_owned_after)
    {
        wd_stream_advance_content_epoch_locked(server, video_owned_after ? "video owns display" : "tiles own display");
        if (!video_owned_after && net->stream_policy.stream_mode == WD_STREAM_MODE_TILE_RECOVERY)
        {
            net->stream_policy.tile_recovery_content_epoch = net->content_epoch;
        }
    }

    pthread_mutex_unlock(&net->lock);
}
