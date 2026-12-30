#include "content_order.hpp"

#include "client_state.hpp"
#include "waydisplay/wd_log.h"

#include <algorithm>
#include <mutex>

namespace waydisplay {
namespace {

void reset_pending_content_locked(ClientState& state, uint64_t content_epoch, enum wd_client_content_owner owner) {
    // Never relabel a previous epoch's missing tiles with the new epoch.
    state.retx_content_epoch = content_epoch;
    state.retx_queue.clear();
    state.pending_input_present.store(false, std::memory_order_release);
    state.pending_repair_present.store(false, std::memory_order_release);
    std::fill(state.retx_retry_shift.begin(), state.retx_retry_shift.end(), 0);
    state.retx_summary_due_queue.clear();
    for (auto* generations : {&state.retx_queued_generation, &state.retx_last_requested_generation,
                              &state.retx_inflight_generation, &state.retx_summary_pending_generation})
    {
        std::fill(generations->begin(), generations->end(), 0);
    }
    state.summary_large_repair_not_before_ns = 0;
    state.summary_repair_loss_signal_until_ns.store(0, std::memory_order_relaxed);
    state.pending_dirty_tiles.clear();
    state.pending_dirty_rect_count.store(0, std::memory_order_release);
    std::fill(state.pending_present_generation.begin(), state.pending_present_generation.end(), 0);

    state.video_present_queue.clear();
    state.pending_video_frame_dirty.store(false, std::memory_order_release);

    /* A remote content-epoch advance invalidates any upload already in
     * progress even when ownership remains on the same transport. Ordinary
     * video frames do not change this local ownership epoch. */
    if (owner == WD_CLIENT_CONTENT_OWNER_VIDEO)
    {
        wd_client_stream_ownership_reset_to_video(&state.stream_ownership);
    }
    else
    {
        wd_client_stream_ownership_reset_to_tiles(&state.stream_ownership);
    }
}

void reset_present_telemetry(ClientState& state) {
    std::lock_guard<std::mutex> present_lock(state.present_mutex);
    std::fill(state.pending_tile_telemetry.begin(), state.pending_tile_telemetry.end(), ClientPendingTileTelemetry{});
}

} // namespace

ClientContentEpochDecision client_accept_content_epoch(ClientState& state, uint64_t content_epoch, enum wd_client_content_owner owner) {
    if (content_epoch == 0) [[unlikely]]
    {
        return ClientContentEpochDecision::Stale;
    }

    std::lock_guard<std::mutex> transition_lock(state.remote_content_mutex);
    if (content_epoch < state.remote_content_epoch || (content_epoch == state.remote_content_epoch && owner != state.remote_content_owner))
        [[unlikely]]
    {
        return ClientContentEpochDecision::Stale;
    }
    if (content_epoch == state.remote_content_epoch) [[likely]]
    {
        return ClientContentEpochDecision::Current;
    }

    {
        std::scoped_lock dirty_generation_video_lock(state.dirty_rect_mutex, state.generation_mutex, state.video_frame_mutex, state.retx_mutex);
        reset_pending_content_locked(state, content_epoch, owner);
    }
    reset_present_telemetry(state);
    const uint64_t                     previous_epoch = state.remote_content_epoch;
    const enum wd_client_content_owner previous_owner = state.remote_content_owner;
    state.remote_content_epoch                        = content_epoch;
    state.remote_content_owner                        = owner;
    if (owner == WD_CLIENT_CONTENT_OWNER_VIDEO)
    {
        /* Frame IDs restart at one per video epoch. An ID presented in an
         * earlier epoch must not reject the first keyframe of this epoch. */
        state.stats.video_last_frame_id_rx.store(0, std::memory_order_relaxed);
        state.stats.video_last_frame_id_decoded.store(0, std::memory_order_relaxed);
        state.stats.video_last_frame_id_presented.store(0, std::memory_order_relaxed);
    }
    WD_LOG_DEBUG("remote content ownership: epoch=%llu->%llu owner=%s->%s", (unsigned long long)previous_epoch,
                 (unsigned long long)content_epoch, previous_owner == WD_CLIENT_CONTENT_OWNER_VIDEO ? "video" : "tiles",
                 owner == WD_CLIENT_CONTENT_OWNER_VIDEO ? "video" : "tiles");
    state.render_wake.signal();
    return ClientContentEpochDecision::Advanced;
}

bool client_reset_content_epoch(ClientState& state, uint64_t content_epoch, enum wd_client_content_owner owner) {
    if (content_epoch == 0) [[unlikely]]
    {
        return false;
    }

    std::lock_guard<std::mutex> transition_lock(state.remote_content_mutex);
    state.stats.tile_content_epoch_presented.store(0, std::memory_order_relaxed);
    state.stats.video_content_epoch_presented.store(0, std::memory_order_relaxed);
    {
        std::scoped_lock dirty_generation_video_lock(state.dirty_rect_mutex, state.generation_mutex, state.video_frame_mutex, state.retx_mutex);
        reset_pending_content_locked(state, content_epoch, owner);
    }
    reset_present_telemetry(state);
    state.remote_content_epoch = content_epoch;
    state.remote_content_owner = owner;
    if (owner == WD_CLIENT_CONTENT_OWNER_VIDEO)
    {
        state.stats.video_last_frame_id_rx.store(0, std::memory_order_relaxed);
        state.stats.video_last_frame_id_decoded.store(0, std::memory_order_relaxed);
        state.stats.video_last_frame_id_presented.store(0, std::memory_order_relaxed);
    }
    WD_LOG_DEBUG("remote content ownership reset: epoch=%llu owner=%s", (unsigned long long)content_epoch,
                 owner == WD_CLIENT_CONTENT_OWNER_VIDEO ? "video" : "tiles");
    state.render_wake.signal();
    return true;
}

} // namespace waydisplay
