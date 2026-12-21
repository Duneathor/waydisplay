#pragma once

#include "client_state.hpp"

#include <algorithm>
#include <cstdint>

namespace waydisplay {

// All operations below run under retx_mutex. The caller also holds
// generation_mutex when inspecting received or presented generations.
inline uint64_t client_repair_deadline(uint64_t now_ns, uint64_t delay_ns) {
    return std::min(now_ns, UINT64_MAX - delay_ns) + delay_ns;
}

inline void client_clear_summary_hint_locked(ClientState& state, uint16_t id) {
    state.retx_summary_due_queue.remove(id);
    state.retx_summary_pending_generation[id] = 0;
    state.retx_summary_pending_since_ns[id]   = 0;
}

// Upgrade an unresolved gap without moving its first deadline, pressure
// deferral or retry. A new gap after receipt gets a fresh grace period.
inline void client_note_summary_gap_locked(ClientState& state, uint16_t id, uint64_t generation, uint64_t now_ns, uint64_t grace_ns) {
    auto& target = state.retx_queued_generation[id];
    if (target > state.received_generation[id])
    {
        target = std::max(target, generation);
        return;
    }

    auto& pending = state.retx_summary_pending_generation[id];
    if (pending == 0)
    {
        state.retx_summary_pending_since_ns[id] = now_ns;
        state.retx_summary_due_queue.schedule(id, client_repair_deadline(now_ns, grace_ns));
    }
    pending = std::max(pending, generation);
}

// A fragment timeout can race a summary for the same base tile. Keep one
// target and one timer, even when the timeout refers to an older generation.
inline void client_queue_repair_locked(ClientState& state, uint16_t id, uint64_t generation) {
    if (id < state.retx_summary_pending_generation.size() && state.retx_summary_pending_generation[id] != 0)
    {
        generation = std::max(generation, state.retx_summary_pending_generation[id]);
        client_clear_summary_hint_locked(state, id);
    }
    auto& target = state.retx_queued_generation[id];
    if (target <= state.received_generation[id])
    {
        state.retx_retry_shift[id] = 0;
        state.retx_queue.schedule(id, 0);
    }
    target = std::max(target, generation);
}

inline void client_arm_repair_retry_locked(ClientState& state, uint16_t id, uint64_t now_ns, uint64_t interval_ns) {
    auto& shift = state.retx_retry_shift[id];
    // The negotiated interval is clamped to 250–1200 ms. Five doublings
    // reach the ceiling even at the smallest possible interval.
    const uint64_t delay = std::min<uint64_t>(interval_ns << shift, WD_CLIENT_REPAIR_RETRY_MAX_NS);
    if (shift < 5)
    {
        ++shift;
    }
    state.retx_queue.schedule(id, client_repair_deadline(now_ns, delay));
}

inline void client_commit_repair_locked(ClientState& state, uint16_t id, uint64_t presented) {
    if (id >= state.retx_queued_generation.size()) [[unlikely]]
    {
        return;
    }
    const uint64_t target = state.retx_queued_generation[id];
    if (target == 0 || presented < target)
    {
        return;
    }
    state.retx_queue.remove(id);
    state.retx_queued_generation[id]         = 0;
    state.retx_retry_shift[id]               = 0;
    state.retx_last_requested_generation[id] = 0;
    state.retx_last_request_ns[id]           = 0;
}

} // namespace waydisplay
