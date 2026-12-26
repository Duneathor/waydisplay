#pragma once

#include "client_config_validation.hpp"
#include "repair_queue.hpp"
#include "waydisplay/wd_generation.h"
#include <chrono>
#include "waydisplay/wd_tile.h"
#include "waydisplay/wd_tile_packet.h"
#include "waydisplay/wd_zstd.h"
#include "waydisplay/wd_zstd_decoder.hpp"

#include <algorithm>
#include <bitset>
#include <cstring>
#include <map>
#include <vector>

namespace waydisplay {

struct Damage {
    static constexpr size_t maxAreas = 96;
    struct Rect { int x, y, w, h; };
    std::vector<Rect> areas;
    bool full = true;
    unsigned pixels = 0;

    void reset(bool redraw = false) {
        full = redraw;
        pixels = 0;
        areas.clear();
    }

    void add(Rect r, unsigned total) {
        if (full) return;
        pixels += unsigned(r.w * r.h);
        if (pixels >= total / 2 || areas.size() >= maxAreas) {
            reset(true);
            return;
        }
        if (!areas.empty()) {
            auto& last = areas.back();
            if (last.y == r.y && last.h == r.h && last.x + last.w == r.x) {
                last.w += r.w;
                return;
            }
        }
        areas.push_back(r);
    }
};

// A wire tile can cover several base tiles. Keep generation ownership at
// base resolution so a late large tile cannot overwrite a newer small one.
class Surface {
    struct Partial {
        uint64_t generation;
        bool compressed;
        std::vector<uint8_t> bytes;
        std::bitset<256> seen;
        uint64_t deadline, sequence;
        uint16_t count;
    };
    TileDecompressor decompressor;
    std::map<uint32_t, Partial> pending;
    struct Gap {
        uint64_t target = 0, inflight = 0, waitUntil = 0, since = 0;
        unsigned retries = 0;
        bool awaitingCommit = false;
    };
    std::vector<uint64_t> received;
    std::vector<Gap> gaps;
    std::vector<uint16_t> repaired;
    ClientRepairQueue due;
    uint64_t nextExpiry = UINT64_MAX;
    uint64_t gapPressure = 0, lossUntil = 0, largeAfter = 0;

    static uint64_t timer(uint16_t ms, uint64_t fallback, uint64_t low, uint64_t high) {
        return ms ? std::clamp<uint64_t>(uint64_t(ms) * WD_NSEC_PER_MSEC, low, high) : fallback;
    }

    uint64_t retryInterval() const {
        return std::max(timer(config.retransmit_request_interval_ms, WD_LINK_RETRANSMIT_REQUEST_INTERVAL_DEFAULT_NS,
            WD_LINK_RETRANSMIT_REQUEST_INTERVAL_MIN_NS, WD_LINK_RETRANSMIT_REQUEST_INTERVAL_MAX_NS),
            std::min<uint64_t>(2 * gapPressure, WD_LINK_RETRANSMIT_REQUEST_INTERVAL_MAX_NS));
    }

    uint64_t summaryGrace() const {
        return std::max(timer(config.summary_retransmit_grace_ms, WD_LINK_SUMMARY_GRACE_DEFAULT_NS,
            WD_LINK_SUMMARY_GRACE_MIN_NS, WD_LINK_SUMMARY_GRACE_MAX_NS),
            std::min<uint64_t>(gapPressure + WD_NET_CLIENT_GAP_GRACE_NS, WD_LINK_SUMMARY_GRACE_MAX_NS));
    }

    template<class Visit> void eachCell(uint32_t key, Visit visit) const {
        uint16_t w, h;
        if (!wd_tile_dimensions_for_size_code(uint8_t(key >> 16), &w, &h)) return;
        const auto columns = wd_tiles_for_width_with_tile(config.width, w);
        const unsigned x = wd_tile_start_x_for_tile(uint16_t(key), columns, w);
        const unsigned y = wd_tile_start_y_for_tile(uint16_t(key), columns, h);
        for (unsigned by = y; by < std::min<unsigned>(y + h, config.height); by += WD_TILE_HEIGHT)
            for (unsigned bx = x; bx < std::min<unsigned>(x + w, config.width); bx += WD_TILE_WIDTH)
                visit(uint16_t(by / WD_TILE_HEIGHT * config.tiles_x + bx / WD_TILE_WIDTH));
    }

    void missing(uint16_t id, uint64_t generation, uint64_t now, bool timeout = false) {
        if (received[id] >= generation) return;
        auto& g = gaps[id];
        const auto deadline = timeout ? now : now + summaryGrace();
        if (g.target <= received[id]) {
            g.retries = 0;
            g.since = now;
            due.schedule(id, deadline);
        } else if (timeout && !g.retries) {
            due.schedule(id, deadline);
        }
        // A newer summary upgrades the target without restarting its grace period.
        g.target = std::max(g.target, generation);
    }

