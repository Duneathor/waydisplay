#include "repair_policy.hpp"

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <map>
#include <random>

using namespace waydisplay;

namespace {

void require(bool condition, const char* message) {
    if (!condition)
    {
        std::cerr << "test failure: " << message << '\n';
        std::exit(1);
    }
}

void test_repair_lifetime() {
    ClientState state;
    state.received_generation.assign(8, 1);
    state.retx_queued_generation.assign(8, 0);
    state.retx_last_requested_generation.assign(8, 0);
    state.retx_last_request_ns.assign(8, 0);
    state.retx_retry_shift.assign(8, 0);
    state.retx_summary_pending_generation.assign(8, 0);
    state.retx_summary_pending_since_ns.assign(8, 0);
    state.retx_summary_due_queue = ClientRepairQueue(8);
    state.retx_queue             = ClientRepairQueue(8);
    constexpr uint64_t ms = WD_NSEC_PER_MSEC;

    for (unsigned generation = 2; generation <= 5; ++generation)
    {
        client_note_summary_gap_locked(state, 3, generation, (100 + (generation - 2) * 100) * ms, 350 * ms);
    }
    require(state.retx_summary_pending_generation[3] == 5 && state.retx_summary_pending_since_ns[3] == 100 * ms &&
                state.retx_summary_due_queue.next_ns() == 450 * ms, "newer summaries must preserve the original deadline");

    client_queue_repair_locked(state, 3, 4);
    require(state.retx_summary_due_queue.empty() && state.retx_queued_generation[3] == 5 && state.retx_queue.next_ns() == 0,
            "partial timeout absorbs the newer summary and leaves one request");
    uint64_t now = 450 * ms;
    for (unsigned wait : {400u, 800u, 1600u, 3200u, 6400u, 8000u, 8000u})
    {
        client_arm_repair_retry_locked(state, 3, now, 400 * ms);
        client_note_summary_gap_locked(state, 3, 6, now + 1, 350 * ms);
        client_queue_repair_locked(state, 3, 5);
        now += wait * ms;
        require(state.retx_queue.size() == 1 && state.retx_queue.next_ns() == now &&
                    state.retx_summary_due_queue.empty() && state.retx_queued_generation[3] == 6,
                "new summaries and timeouts must not restart or bypass backoff");
    }
    client_commit_repair_locked(state, 2, 1000);
    client_commit_repair_locked(state, 3, 5);
    require(!state.retx_queue.empty(), "wrong base tile or older commit cannot retire a repair");
    state.received_generation[3] = 7;
    client_note_summary_gap_locked(state, 3, 8, now, 350 * ms);
    client_commit_repair_locked(state, 3, 7);
    require(state.retx_queue.empty() && state.retx_retry_shift[3] == 0 && state.retx_summary_pending_generation[3] == 8,
            "covered presentation retires only the old gap");
    client_queue_repair_locked(state, 3, 8);
    client_arm_repair_retry_locked(state, 3, now, 400 * ms);
    require(state.retx_queue.next_ns() == now + 400 * ms, "new loss gets a fresh interval");
    require(client_repair_deadline(UINT64_MAX - 1, 400 * ms) == UINT64_MAX, "deadlines saturate");
}

void test_summary_pending_index_tracks_only_active_tiles() {
    ClientRepairQueue queue(16);
    for (uint64_t i = 1; i <= 10000; ++i)
    {
        queue.schedule(7, i + 300);
        queue.schedule(3, i + 10);
        require(queue.size() == 2 && queue.next_ns() == i + 10, "earliest deadline wins across generations");
        queue.remove(3);
        queue.remove(7);
        require(queue.empty() && queue.next_ns() == UINT64_MAX, "arrivals leave no timers or immediate wakeups");
    }
    queue.schedule(2, 500);
    queue.schedule(8, 0);
    require(queue.front() == 8, "a fresh timeout bypasses delayed requests");
    queue.clear();
    require(queue.empty() && queue.schedule(2, 100) && queue.next_ns() == 100, "reset drops all positions");
}

// Compare the indexed heap against an unordered-by-time model. Equal
// deadlines are interchangeable, including saturated deadlines at UINT64_MAX.
void test_deadlines_under_reordering() {
    constexpr uint16_t count = 67;
    ClientRepairQueue queue(count);
    std::map<uint16_t, uint64_t> pending;
    std::mt19937 rng(0x5744u);
    require(!queue.schedule(count, 0) && !queue.remove(UINT16_MAX), "invalid tile IDs must be rejected");

    for (unsigned step = 0; step < 4096; ++step)
    {
        const auto id = static_cast<uint16_t>(rng() % count);
        if (step % 509 == 0)
        {
            queue.clear();
            pending.clear();
        }
        else if (step % 4 == 0)
        {
            require(queue.remove(id), "removal is idempotent");
            pending.erase(id);
        }
        else
        {
            const uint64_t due = step % 11 == 0 ? UINT64_MAX : rng() % 32;
            require(queue.schedule(id, due), "valid tile must be schedulable");
            pending[id] = due;
        }
        require(queue.size() == pending.size(), "at most one timer per tile");
        if (pending.empty())
        {
            require(queue.next_ns() == UINT64_MAX, "empty queue has no deadline");
            continue;
        }
        const auto first = std::min_element(pending.begin(), pending.end(), [](const auto& a, const auto& b) {
            return a.second < b.second;
        });
        require(queue.next_ns() == first->second && pending.at(queue.front()) == first->second,
                "rescheduling or removing one tile must preserve the earliest remaining deadline");
    }
    while (!pending.empty())
    {
        const auto id = queue.front();
        require(pending.erase(id) == 1 && queue.remove(id), "each tile must drain exactly once");
    }
    require(queue.empty(), "no timers left after drain");
}

void test_independent_retry_clocks() {
    ClientState state;
    state.retx_retry_shift.assign(2, 0);
    state.retx_queue = ClientRepairQueue(2);
    constexpr uint64_t ms = WD_NSEC_PER_MSEC;
    uint64_t now = 0;
    client_arm_repair_retry_locked(state, 1, now, 1200 * ms);
    for (unsigned delay : {250u, 500u, 1000u, 2000u, 4000u, 8000u, 8000u})
    {
        client_arm_repair_retry_locked(state, 0, now, 250 * ms);
        now += delay * ms;
        if (now > 1200 * ms && state.retx_queue.size() == 2)
        {
            require(state.retx_queue.front() == 1 && state.retx_queue.next_ns() == 1200 * ms,
                    "a missing tile must not starve its neighbor");
            state.retx_queue.remove(1);
        }
        require(state.retx_queue.front() == 0 && state.retx_queue.next_ns() == now, "backoff is per tile and capped");
    }
    client_arm_repair_retry_locked(state, 0, UINT64_MAX - ms, 250 * ms);
    require(state.retx_queue.size() == 1 && state.retx_queue.next_ns() == UINT64_MAX, "backoff must not wrap");
}

} // namespace

int main() {
    test_repair_lifetime();
    test_summary_pending_index_tracks_only_active_tiles();
    test_deadlines_under_reordering();
    test_independent_retry_clocks();
    return 0;
}
