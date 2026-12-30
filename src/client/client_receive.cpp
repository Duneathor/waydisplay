#include "waydisplay/wd_endpoint.h"
#include "client_receive.hpp"

#include "client_async_udp.hpp"
#include "client_net.hpp"
#include "client_receive_stats_batch.hpp"
#include "client_state.hpp"
#include "client_telemetry.hpp"
#include "content_order.hpp"
#include "render_planning.hpp"
#include "repair_policy.hpp"
#include "tile_reassembly.hpp"
#include "tile_render_policy.hpp"
#include "tile_upload_epoch.hpp"
#include "waydisplay/wd_config.h"
#include "waydisplay/wd_log.h"
#include "waydisplay/wd_tile.h"
#include "waydisplay/wd_time.h"

#include <algorithm>
#include <atomic>
#include <cstring>
#include <mutex>
#include <new>
#include <utility>
#include <vector>

namespace waydisplay {

struct ClientReceiveState {
    TileReassembler reassembler;
    uint64_t        observed_config_generation = 0;
};

namespace {

std::unique_lock<std::mutex> lock_with_contention_sample(std::mutex& mutex, ClientReceiveStatsBatch& batch) {
    std::unique_lock<std::mutex> lock(mutex, std::defer_lock);
    if (lock.try_lock()) [[likely]]
    {
        return lock;
    }

    const uint64_t started_ns = wd_now_ns();
    lock.lock();
    batch.note_lock_wait(wd_now_ns() - started_ns);
    return lock;
}

bool tile_upload_geometry(const ClientState& state, uint16_t tile_id, uint16_t tile_width, uint16_t tile_height,
                          const std::vector<uint8_t>& tile_bytes, ClientDirtyRect& dirty_rect) {
    const uint16_t tiles_x     = wd_tiles_for_width_with_tile(state.config.width, tile_width);
    const uint16_t tiles_y     = wd_tiles_for_height_with_tile(state.config.height, tile_height);
    const uint32_t total_tiles = static_cast<uint32_t>(tiles_x) * static_cast<uint32_t>(tiles_y);
    if (tile_width == 0 || tile_height == 0 || tiles_x == 0 || tiles_y == 0 || tile_id >= total_tiles) [[unlikely]]
    {
        return false;
    }

    const uint32_t tile_x        = tile_id % tiles_x;
    const uint32_t tile_y        = tile_id / tiles_x;
    const uint32_t dst_x         = tile_x * tile_width;
    const uint32_t dst_y         = tile_y * tile_height;
    const size_t   expected_size = static_cast<size_t>(tile_width) * tile_height * WD_BYTES_PER_PIXEL;
    if (tile_bytes.size() < expected_size || dst_x >= state.config.width || dst_y >= state.config.height) [[unlikely]]
    {
        return false;
    }

    dirty_rect.x = static_cast<uint16_t>(dst_x);
    dirty_rect.y = static_cast<uint16_t>(dst_y);
    dirty_rect.w = static_cast<uint16_t>(std::min<uint32_t>(tile_width, state.config.width - dst_x));
    dirty_rect.h = static_cast<uint16_t>(std::min<uint32_t>(tile_height, state.config.height - dst_y));
    return dirty_rect.w != 0 && dirty_rect.h != 0;
}

bool blit_tile_xrgb8888(ClientState& state, uint16_t tile_width, const std::vector<uint8_t>& tile_bytes,
                        const ClientDirtyRect& dirty_rect) {
    if (state.framebuffer.size() < static_cast<size_t>(state.config.width) * state.config.height) [[unlikely]]
    {
        return false;
    }
    for (uint32_t y = 0; y < dirty_rect.h; ++y)
    {
        const uint8_t* src = tile_bytes.data() + static_cast<size_t>(y) * tile_width * WD_BYTES_PER_PIXEL;
        uint32_t*      dst = state.framebuffer.data() + static_cast<size_t>(dirty_rect.y + y) * state.config.width + dirty_rect.x;
        std::memcpy(dst, src, static_cast<size_t>(dirty_rect.w) * WD_BYTES_PER_PIXEL);
    }
    return true;
}

void clear_received_tile_hints_locked(ClientState& state, uint16_t base_id, uint64_t received) {
    if (base_id < state.retx_inflight_generation.size() && state.retx_inflight_generation[base_id] != 0 &&
        state.retx_inflight_generation[base_id] <= received) [[unlikely]]
    {
        state.retx_inflight_generation[base_id] = 0;
        if (base_id < state.retx_inflight_since_ns.size())
        {
            state.retx_inflight_since_ns[base_id] = 0;
        }
    }
    if (base_id < state.retx_last_requested_generation.size() && state.retx_last_requested_generation[base_id] != 0 &&
        state.retx_last_requested_generation[base_id] <= received) [[unlikely]]
    {
        state.retx_last_requested_generation[base_id] = 0;
        if (base_id < state.retx_last_request_ns.size())
        {
            state.retx_last_request_ns[base_id] = 0;
        }
    }
    if (base_id < state.retx_summary_pending_generation.size() && state.retx_summary_pending_generation[base_id] != 0 &&
        state.retx_summary_pending_generation[base_id] <= received) [[unlikely]]
    {
        client_clear_summary_hint_locked(state, base_id);
        state.stats.summary_retx_tiles_stale_dropped.fetch_add(1, std::memory_order_relaxed);
    }
}

template <typename Fn> void for_each_completed_base_tile(const ClientState& state, const CompletedTile& completed, Fn&& fn) {
    if (state.config.tile_width == 0 || state.config.tile_height == 0 || completed.tile_width == 0 || completed.tile_height == 0)
        [[unlikely]]
    {
        return;
    }

    const uint16_t tiles_x = wd_tiles_for_width_with_tile(state.config.width, completed.tile_width);
    if (tiles_x == 0) [[unlikely]]
    {
        return;
    }

    const uint32_t x = wd_tile_start_x_for_tile(completed.tile_id, tiles_x, completed.tile_width);
    const uint32_t y = wd_tile_start_y_for_tile(completed.tile_id, tiles_x, completed.tile_height);
    const uint32_t w = wd_tile_visible_width_for_tile(state.config.width, completed.tile_id, tiles_x, completed.tile_width);
    const uint32_t h = wd_tile_visible_height_for_tile(state.config.height, completed.tile_id, tiles_x, completed.tile_height);
    if (w == 0 || h == 0) [[unlikely]]
    {
        return;
    }

    const uint32_t bx0 = x / state.config.tile_width;
    const uint32_t by0 = y / state.config.tile_height;
    const uint32_t bx1 = std::min<uint32_t>((x + w - 1u) / state.config.tile_width, static_cast<uint32_t>(state.config.tiles_x) - 1u);
    const uint32_t by1 = std::min<uint32_t>((y + h - 1u) / state.config.tile_height, static_cast<uint32_t>(state.config.tiles_y) - 1u);

    for (uint32_t by = by0; by <= by1; ++by)
    {
        for (uint32_t bx = bx0; bx <= bx1; ++bx)
        {
            const uint32_t base_id = by * static_cast<uint32_t>(state.config.tiles_x) + bx;
            if (base_id < state.config.total_tiles) [[likely]]
            {
                fn(static_cast<uint16_t>(base_id));
            }
        }
    }
}

bool mark_completed_base_generations(ClientState& state, const CompletedTile& completed) {
    bool repair_ready = false;
    for_each_completed_base_tile(state, completed, [&](uint16_t base_id) {
        if (base_id < state.received_generation.size() && completed.generation > state.received_generation[base_id])
        {
            state.received_generation[base_id] = completed.generation;
        }
        if (base_id < state.pending_present_generation.size() && completed.generation > state.pending_present_generation[base_id])
        {
            state.pending_present_generation[base_id] = completed.generation;
        }
        // A repair may be returned as a larger wire tile with a newer
        // generation. Only exact covered base IDs can satisfy the target.
        if (base_id < state.retx_queued_generation.size() && state.retx_queued_generation[base_id] != 0 &&
            completed.generation >= state.retx_queued_generation[base_id]) [[unlikely]]
        {
            repair_ready = true;
        }
        clear_received_tile_hints_locked(state, base_id, completed.generation);
    });
    return repair_ready;
}

bool client_has_pending_server_config(ClientState& state) {
    std::lock_guard<std::mutex> lock(state.config_mutex);
    return state.pending_config_valid;
}

bool process_udp_datagram(ClientState& state, TileReassembler& reassembler, ClientReceiveStatsBatch& batch, ClientTileWakeBatch& wakes,
                          const uint8_t* packet, size_t packet_size) {
    const auto parsed = ValidatedTilePacket::parse(state, packet, packet_size);
    if (!parsed) [[unlikely]]
    {
        return true;
    }

    const auto& udp_header = parsed->header;
    const ClientContentEpochDecision content_decision =
        client_accept_content_epoch(state, udp_header.content_epoch, WD_CLIENT_CONTENT_OWNER_TILES);
    if (content_decision == ClientContentEpochDecision::Stale) [[unlikely]]
    {
        state.stats.udp_ignored_stale_epoch.fetch_add(1, std::memory_order_relaxed);
        return true;
    }
    if (content_decision == ClientContentEpochDecision::Advanced) [[unlikely]]
    {
        reassembler.reset();
    }

    const uint64_t packet_rx_ns = wd_now_ns();
    if (state.stream_config.performance_trace && udp_header.input_sequence) [[unlikely]]
    {
        wd_log_status("perf-tile-receive: sequence=%llu received_ns=%llu", (unsigned long long)udp_header.input_sequence,
                      (unsigned long long)packet_rx_ns);
    }
    const uint64_t prev_rx_ns = state.stats.last_udp_packet_rx_ns.exchange(packet_rx_ns, std::memory_order_relaxed);
    if (prev_rx_ns != 0 && packet_rx_ns >= prev_rx_ns) [[likely]]
    {
        const uint64_t interarrival_ns = packet_rx_ns - prev_rx_ns;
        batch.note_interarrival(interarrival_ns);

        const uint64_t prev_interarrival_ns = state.stats.last_udp_interarrival_ns.exchange(interarrival_ns, std::memory_order_relaxed);
        if (prev_interarrival_ns != 0) [[likely]]
        {
            const uint64_t jitter_ns =
                interarrival_ns > prev_interarrival_ns ? interarrival_ns - prev_interarrival_ns : prev_interarrival_ns - interarrival_ns;
            batch.note_jitter(jitter_ns);
        }
    }

    batch.note_udp_packet(packet_size);

    CompletedTile completed = reassembler.process_validated_packet(state, *parsed, packet_rx_ns);

    if (!completed.valid)
    {
        // A long run of fragments must not postpone an earlier ready tile.
        if (wakes.take_if_due(packet_rx_ns)) [[unlikely]]
        {
            state.render_wake.signal();
        }
        return true;
    }

    ClientDirtyRect dirty_rect{};
    bool            wake_render = false;
    {
        auto content_lock = lock_with_contention_sample(state.remote_content_mutex, batch);
        if (completed.content_epoch != state.remote_content_epoch || state.remote_content_owner != WD_CLIENT_CONTENT_OWNER_TILES)
            [[unlikely]]
        {
            reassembler.recycle_completed_tile_buffer(std::move(completed.tile_bytes));
            state.stats.udp_ignored_stale_epoch.fetch_add(1, std::memory_order_relaxed);
            return true;
        }

        if (!tile_upload_geometry(state, completed.tile_id, completed.tile_width, completed.tile_height, completed.tile_bytes, dirty_rect))
            [[unlikely]]
        {
            reassembler.recycle_completed_tile_buffer(std::move(completed.tile_bytes));
            state.stats.udp_ignored_invalid.fetch_add(1, std::memory_order_relaxed);
            state.stats.udp_invalid_blit.fetch_add(1, std::memory_order_relaxed);
            return true;
        }

        bool queued_direct          = false;
        bool presentation_satisfied = false;
        {
            auto             upload_lock     = lock_with_contention_sample(state.tile_present_mutex, batch);
            const bool       queue_was_empty = state.tile_present_queue.empty();
            ClientTileUpload upload;
            upload.rect                                   = dirty_rect;
            const auto ownership                          = wd_client_stream_ownership_snapshot(&state.stream_ownership);
            upload.ownership_epoch                        = client_tile_upload_epoch(ownership);
            upload.generation                             = completed.generation;
            upload.source_pitch                           = static_cast<uint32_t>(completed.tile_width) * WD_BYTES_PER_PIXEL;
            upload.pixels                                 = std::move(completed.tile_bytes);
            const ClientTilePresentPushResult push_result = state.tile_present_queue.push(std::move(upload));
            queued_direct                                 = push_result == ClientTilePresentPushResult::Queued;
            presentation_satisfied                        = push_result != ClientTilePresentPushResult::Rejected;
            if (queued_direct) [[likely]]
            {
                const uint64_t queue_depth = state.tile_present_queue.size();
                if (queue_was_empty || completed.input_sequence != 0)
                {
                    state.tile_burst_start_ns.store(completed.input_sequence ? 0 : completed.completed_timestamp_ns,
                                                    std::memory_order_relaxed);
                }
                state.pending_tile_upload_count.store(queue_depth, std::memory_order_release);
                batch.note_tile_present_queue_depth(queue_depth);
                wake_render = queue_was_empty || completed.input_sequence != 0;
            }
            else
            {
                completed.tile_bytes = std::move(upload.pixels);
            }
        }

        if (presentation_satisfied && !queued_direct) [[unlikely]]
        {
            /* A newer exact-rectangle upload is already queued. The older
             * completion is intentionally suppressed, but its storage still
             * belongs to the reassembler recycle pool. */
            reassembler.recycle_completed_tile_buffer(std::move(completed.tile_bytes));
        }
        else if (!queued_direct) [[unlikely]]
        {
            batch.note_tile_present_overflow();
            /* Bounded-queue overflow retains the old framebuffer path. It is
             * slower but lossless, so renderer backpressure cannot create a
             * visual hole or advance generations without presentable pixels. */
            {
                auto framebuffer_lock = lock_with_contention_sample(state.framebuffer_mutex, batch);
                if (!blit_tile_xrgb8888(state, completed.tile_width, completed.tile_bytes, dirty_rect)) [[unlikely]]
                {
                    reassembler.recycle_completed_tile_buffer(std::move(completed.tile_bytes));
                    state.stats.udp_ignored_invalid.fetch_add(1, std::memory_order_relaxed);
                    state.stats.udp_invalid_blit.fetch_add(1, std::memory_order_relaxed);
                    return true;
                }
            }
            reassembler.recycle_completed_tile_buffer(std::move(completed.tile_bytes));

            auto       dirty_lock      = lock_with_contention_sample(state.dirty_rect_mutex, batch);
            const bool dirty_was_empty = state.pending_dirty_tiles.dirty_tile_count() == 0;
            if (!state.pending_dirty_tiles.mark_rect(dirty_rect)) [[unlikely]]
            {
                state.stats.udp_ignored_invalid.fetch_add(1, std::memory_order_relaxed);
                state.stats.udp_invalid_dirty_grid.fetch_add(1, std::memory_order_relaxed);
                return true;
            }
            state.pending_dirty_rect_count.store(state.pending_dirty_tiles.dirty_tile_count(), std::memory_order_release);
            wake_render               = wake_render || dirty_was_empty;
        }

        {
            std::scoped_lock generation_retx_lock(state.generation_mutex, state.retx_mutex);
            if (mark_completed_base_generations(state, completed)) [[unlikely]]
            {
                // Wake even if ordinary updates were already waiting. Keep the
                // target live until the renderer commits this batch.
                wake_render |= !state.pending_repair_present.exchange(true, std::memory_order_release);
            }
        }

        if (completed.input_sequence != 0)
            wake_render |= !state.pending_input_present.exchange(true, std::memory_order_release);
        if (completed.completed_timestamp_ns != 0)
        {
            std::lock_guard<std::mutex> present_lock(state.present_mutex);
            uint64_t                    completion_id = state.next_tile_completion_id++;
            if (completion_id == 0) [[unlikely]]
            {
                completion_id = state.next_tile_completion_id++;
            }
            for_each_completed_base_tile(state, completed, [&](uint16_t base_id) {
                if (base_id >= state.pending_tile_telemetry.size()) [[unlikely]]
                {
                    return;
                }
                ClientPendingTileTelemetry& telemetry = state.pending_tile_telemetry[base_id];
                if (completed.generation >= telemetry.generation)
                {
                    telemetry.completion_id  = completion_id;
                    telemetry.content_epoch  = completed.content_epoch;
                    telemetry.generation     = completed.generation;
                    telemetry.completed_ns   = completed.completed_timestamp_ns;
                    telemetry.input_sequence = completed.input_sequence;
                }
            });
        }
    }

    const bool     has_assembly_sample = completed.first_packet_ns != 0 && completed.completed_timestamp_ns >= completed.first_packet_ns;
    const uint64_t assembly_ns         = has_assembly_sample ? completed.completed_timestamp_ns - completed.first_packet_ns : 0;
    batch.note_completed_tile(completed.compressed_size, completed.packet_count, has_assembly_sample, assembly_ns);
    if (wake_render)
    {
        wakes.request(completed.completed_timestamp_ns);
    }
    if (wakes.take_if_due(completed.completed_timestamp_ns)) [[unlikely]]
    {
        state.render_wake.signal();
    }
    return true;
}

struct AsyncUdpDrainContext {
    ClientState*             state       = nullptr;
    TileReassembler*         reassembler = nullptr;
    ClientReceiveStatsBatch* stats_batch = nullptr;
    ClientTileWakeBatch      wakes;
};

bool handle_async_udp_packet(void* userdata, const uint8_t* packet, size_t packet_size) {
    auto* ctx = static_cast<AsyncUdpDrainContext*>(userdata);
    if (!ctx || !ctx->state || !ctx->reassembler || !ctx->stats_batch) [[unlikely]]
    {
        return false;
    }
    if (client_has_pending_server_config(*ctx->state)) [[unlikely]]
    {
        return true;
    }
    return process_udp_datagram(*ctx->state, *ctx->reassembler, *ctx->stats_batch, ctx->wakes, packet, packet_size);
}

void publish_receive_stats_batch(ClientState& state, const ClientReceiveStatsBatch& batch) {
    if (batch.udp_packets_rx != 0)
    {
        state.stats.udp_packets_rx.fetch_add(batch.udp_packets_rx, std::memory_order_relaxed);
        state.stats.udp_bytes_rx.fetch_add(batch.udp_bytes_rx, std::memory_order_relaxed);
    }
    if (batch.udp_interarrival_samples != 0)
    {
        state.stats.udp_interarrival_samples.fetch_add(batch.udp_interarrival_samples, std::memory_order_relaxed);
        state.stats.udp_interarrival_sum_ns.fetch_add(batch.udp_interarrival_sum_ns, std::memory_order_relaxed);
        record_atomic_max(state.stats.udp_interarrival_max_ns, batch.udp_interarrival_max_ns);
    }
    if (batch.udp_interarrival_jitter_samples != 0)
    {
        state.stats.udp_interarrival_jitter_samples.fetch_add(batch.udp_interarrival_jitter_samples, std::memory_order_relaxed);
        state.stats.udp_interarrival_jitter_sum_ns.fetch_add(batch.udp_interarrival_jitter_sum_ns, std::memory_order_relaxed);
    }
    if (batch.tile_assembly_samples != 0)
    {
        state.stats.tile_assembly_samples.fetch_add(batch.tile_assembly_samples, std::memory_order_relaxed);
        state.stats.tile_assembly_sum_ns.fetch_add(batch.tile_assembly_sum_ns, std::memory_order_relaxed);
    }
    if (batch.udp_tiles_completed != 0)
    {
        state.stats.udp_completed_compressed_bytes.fetch_add(batch.udp_completed_compressed_bytes, std::memory_order_relaxed);
        state.stats.udp_completed_packets.fetch_add(batch.udp_completed_packets, std::memory_order_relaxed);
        state.stats.udp_tiles_completed.fetch_add(batch.udp_tiles_completed, std::memory_order_relaxed);
    }
    if (batch.tile_present_overflow_fallbacks != 0)
    {
        state.stats.tile_present_overflow_fallbacks.fetch_add(batch.tile_present_overflow_fallbacks, std::memory_order_relaxed);
    }
    if (batch.tile_present_queue_depth_max != 0)
    {
        record_atomic_max(state.stats.tile_present_queue_depth_max, batch.tile_present_queue_depth_max);
    }
    if (batch.lock_wait_samples != 0)
    {
        state.stats.lock_wait_samples.fetch_add(batch.lock_wait_samples, std::memory_order_relaxed);
        state.stats.lock_wait_sum_ns.fetch_add(batch.lock_wait_sum_ns, std::memory_order_relaxed);
        record_atomic_max(state.stats.lock_wait_max_ns, batch.lock_wait_max_ns);
    }
}

void recycle_presented_tile_buffers(ClientState& state, TileReassembler& reassembler) {
    std::vector<std::vector<uint8_t>> recycled;
    {
        std::lock_guard<std::mutex> recycle_lock(state.tile_present_recycle_mutex);
        recycled.swap(state.tile_present_recycled_buffers);
    }
    for (auto& pixels : recycled)
    {
        reassembler.recycle_completed_tile_buffer(std::move(pixels));
    }
}

bool drain_udp(ClientState& state, TileReassembler& reassembler) {
    std::lock_guard<std::mutex> processing_lock(state.udp_processing_mutex);
    recycle_presented_tile_buffers(state, reassembler);
    if (!state.session.udp_receiver) [[unlikely]]
    {
        return false;
    }

    ClientReceiveStatsBatch stats_batch{};
    AsyncUdpDrainContext    ctx{&state, &reassembler, &stats_batch, ClientTileWakeBatch(WD_CLIENT_TILE_WAKE_MAX_NS)};
    bool                    ok;
#if WD_SECURITY_BACKEND_BUILT
    if (state.session.secure)
    {
        auto receive = [](void* context, int fd, const wd_endpoint& source, uint8_t* wire, size_t size) {
            auto&          session = *static_cast<AsyncUdpDrainContext*>(context)->state;
            const uint8_t* plain   = nullptr;
            size_t         bytes   = 0;
            return !client_open_secure_tile(session, fd, source, wire, size, plain, bytes) ||
                   handle_async_udp_packet(context, plain, bytes);
        };
        ok = client_async_udp_receiver_drain_from(state.session.udp_receiver, &ctx, receive, WD_CLIENT_UDP_DRAIN_BATCH);
    }
    else
#endif
        ok = client_async_udp_receiver_drain(state.session.udp_receiver, &ctx, handle_async_udp_packet, WD_CLIENT_UDP_DRAIN_BATCH);
    // Always flush a short or interrupted drain, including a single packet.
    if (ctx.wakes.take())
    {
        state.render_wake.signal();
    }
    publish_receive_stats_batch(state, stats_batch);
    client_reap_async_udp_receives(state);
    return ok;
}

uint64_t client_udp_next_deadline_ns(ClientState& state, const TileReassembler& reassembler, uint64_t now_ns) {
    uint64_t deadline_ns = now_ns + WD_CLIENT_MAX_IDLE_WAIT_NS;

    const uint64_t reassembly_deadline_ns = reassembler.next_expiry_deadline_ns(state);
    if (reassembly_deadline_ns != 0 && reassembly_deadline_ns < deadline_ns)
    {
        deadline_ns = reassembly_deadline_ns;
    }
    if (state.next_summary_promote_ns == 0 || state.next_summary_promote_ns <= now_ns)
    {
        deadline_ns = now_ns;
    }
    else if (state.next_summary_promote_ns < deadline_ns)
    {
        deadline_ns = state.next_summary_promote_ns;
    }

    {
        std::lock_guard<std::mutex> retx_lock(state.retx_mutex);
        deadline_ns = std::min(deadline_ns, std::max(now_ns, state.retx_queue.next_ns()));
    }
    return deadline_ns;
}

} // namespace

ClientReceiveState* client_receive_state_create(ClientState& state) {
    auto* receive_state = new (std::nothrow) ClientReceiveState();
    if (receive_state) [[likely]]
    {
        receive_state->observed_config_generation = state.client_config_generation.load(std::memory_order_acquire);
    }
    state.session.tile_receiver = receive_state;
    return receive_state;
}

void client_receive_state_destroy(ClientReceiveState* receive_state) {
    delete receive_state;
}

bool client_receive_tcp_tile(ClientState& state, const uint8_t* data, uint32_t size) {
    if (!state.session.tcp_tiles || !state.session.tile_receiver || !wd_tcp_tile_valid(data, size)) [[unlikely]]
        return false;
    std::lock_guard<std::mutex> processing_lock(state.udp_processing_mutex);
    auto& reassembler = state.session.tile_receiver->reassembler;
    recycle_presented_tile_buffers(state, reassembler);
    ClientReceiveStatsBatch stats{};
    AsyncUdpDrainContext ctx{&state, &reassembler, &stats, ClientTileWakeBatch(WD_CLIENT_TILE_WAKE_MAX_NS)};
    const bool ok = handle_async_udp_packet(&ctx, data, size);
    if (ctx.wakes.take())
        state.render_wake.signal();
    publish_receive_stats_batch(state, stats);
    return ok;
}

bool client_receive_udp_paused(ClientState& state) {
    return state.session.tcp_tiles || client_has_pending_server_config(state);
}

bool client_receive_udp_service(ClientState& state, ClientReceiveState& receive_state) {
    const uint64_t current_generation = state.client_config_generation.load(std::memory_order_acquire);
    if (current_generation != receive_state.observed_config_generation) [[unlikely]]
    {
        receive_state.reassembler.reset();
        receive_state.observed_config_generation = current_generation;
    }

    if (client_receive_udp_paused(state))
    {
        return true;
    }

    if (!drain_udp(state, receive_state.reassembler)) [[unlikely]]
    {
        return false;
    }

    {
        std::lock_guard<std::mutex> processing_lock(state.udp_processing_mutex);
        receive_state.reassembler.expire_stale_entries(state);
    }

    const uint64_t now_ns = wd_now_ns();
    if (state.next_summary_promote_ns == 0 || now_ns >= state.next_summary_promote_ns)
    {
        client_promote_deferred_summary_retransmits(state);
        state.next_summary_promote_ns = now_ns + WD_CLIENT_SUMMARY_PROMOTE_INTERVAL_NS;
    }

    if (!client_flush_retransmit_requests(state)) [[unlikely]]
    {
        WD_LOG_ERROR("failed to send retransmit request");
        return false;
    }
    return true;
}

uint64_t client_receive_udp_deadline_ns(ClientState& state, const ClientReceiveState& receive_state, uint64_t now_ns) {
    if (client_has_pending_server_config(state))
    {
        return now_ns + WD_CLIENT_CONFIG_SYNC_WAIT_NS;
    }
    if (state.session.tcp_tiles)
        return now_ns + WD_CLIENT_MAX_IDLE_WAIT_NS;
    return client_udp_next_deadline_ns(state, receive_state.reassembler, now_ns);
}

} // namespace waydisplay