    void expired(uint32_t key, const Partial& p, uint64_t now) {
        lossUntil = now + WD_LINK_LARGE_SUMMARY_REPAIR_LOSS_SIGNAL_NS;
        eachCell(key, [&](uint16_t id) {
            auto& g = gaps[id];
            if (g.inflight == p.generation) g.waitUntil = 0;
            missing(id, p.generation, now, true);
        });
    }

    static uint64_t clockNs() {
        return std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count();
    }

    void reset(uint64_t epoch) {
        videoOwner = false;
        config.content_epoch = epoch;
        pending.clear();
        received.assign(config.total_tiles, 0);
        gaps.assign(config.total_tiles, {});
        due = ClientRepairQueue(config.total_tiles);
        repaired.clear();
        nextExpiry = UINT64_MAX;
        lossUntil = largeAfter = 0;
        damage.reset(true);
        inputSequence = 0;
    }

    bool paint(const wd_udp_tile_packet_decoded& h, const uint8_t* data, uint16_t w, uint16_t height) {
        const auto columns = wd_tiles_for_width_with_tile(config.width, w);
        const auto x = wd_tile_start_x_for_tile(h.tile_id, columns, w);
        const auto y = wd_tile_start_y_for_tile(h.tile_id, columns, height);
        const unsigned right = std::min<unsigned>(config.width, x + w);
        const unsigned bottom = std::min<unsigned>(config.height, y + height);
        bool changed = false;
        for (unsigned by = y; by < bottom; by += WD_TILE_HEIGHT) {
            for (unsigned bx = x; bx < right; bx += WD_TILE_WIDTH) {
                const auto id = uint16_t(by / WD_TILE_HEIGHT * config.tiles_x + bx / WD_TILE_WIDTH);
                auto& generation = received[id];
                if (generation >= h.tile_generation) continue;
                if (gaps[id].target > generation && gaps[id].target <= h.tile_generation) {
                    if (gaps[id].retries) {
                        if (!gaps[id].awaitingCommit) repaired.push_back(id);
                        gaps[id].awaitingCommit = true;
                    } else {
                        due.remove(id);
                        gaps[id] = {};
                    }
                }
                generation = h.tile_generation;
                changed = true;
                for (unsigned row = by; row < std::min(bottom, by + WD_TILE_HEIGHT); ++row) {
                    std::memcpy(&pixels[row * config.width + bx],
                                data + ((row - y) * w + bx - x) * 4,
                                std::min(WD_TILE_WIDTH, right - bx) * 4);
                }
            }
        }
        if (changed) {
            damage.add({int(x), int(y), int(right - x), int(bottom - y)}, unsigned(pixels.size()));
            inputSequence = std::max(inputSequence, uint64_t(h.input_sequence));
        }
        return changed;
    }

    bool finish(const wd_udp_tile_packet_decoded& h, const uint8_t* data) {
        uint16_t w, height;
        if (!wd_tile_dimensions_for_size_code(h.tile_size, &w, &height)) [[unlikely]] return false;
        if (!wd_udp_tile_packet_is_compressed(&h)) return paint(h, data, w, height);
        uint8_t raw[WD_WIRE_TILE_MAX_WIDTH * WD_WIRE_TILE_MAX_HEIGHT * WD_BYTES_PER_PIXEL];
        const size_t expected = size_t(w) * height * WD_BYTES_PER_PIXEL;
        return expected <= sizeof(raw) && decompressor.decompress(data, h.tile_payload_size, raw, expected) &&
               paint(h, raw, w, height);
    }

  public:
    wd_server_config_payload config{};
    std::vector<uint32_t> pixels;
    bool videoOwner = false;
    Damage damage;
    uint64_t inputSequence = 0;
    uint64_t timedOut = 0;

    void updatePressure(const wd_client_stats_payload& stats) {
        const uint64_t peak = stats.udp_interarrival_samples >= WD_CLIENT_RUNTIME_GAP_MIN_SAMPLES &&
                              stats.udp_interarrival_max_ns >= WD_LINK_RUNTIME_GAP_PRESSURE_MIN_NS
            ? std::min<uint64_t>(uint64_t(stats.udp_interarrival_max_ns), WD_LINK_RTT_MAX_NS) : 0;
        gapPressure = peak > gapPressure ? peak : gapPressure * WD_LINK_RUNTIME_GAP_PRESSURE_DECAY_PERCENT / 100;
        if (gapPressure < WD_LINK_RUNTIME_GAP_PRESSURE_MIN_NS) gapPressure = 0;
    }

    bool repairReady() const { return !repaired.empty(); }

