#pragma once

#include <cstdint>

namespace waydisplay {

/* Pace the starts of successful frames. Upload, draw and any vsync
 * blocking already consume part of the interval. Never bank missed ticks. */
constexpr uint64_t client_frame_wait_ns(uint64_t last_start_ns, uint64_t now_ns, uint64_t interval_ns) {
    if (last_start_ns == 0) [[unlikely]]
        return 0;
    const uint64_t elapsed = now_ns >= last_start_ns ? now_ns - last_start_ns : 0;
    return elapsed < interval_ns ? interval_ns - elapsed : 0;
}

// A repaired tile can advance the next presentation, but a stream of
// repairs may only take one priority slot per requested frame interval.
constexpr uint64_t client_remote_frame_wait_ns(uint64_t last_start_ns, uint64_t last_repair_ns, uint64_t now_ns,
                                               uint64_t interval_ns, bool repair_ready) {
    if (repair_ready) [[unlikely]]
    {
        return client_frame_wait_ns(last_repair_ns, now_ns, interval_ns);
    }
    return client_frame_wait_ns(last_start_ns, now_ns, interval_ns);
}

// A correlated upload can claim half a slot early. Keep repair priority independent.
constexpr uint64_t client_interactive_wait_ns(uint64_t last, uint64_t repair, uint64_t now, uint64_t interval, bool repair_ready,
                                              bool input) {
    const uint64_t wait = client_remote_frame_wait_ns(last, repair, now, interval, repair_ready);
    if (!input || repair_ready || now < last)
        return wait;
    return wait > interval / 2 ? wait - interval / 2 : 0;
}
constexpr uint64_t client_charge_present(uint64_t last, uint64_t now, uint64_t interval, bool input) {
    if (last && now >= last && interval && UINT64_MAX - last >= interval)
    {
        const uint64_t elapsed = now - last;
        // Preserve cadence across ordinary wake jitter. Long stalls start
        // a new cadence, with no catch-up burst after an idle desktop.
        if ((input && elapsed < interval) || (elapsed >= interval && elapsed - interval <= interval / 2))
            return last + interval;
    }
    return now;
}

/* Scoped to one nonblocking receive pass. Publish pixels immediately, but
 * wake the renderer once for the burst so the first tile need not consume
 * the whole frame slot. A long drain may release and re-arm the wake. */
class ClientTileWakeBatch {
  public:
    explicit ClientTileWakeBatch(uint64_t budget_ns) : budget_ns_(budget_ns) {}

    void request(uint64_t completed_ns) {
        if (!pending_)
        {
            first_ns_ = completed_ns;
            pending_  = true;
        }
    }

    bool take_if_due(uint64_t now_ns) {
        if (!pending_ || (now_ns >= first_ns_ && now_ns - first_ns_ < budget_ns_)) [[likely]]
        {
            return false;
        }
        return take();
    }

    bool take() {
        const bool pending = pending_;
        pending_           = false;
        return pending;
    }

  private:
    const uint64_t budget_ns_;
    uint64_t first_ns_ = 0;
    bool     pending_  = false;
};

/* Only group multiple direct uploads already in hand. Never restart this
 * window on later arrivals or add it to time already spent under the FPS cap. */
constexpr uint64_t client_tile_burst_wait_ns(uint64_t queued, uint64_t first_ns, uint64_t now_ns, uint64_t window_ns,
                                             bool input_pending) {
    if (queued < 2 || input_pending || first_ns == 0 || now_ns < first_ns)
    {
        return 0;
    }
    const uint64_t elapsed = now_ns - first_ns;
    return elapsed < window_ns ? window_ns - elapsed : 0;
}

/* An incomplete resize surface cannot be claimed even after its frame
 * deadline. Keep servicing SDL events while waiting for missing tiles. */
constexpr uint32_t client_present_wait_ms(uint64_t remaining_ns, uint32_t max_wait_ms, bool waiting_for_surface) {
    if (waiting_for_surface) [[unlikely]]
    {
        return 1;
    }
    constexpr uint64_t ns_per_ms = 1000000;
    const uint64_t wait_ms = remaining_ns / ns_per_ms + (remaining_ns % ns_per_ms != 0);
    return wait_ms < max_wait_ms ? static_cast<uint32_t>(wait_ms) : max_wait_ms;
}

struct ClientRemoteTilePresentDecision {
    bool remote_frame_dirty        = false;
    bool count_empty_remote_wakeup = false;
};

/*
 * Decide whether a renderer wake still represents remote tile work after the
 * direct-upload and legacy dirty-rectangle paths have been inspected.
 *
 * This helper intentionally mirrors the SDL render loop so the wake/present
 * decision can be covered without requiring an SDL renderer in unit tests.
 */
constexpr ClientRemoteTilePresentDecision client_remote_tile_present_decide(bool remote_frame_dirty, bool direct_tile_updated,
                                                                            bool     texture_needs_full_upload,
                                                                            bool     stale_video_needs_tile_restore,
                                                                            uint64_t source_dirty_rect_count) {
    ClientRemoteTilePresentDecision decision{};
    decision.remote_frame_dirty        = remote_frame_dirty;
    decision.count_empty_remote_wakeup = remote_frame_dirty && !direct_tile_updated && !texture_needs_full_upload &&
                                         !stale_video_needs_tile_restore && source_dirty_rect_count == 0;
    if (decision.count_empty_remote_wakeup) [[unlikely]]
    {
        decision.remote_frame_dirty = false;
    }
    return decision;
}

} // namespace waydisplay
