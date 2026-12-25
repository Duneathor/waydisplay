#pragma once

#include "client_config_validation.hpp"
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

// A wire tile can cover several base tiles. Keep generation ownership at
// base resolution so a late large tile cannot overwrite a newer small one.
class Surface {
    struct Partial {
        uint64_t generation;
        bool compressed;
        std::vector<uint8_t> bytes;
        std::bitset<256> seen;
    };
    TileDecompressor decompressor;
    std::map<uint32_t, Partial> pending;
    std::vector<uint64_t> received, wanted;

    void reset(uint64_t epoch) {
        videoOwner = false;
        config.content_epoch = epoch;
        pending.clear();
        received.assign(config.total_tiles, 0);
        wanted = received;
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
                auto& generation = received[by / WD_TILE_HEIGHT * config.tiles_x + bx / WD_TILE_WIDTH];
                if (generation >= h.tile_generation) continue;
                generation = h.tile_generation;
                changed = true;
                for (unsigned row = by; row < std::min(bottom, by + WD_TILE_HEIGHT); ++row) {
                    std::memcpy(&pixels[row * config.width + bx],
                                data + ((row - y) * w + bx - x) * 4,
                                std::min(WD_TILE_WIDTH, right - bx) * 4);
                }
            }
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

    void switchOwner(uint64_t epoch, bool video) {
        if (epoch != config.content_epoch || video != videoOwner) reset(epoch);
        videoOwner = video;
    }

    bool configure(wd_server_config_payload next) {
        if (!client_normalize_and_validate_server_config(next) ||
            (next.capabilities & ~(WD_SERVER_CAP_VIDEO_STREAM | WD_SERVER_CAP_VIDEO_FEEDBACK)) ||
            next.tile_width != WD_TILE_WIDTH || next.tile_height != WD_TILE_HEIGHT) return false;
        if (config.session_id && (next.session_id != config.session_id ||
            next.video_codecs != config.video_codecs || next.tile_transport != config.tile_transport || next.connection_token != config.connection_token || next.server_udp_port != config.server_udp_port ||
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

    bool packet(const uint8_t* bytes, size_t size) {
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
            if (it == pending.end() && pending.size() >= WD_CLIENT_TILE_REASSEMBLY_MAX_ACTIVE_ENTRIES) pending.erase(pending.begin());
            it = pending.insert_or_assign(key, Partial{h.tile_generation, compressed,
                                          std::vector<uint8_t>(h.tile_payload_size), {}}).first;
        }
        auto& p = it->second;
        if (p.bytes.size() != h.tile_payload_size || p.compressed != compressed || p.seen[h.tile_pkt_id]) [[unlikely]] return false;
        std::memcpy(p.bytes.data() + size_t(h.tile_pkt_id) * config.udp_payload_target,
                    bytes + h.header_size, h.payload_size);
        p.seen.set(h.tile_pkt_id);
        if (p.seen.count() != h.tile_pkt_count) return false;
        auto data = std::move(p.bytes);
        pending.erase(it);
        return finish(h, data.data());
    }

    void summary(const uint8_t* data, size_t size) {
        wd_tile_summary_payload_header s{};
        if (size < sizeof(s)) return;
        std::memcpy(&s, data, sizeof(s));
        if (s.session_id != config.session_id || s.connection_token != config.connection_token ||
            s.content_epoch < config.content_epoch || (videoOwner && s.content_epoch == config.content_epoch) || (s.flags & ~WD_TILE_SUMMARY_FLAG_MASK) ||
            !wd_tile_summary_count_is_valid(s.flags, s.tile_count, config.total_tiles) ||
            size != sizeof(s) + sizeof(wd_tile_generation_entry) * s.tile_count) return;
        std::vector<wd_tile_generation_entry> entries(s.tile_count);
        if (entries.empty()) return;
        std::memcpy(entries.data(), data + sizeof(s), size - sizeof(s));
        for (auto e : entries) if (e.tile_id >= config.total_tiles) return;
        if (s.content_epoch > config.content_epoch) reset(s.content_epoch);
        for (auto e : entries) if (wanted[e.tile_id] < e.tile_generation) wanted[e.tile_id] = e.tile_generation;
    }

    std::vector<uint8_t> repairs() const {
        std::vector<wd_tile_repair_entry> entries;
        for (uint16_t i = 0; i < config.total_tiles; ++i)
            if (received[i] < wanted[i]) entries.push_back({i, wanted[i]});
        if (entries.empty()) return {};
        wd_tile_repair_request_payload_header h{config.session_id, config.connection_token,
                                               config.content_epoch, uint16_t(entries.size())};
        std::vector<uint8_t> payload(sizeof(h) + entries.size() * sizeof(entries[0]));
        std::memcpy(payload.data(), &h, sizeof(h));
        std::memcpy(payload.data() + sizeof(h), entries.data(), payload.size() - sizeof(h));
        return payload;
    }
};
} // namespace waydisplay