    void presented() {
        for (auto id : repaired) {
            gaps[id].awaitingCommit = false;
            if (received[id] >= gaps[id].target) {
                due.remove(id);
                gaps[id] = {};
            }
        }
        repaired.clear();
        damage.reset();
        inputSequence = 0;
    }

    void switchOwner(uint64_t epoch, bool video) {
        if (epoch != config.content_epoch || video != videoOwner) reset(epoch);
        videoOwner = video;
    }

    bool configure(wd_server_config_payload next) {
        if (!client_normalize_and_validate_server_config(next) ||
            next.tile_width != WD_TILE_WIDTH || next.tile_height != WD_TILE_HEIGHT) return false;
        if (config.session_id && ((client_classify_server_config_change(config, next) & ClientConfigChangeAudio) ||
            next.session_id != config.session_id || next.connection_token != config.connection_token ||
            next.video_codecs != config.video_codecs || next.tile_transport != config.tile_transport ||
            next.server_udp_port != config.server_udp_port ||
            next.config_epoch < config.config_epoch || next.content_epoch < config.content_epoch)) return false;
        const bool newContent = config.content_epoch != next.content_epoch ||
                                config.width != next.width || config.height != next.height;
        config = next;
        if (newContent) {
            pixels.assign(size_t(next.width) * next.height, 0);
            reset(next.content_epoch);
        } else {
            pending.clear();
        }
        return true;
    }

    bool packet(const uint8_t* bytes, size_t size, uint64_t now = clockNs()) {
        wd_udp_tile_packet_decoded h{};
        if (!wd_udp_tile_packet_decode(bytes, size, &h) ||
            wd_tile_fragment_validate(&h, size, config.udp_payload_target, &config) != WD_TILE_FRAGMENT_VALID ||
            h.content_epoch < config.content_epoch || (videoOwner && h.content_epoch == config.content_epoch)) [[unlikely]] return false;
        if (h.content_epoch > config.content_epoch) [[unlikely]] reset(h.content_epoch);

        const auto key = (uint32_t(h.tile_size) << 16) | h.tile_id;
        auto it = pending.find(key);
        if (it != pending.end() && it->second.generation > h.tile_generation) return false;
        // Complete datagrams can be consumed before the receive buffer is released.
        // A partial tile at the same generation has a conflicting fragment layout.
        if (h.tile_pkt_count == 1) {
            if (it != pending.end()) {
                if (it->second.generation == h.tile_generation) return false;
                pending.erase(it);
            }
            return finish(h, bytes + h.header_size);
        }
        const bool compressed = wd_udp_tile_packet_is_compressed(&h);
        if (it == pending.end() || it->second.generation < h.tile_generation) {
            // Each validated payload is bounded by ZSTD_compressBound(128*64*4).
            if (it == pending.end() && pending.size() >= WD_CLIENT_TILE_REASSEMBLY_MAX_ACTIVE_ENTRIES) {
                expired(pending.begin()->first, pending.begin()->second, now);
                pending.erase(pending.begin());
            }
            const auto deadline = now + timer(config.tile_reassembly_timeout_ms, WD_LINK_TILE_REASSEMBLY_DEFAULT_NS,
                WD_LINK_TILE_REASSEMBLY_MIN_NS, WD_LINK_TILE_REASSEMBLY_MAX_NS);
            nextExpiry = std::min(nextExpiry, deadline);
            it = pending.insert_or_assign(key, Partial{h.tile_generation, compressed,
                                          std::vector<uint8_t>(h.tile_payload_size), {}, deadline, 0, h.tile_pkt_count}).first;
            const auto wait = now + std::max(timer(config.retransmit_inflight_grace_ms, WD_LINK_RETRANSMIT_INFLIGHT_DEFAULT_NS,
                WD_LINK_RETRANSMIT_INFLIGHT_MIN_NS, WD_LINK_RETRANSMIT_INFLIGHT_MAX_NS),
                std::min<uint64_t>(2 * gapPressure, WD_LINK_RETRANSMIT_INFLIGHT_MAX_NS));
            eachCell(key, [&](uint16_t id) {
                auto& g = gaps[id];
                if (g.inflight < h.tile_generation) {
                    g.inflight = h.tile_generation;
                    g.waitUntil = std::min(wait, deadline);
                }
            });
        }
        auto& p = it->second;
        if (p.bytes.size() != h.tile_payload_size || p.compressed != compressed || p.count != h.tile_pkt_count || p.seen[h.tile_pkt_id]) [[unlikely]] return false;
        std::memcpy(p.bytes.data() + size_t(h.tile_pkt_id) * config.udp_payload_target,
                    bytes + h.header_size, h.payload_size);
        p.seen.set(h.tile_pkt_id);
        if (h.tile_pkt_id == 0) p.sequence = h.input_sequence;
        if (p.seen.count() != h.tile_pkt_count) return false;
        h.input_sequence = p.sequence;
        auto data = std::move(p.bytes);
        pending.erase(it);
        return finish(h, data.data());
    }

