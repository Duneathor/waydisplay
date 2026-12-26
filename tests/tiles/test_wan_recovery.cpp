#include "repair_policy.hpp"
#include "waydisplay/wd_generation.h"

#include <array>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <vector>

using namespace waydisplay;
#define CHECK(x)                                                                                                                           \
    do                                                                                                                                     \
    {                                                                                                                                      \
        if (!(x))                                                                                                                          \
        {                                                                                                                                  \
            std::fprintf(stderr, "WAN recovery line %d: %s\n", __LINE__, #x);                                                              \
            std::exit(1);                                                                                                                  \
        }                                                                                                                                  \
    } while (0)

int main() {
    // Virtual milliseconds. A 300 ms round trip, a burst of lost updates,
    // reordered old pixels, then the first repair for every other gap lost.
    constexpr unsigned one_way = 150, grace = 350, retry = 450;
    constexpr size_t   count = 256;
    constexpr uint64_t ms    = WD_NSEC_PER_MSEC;
    ClientState        s;
    s.received_generation.assign(count, 1);
    s.retx_queued_generation.resize(count);
    s.retx_last_requested_generation.resize(count);
    s.retx_last_request_ns.resize(count);
    s.retx_retry_shift.resize(count);
    s.retx_summary_pending_generation.resize(count);
    s.retx_summary_pending_since_ns.resize(count);
    s.retx_summary_due_queue = ClientRepairQueue(count);
    s.retx_queue             = ClientRepairQueue(count);
    using Update             = wd_tile_generation_entry;
    std::multimap<unsigned, Update> delivery;
    std::vector<Update>             summary;
    for (uint16_t i = 0; i < count; ++i)
    {
        summary.push_back({i, 3});
        if (i >= 32)
            delivery.emplace(one_way + 1 + i % 17, Update{i, 3});
        // Generation 2 is overtaken by 3, or by the summary for a lost tile.
        delivery.emplace(one_way + 45 + i % 23, Update{i, 2});
    }
    std::array<uint8_t, WD_GENERATION_BYTES> bytes{};
    auto                                     len = wd_generation_pack(bytes.data(), summary.data(), summary.size());
    CHECK(len < summary.size() * sizeof(Update));
    unsigned sent = 0, dropped = 0, stale = 0, completed = 0;
    for (unsigned t = 0; t <= 1500; ++t)
    {
        auto now = t * ms;
        while (!delivery.empty() && delivery.begin()->first <= t)
        {
            auto u = delivery.begin()->second;
            delivery.erase(delivery.begin());
            auto& g = s.received_generation[u.tile_id];
            if (u.tile_generation <= g)
            {
                ++stale;
                continue;
            }
            g = u.tile_generation;
            if (g == 3)
            {
                ++completed;
                client_clear_summary_hint_locked(s, u.tile_id);
                client_commit_repair_locked(s, u.tile_id, g);
            }
        }
        if (t == one_way)
        {
            std::array<Update, count> decoded{};
            CHECK(wd_generation_unpack(decoded.data(), bytes.data(), len, count));
            for (auto entry : decoded)
                client_note_summary_gap_locked(s, entry.tile_id, entry.tile_generation, now, grace * ms);
        }
        while (s.retx_summary_due_queue.next_ns() <= now)
        {
            auto id = s.retx_summary_due_queue.front();
            CHECK(t == one_way + grace && id < 32);
            client_queue_repair_locked(s, id, s.retx_summary_pending_generation[id]);
        }
        std::vector<wd_tile_repair_entry> requests;
        while (s.retx_queue.next_ns() <= now)
        {
            auto id = s.retx_queue.front();
            requests.push_back({id, s.retx_queued_generation[id]});
            client_arm_repair_retry_locked(s, id, now, retry * ms);
        }
        if (requests.empty())
            continue;
        CHECK((t == 500 && requests.size() == 32) || (t == 950 && requests.size() == 16));
        std::array<wd_tile_repair_entry, count> decoded{};
        len = wd_generation_pack(bytes.data(), requests.data(), requests.size());
        CHECK(len < requests.size() * sizeof(wd_tile_repair_entry));
        CHECK(wd_generation_unpack(decoded.data(), bytes.data(), len, requests.size()));
        for (size_t i = 0; i < requests.size(); ++i)
        {
            auto r = decoded[i];
            CHECK(r.tile_id < 32 && r.requested_generation == 3);
            ++sent;
            if (t == 500 && r.tile_id % 2)
            {
                ++dropped;
                continue;
            }
            delivery.emplace(t + 2 * one_way + (31 - r.tile_id), Update{r.tile_id, 3});
        }
    }
    CHECK(stale == 224 && completed == count && sent == 48 && dropped == 16);
    CHECK(s.retx_queue.empty() && s.retx_summary_due_queue.empty() && delivery.empty());
}
