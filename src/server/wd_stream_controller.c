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
    wd_stream_policy_update_health_locked(&net->stream_policy, &net->stats);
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