    void summary(const uint8_t* data, size_t size, uint64_t now = clockNs()) {
        wd_tile_summary_payload_header s{};
        if (config.tile_transport != WD_TILE_UDP || size < sizeof(s)) return;
        std::memcpy(&s, data, sizeof(s));
        if (s.session_id != config.session_id || s.connection_token != config.connection_token ||
            s.content_epoch < config.content_epoch || (videoOwner && s.content_epoch == config.content_epoch) ||
            (s.flags & ~WD_TILE_SUMMARY_FLAG_MASK) || !s.tile_count || s.tile_count > WD_GENERATION_BATCH ||
            !wd_tile_summary_count_is_valid(s.flags, s.tile_count, config.total_tiles)) return;
        std::vector<wd_tile_generation_entry> entries(s.tile_count);
        if (!wd_generation_unpack(entries.data(), data + sizeof(s), size - sizeof(s), s.tile_count)) return;
        for (auto e : entries) if (e.tile_id >= config.total_tiles) return;
        if (s.content_epoch > config.content_epoch) reset(s.content_epoch);
        for (auto e : entries) missing(e.tile_id, e.tile_generation, now);
    }

    std::vector<uint8_t> repairs(uint64_t now = clockNs()) {
        if (now >= nextExpiry) {
            nextExpiry = UINT64_MAX;
            for (auto it = pending.begin(); it != pending.end();) {
                if (it->second.deadline <= now) {
                    expired(it->first, it->second, now);
                    ++timedOut;
                    it = pending.erase(it);
                } else {
                    nextExpiry = std::min(nextExpiry, it->second.deadline);
                    ++it;
                }
            }
        }
        if (due.next_ns() > now) return {};
        const uint64_t interval = retryInterval();
        // A large clean summary can race a burst of in-flight datagrams.
        // Give it one clean interval unless a fragment timeout confirms loss.
        const auto largeGrace = std::max({interval, summaryGrace(), timer(config.clean_summary_interval_ms,
            WD_LINK_CLEAN_SUMMARY_INTERVAL_DEFAULT_NS, WD_LINK_CLEAN_SUMMARY_INTERVAL_MIN_NS,
            WD_LINK_CLEAN_SUMMARY_INTERVAL_MAX_NS)});
        std::vector<uint16_t> fresh;
        std::vector<wd_tile_repair_entry> entries;
        entries.reserve(std::min<size_t>(due.size(), WD_GENERATION_BATCH));
        while (!due.empty() && due.next_ns() <= now && entries.size() + fresh.size() < WD_GENERATION_BATCH) {
            const auto id = due.front();
            auto& g = gaps[id];
            if (received[id] >= g.target) {
                // Suppress duplicates while waiting for the SDL commit.
                due.schedule(id, now + interval);
            } else if (g.inflight >= g.target && g.waitUntil > now) {
                due.schedule(id, g.waitUntil);
            } else {
                due.remove(id);
                if (!g.retries) fresh.push_back(id);
                else entries.push_back({id, g.target});
            }
        }
        bool large = now >= lossUntil && fresh.size() * 100 >= config.total_tiles * WD_LINK_LARGE_SUMMARY_REPAIR_PERCENT;
        bool admitted = false;
        for (auto id : fresh) {
            auto& g = gaps[id];
            auto earliest = std::max(largeAfter, g.since + largeGrace);
            if (large && earliest > now) due.schedule(id, earliest);
            else {
                entries.push_back({id, g.target});
                admitted = true;
            }
        }
        if (large && admitted) largeAfter = now + WD_LINK_LARGE_SUMMARY_REPAIR_COOLDOWN_NS;
        for (auto entry : entries) {
            auto& g = gaps[entry.tile_id];
            due.schedule(entry.tile_id, now + std::min<uint64_t>(interval << g.retries, WD_CLIENT_REPAIR_RETRY_MAX_NS));
            g.retries = std::min(g.retries + 1, 5u);
        }
        if (entries.empty()) return {};
        wd_tile_repair_request_payload_header h{config.session_id, config.connection_token,
                                               config.content_epoch, uint16_t(entries.size())};
        std::vector<uint8_t> payload(sizeof(h) + entries.size() * sizeof(entries[0]));
        std::memcpy(payload.data(), &h, sizeof(h));
        payload.resize(sizeof(h) + wd_generation_pack(payload.data() + sizeof(h), entries.data(), entries.size()));
        return payload;
    }
};
} // namespace waydisplay
