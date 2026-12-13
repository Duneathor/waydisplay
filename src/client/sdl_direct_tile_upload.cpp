#include "sdl_direct_tile_upload.hpp"

#include "client_state.hpp"
#include "tile_recovery_image.hpp"
#include "tile_upload_epoch.hpp"
#include "waydisplay/wd_time.h"

#include <SDL3/SDL.h>
#include <algorithm>
#include <atomic>
#include <mutex>

namespace waydisplay {
namespace {

void record_atomic_max_local(std::atomic<uint64_t>& value, uint64_t sample) {
    uint64_t current = value.load(std::memory_order_relaxed);
    while (sample > current && !value.compare_exchange_weak(current, sample, std::memory_order_relaxed, std::memory_order_relaxed))
    {
    }
}

void collect_base_tile_ids_for_rects(const wd_server_config_payload& config, const std::vector<ClientDirtyRect>& rects,
                                     std::vector<uint16_t>& out_tile_ids) {
    out_tile_ids.clear();
    if (config.tile_width == 0 || config.tile_height == 0 || config.total_tiles == 0)
    {
        return;
    }

    for (const ClientDirtyRect& rect : rects)
    {
        if (rect.w == 0 || rect.h == 0 || rect.x >= config.width || rect.y >= config.height)
        {
            continue;
        }
        const uint32_t right  = std::min<uint32_t>(config.width, static_cast<uint32_t>(rect.x) + rect.w);
        const uint32_t bottom = std::min<uint32_t>(config.height, static_cast<uint32_t>(rect.y) + rect.h);
        const uint32_t bx0    = rect.x / config.tile_width;
        const uint32_t by0    = rect.y / config.tile_height;
        const uint32_t bx1    = (right - 1u) / config.tile_width;
        const uint32_t by1    = (bottom - 1u) / config.tile_height;
        for (uint32_t by = by0; by <= by1 && by < config.tiles_y; ++by)
        {
            for (uint32_t bx = bx0; bx <= bx1 && bx < config.tiles_x; ++bx)
            {
                const uint32_t base_id = by * static_cast<uint32_t>(config.tiles_x) + bx;
                if (base_id < config.total_tiles)
                {
                    out_tile_ids.push_back(static_cast<uint16_t>(base_id));
                }
            }
        }
    }
}

} // namespace

void ClientTilePresentation::claim(ClientState& state, bool full) {
    // The receive path holds this lock through queue insertion, generation
    // publication and telemetry publication. Never hold it across SDL calls.
    std::lock_guard<std::mutex> content_lock(state.remote_content_mutex);
    std::scoped_lock locks(state.dirty_rect_mutex, state.tile_present_mutex, state.generation_mutex, state.present_mutex);
    ownership = wd_client_stream_ownership_snapshot(&state.stream_ownership);
    uploads.clear();
    dirty_rects.clear();
    generations.clear();
    telemetry.clear();
    state.tile_present_queue.drain(uploads);
    state.pending_tile_upload_count.store(0, std::memory_order_release);
    if (ownership.owner != WD_CLIENT_CONTENT_OWNER_TILES)
    {
        return;
    }
    if (full)
    {
        state.pending_dirty_tiles.clear();
        claim_all_pending_tile_generations(state.pending_present_generation, state.presented_generation, generations);
    }
    else
    {
        state.pending_dirty_tiles.take_rects(dirty_rects);
        direct_rects.clear();
        for (const auto& upload : uploads)
        {
            if (upload.valid() && client_tile_upload_matches_ownership(upload, ownership))
            {
                direct_rects.push_back(upload.rect);
            }
        }
        direct_rects.insert(direct_rects.end(), dirty_rects.begin(), dirty_rects.end());
        collect_base_tile_ids_for_rects(state.config, direct_rects, tile_ids);
        claim_pending_tile_generations(state.pending_present_generation, state.presented_generation, tile_ids, generations);
    }
    state.pending_dirty_rect_count.store(0, std::memory_order_release);
    if (!generations.empty())
    {
        claim_tile_present_telemetry(state.pending_tile_telemetry, generations, state.remote_content_epoch, wd_now_ns(), telemetry);
    }
}

void ClientTilePresentation::finish(ClientState& state, bool presented) {
    if (generations.empty())
    {
        return;
    }
    std::lock_guard<std::mutex> content_lock(state.remote_content_mutex);
    std::scoped_lock locks(state.generation_mutex, state.present_mutex);
    if (!wd_client_stream_ownership_is_current(&state.stream_ownership, ownership.epoch, ownership.owner))
    {
        return;
    }
    if (!presented)
    {
        requeue_tile_generation_updates(state.pending_present_generation, generations);
        return;
    }
    commit_tile_generation_updates(state.presented_generation, generations);
    commit_tile_present_telemetry(state.pending_tile_telemetry, generations, telemetry.content_epoch);
}

bool upload_completed_tiles_direct(ClientState& state, SDL_Texture* texture, std::vector<ClientTileUpload>& uploads,
                                   std::vector<ClientDirtyRect>& uploaded_rects) {
    uploaded_rects.clear();
    if (uploads.empty())
    {
        return true;
    }
    if (!texture)
    {
        return false;
    }

    uint64_t   direct_present_count = 0;
    uint64_t   lock_wait_samples    = 0;
    uint64_t   lock_wait_sum_ns     = 0;
    uint64_t   lock_wait_max_ns     = 0;
    const auto publish_batch        = [&]() {
        if (direct_present_count != 0)
        {
            state.stats.tile_present_direct.fetch_add(direct_present_count, std::memory_order_relaxed);
        }
        if (lock_wait_samples != 0)
        {
            state.stats.lock_wait_samples.fetch_add(lock_wait_samples, std::memory_order_relaxed);
            state.stats.lock_wait_sum_ns.fetch_add(lock_wait_sum_ns, std::memory_order_relaxed);
            record_atomic_max_local(state.stats.lock_wait_max_ns, lock_wait_max_ns);
        }
    };

    const auto ownership = wd_client_stream_ownership_snapshot(&state.stream_ownership);
    for (ClientTileUpload& upload : uploads)
    {
        if (!upload.valid() || !client_tile_upload_matches_ownership(upload, ownership))
        {
            continue;
        }

        SDL_Rect rect{static_cast<int>(upload.rect.x), static_cast<int>(upload.rect.y), static_cast<int>(upload.rect.w),
                      static_cast<int>(upload.rect.h)};
        if (!SDL_UpdateTexture(texture, &rect, upload.pixels.data(), static_cast<int>(upload.source_pitch)))
        {
            publish_batch();
            return false;
        }
        ++direct_present_count;

        {
            std::unique_lock<std::mutex> framebuffer_lock(state.framebuffer_mutex, std::defer_lock);
            if (!framebuffer_lock.try_lock())
            {
                const uint64_t lock_started_ns = wd_now_ns();
                framebuffer_lock.lock();
                const uint64_t wait_ns = wd_now_ns() - lock_started_ns;
                ++lock_wait_samples;
                lock_wait_sum_ns += wait_ns;
                lock_wait_max_ns = std::max(lock_wait_max_ns, wait_ns);
            }
            if (!client_apply_tile_upload_to_recovery(state.framebuffer, state.config.width, state.config.height, upload))
            {
                publish_batch();
                return false;
            }
        }
        uploaded_rects.push_back(upload.rect);
    }
    publish_batch();
    return true;
}

void recycle_direct_tile_upload_buffers(ClientState& state, std::vector<ClientTileUpload>& uploads) {
    std::lock_guard<std::mutex> recycle_lock(state.tile_present_recycle_mutex);
    for (ClientTileUpload& upload : uploads)
    {
        if (!upload.pixels.empty())
        {
            state.tile_present_recycled_buffers.push_back(std::move(upload.pixels));
        }
    }
}

} // namespace waydisplay
