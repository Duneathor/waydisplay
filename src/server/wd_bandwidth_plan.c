#include "wd_bandwidth_plan.h"

#include "waydisplay/wd_config.h"

#include <limits.h>
#include <string.h>

uint64_t wd_bandwidth_clamp_link_rate(uint64_t bytes_per_second) {
    if (bytes_per_second == 0)
    {
        bytes_per_second = WD_UDP_RATE_DEFAULT_BYTES_PER_SECOND;
    }

    if (bytes_per_second < WD_UDP_RATE_MIN_BYTES_PER_SECOND)
    {
        bytes_per_second = WD_UDP_RATE_MIN_BYTES_PER_SECOND;
    }

    if (bytes_per_second > WD_UDP_RATE_MAX_BYTES_PER_SECOND)
    {
        bytes_per_second = WD_UDP_RATE_MAX_BYTES_PER_SECOND;
    }

    return bytes_per_second;
}

uint64_t wd_bandwidth_session_rate(uint64_t measured_bytes_per_second, uint32_t cap_kib) {
    const uint64_t measured = wd_bandwidth_clamp_link_rate(measured_bytes_per_second);
    const uint64_t cap      = wd_bandwidth_clamp_link_rate((uint64_t)cap_kib * 1024u);
    return cap_kib && cap < measured ? cap : measured;
}

bool wd_audio_limit_for_rate(uint64_t rate, bool requested, bool forced) {
    return requested && !forced && rate < WD_AUDIO_AUTO_MIN_BYTES_PER_SECOND;
}

uint64_t wd_tcp_tile_queue_limit(uint64_t rate) {
    const uint64_t ceiling     = WD_SERVER_CONTROL_TX_PENDING_BYTES / 8u;
    const uint64_t floor_bytes = WD_WIRE_TILE_MAX_WIDTH * WD_WIRE_TILE_MAX_HEIGHT * WD_BYTES_PER_PIXEL + 128u;
    uint64_t       limit       = rate / 10u;
    return limit < floor_bytes ? floor_bytes : (limit > ceiling ? ceiling : limit);
}

uint64_t wd_tcp_tile_estimate(uint64_t previous, uint64_t delivered, bool budget_limited, bool backlogged, uint32_t cap_kib) {
    // Delivery samples cover one second. Idle desktops give no capacity signal.
    uint64_t rate = wd_bandwidth_clamp_link_rate(previous);
    if (backlogged && delivered < rate / 2u)
        rate = (3u * rate + delivered * 4u / 3u) / 4u;
    // A drained token bucket alone says nothing about TCP congestion.
    // Probe faster only when the receiver confirms most of the tile budget.
    else if (!backlogged && delivered >= rate * 3u / 5u)
        rate += budget_limited ? rate : rate / 8u;
    return wd_bandwidth_session_rate(rate, cap_kib);
}

static uint64_t wd_percent_of_u64(uint64_t value, uint32_t percent) {
    const uint64_t whole = value / 100u;
    const uint64_t rem   = value % 100u;
    return whole * percent + (rem * percent) / 100u;
}

uint32_t wd_bandwidth_video_target_kib(uint64_t allocation_bytes_per_second, uint32_t requested_kib_per_second) {
    const uint32_t target = requested_kib_per_second ? requested_kib_per_second : WD_VIDEO_DEFAULT_BITRATE_KIB_PER_SECOND;
    if (!allocation_bytes_per_second)
    {
        return target;
    }
    const uint64_t ceiling = allocation_bytes_per_second / 1024u;
    if (!ceiling)
    {
        return 1; /* Encoder configuration is expressed in whole KiB/s. */
    }
    return target < ceiling ? target : (uint32_t)ceiling;
}

uint64_t wd_bandwidth_audio_wire_bytes_per_second(uint32_t bitrate_bits_per_second) {
    if (bitrate_bits_per_second == 0)
    {
        return 0;
    }

    const uint64_t payload = ((uint64_t)bitrate_bits_per_second + 7u) / 8u;
    return payload + wd_percent_of_u64(payload, WD_BANDWIDTH_AUDIO_TRANSPORT_ALLOWANCE_PERCENT);
}

uint32_t wd_bandwidth_audio_select_bitrate(uint64_t link_bytes_per_second, uint32_t preferred_bitrate_bits_per_second,
                                           uint32_t minimum_bitrate_bits_per_second) {
    if (link_bytes_per_second == 0 || preferred_bitrate_bits_per_second == 0 || minimum_bitrate_bits_per_second == 0 ||
        minimum_bitrate_bits_per_second > preferred_bitrate_bits_per_second)
    {
        return 0;
    }

    const uint64_t cap = wd_percent_of_u64(link_bytes_per_second, WD_BANDWIDTH_AUDIO_PERCENT);
    if (wd_bandwidth_audio_wire_bytes_per_second(minimum_bitrate_bits_per_second) > cap)
    {
        return 0;
    }
    if (wd_bandwidth_audio_wire_bytes_per_second(preferred_bitrate_bits_per_second) <= cap)
    {
        return preferred_bitrate_bits_per_second;
    }

    const uint64_t    allowance                = 100u + WD_BANDWIDTH_AUDIO_TRANSPORT_ALLOWANCE_PERCENT;
    const __uint128_t scaled_cap               = (__uint128_t)cap * 100u;
    uint64_t          payload_bytes_per_second = allowance != 0 ? (uint64_t)(scaled_cap / allowance) : 0;
    uint64_t          selected                 = payload_bytes_per_second > UINT32_MAX / 8u ? UINT32_MAX : payload_bytes_per_second * 8u;
    if (selected > preferred_bitrate_bits_per_second)
    {
        selected = preferred_bitrate_bits_per_second;
    }
    selected -= selected % 1000u;
    while (selected >= minimum_bitrate_bits_per_second && wd_bandwidth_audio_wire_bytes_per_second((uint32_t)selected) > cap)
    {
        selected = selected >= 1000u ? selected - 1000u : 0;
    }
    return selected >= minimum_bitrate_bits_per_second ? (uint32_t)selected : 0;
}

struct wd_bandwidth_plan wd_bandwidth_plan_build(uint64_t link_bytes_per_second, enum wd_bandwidth_mode mode, bool audio_enabled,
                                                 uint32_t audio_bitrate_bits_per_second) {
    struct wd_bandwidth_plan plan;
    memset(&plan, 0, sizeof(plan));

    plan.link_bytes_per_second      = link_bytes_per_second;
    plan.overhead_bytes_per_second  = wd_percent_of_u64(link_bytes_per_second, WD_BANDWIDTH_OVERHEAD_PERCENT);
    plan.control_bytes_per_second   = wd_percent_of_u64(link_bytes_per_second, WD_BANDWIDTH_CONTROL_PERCENT);
    plan.audio_cap_bytes_per_second = wd_percent_of_u64(link_bytes_per_second, WD_BANDWIDTH_AUDIO_PERCENT);

    if (audio_enabled)
    {
        const uint64_t required              = wd_bandwidth_audio_wire_bytes_per_second(audio_bitrate_bits_per_second);
        plan.audio_required_bytes_per_second = required;
        plan.audio_reserved_bytes_per_second = required < plan.audio_cap_bytes_per_second ? required : plan.audio_cap_bytes_per_second;
    }

    if (mode == WD_BANDWIDTH_MODE_VIDEO)
    {
        plan.video_bytes_per_second = wd_percent_of_u64(link_bytes_per_second, WD_BANDWIDTH_VIDEO_PERCENT);
    }
    else
    {
        plan.fresh_tile_bytes_per_second = wd_percent_of_u64(link_bytes_per_second, WD_BANDWIDTH_TILE_FRESH_PERCENT);
        plan.repair_bytes_per_second     = wd_percent_of_u64(link_bytes_per_second, WD_BANDWIDTH_TILE_REPAIR_PERCENT);
    }

    return plan;
}

uint64_t wd_bandwidth_plan_media_bytes(const struct wd_bandwidth_plan* plan, enum wd_bandwidth_mode mode) {
    if (!plan)
    {
        return 0;
    }
    if (mode == WD_BANDWIDTH_MODE_VIDEO)
    {
        return plan->video_bytes_per_second;
    }
    if (mode == WD_BANDWIDTH_MODE_TILES)
    {
        return plan->fresh_tile_bytes_per_second + plan->repair_bytes_per_second;
    }
    return 0;
}

bool wd_bandwidth_plan_is_valid(const struct wd_bandwidth_plan* plan, enum wd_bandwidth_mode mode) {
    if (!plan || (mode != WD_BANDWIDTH_MODE_TILES && mode != WD_BANDWIDTH_MODE_VIDEO) ||
        plan->audio_reserved_bytes_per_second > plan->audio_cap_bytes_per_second ||
        plan->audio_reserved_bytes_per_second != plan->audio_required_bytes_per_second)
    {
        return false;
    }

    __uint128_t allocated =
        (__uint128_t)plan->overhead_bytes_per_second + plan->control_bytes_per_second + plan->audio_cap_bytes_per_second;
    if (mode == WD_BANDWIDTH_MODE_VIDEO)
    {
        allocated += plan->video_bytes_per_second;
    }
    else
    {
        allocated += (__uint128_t)plan->fresh_tile_bytes_per_second + plan->repair_bytes_per_second;
    }
    return allocated <= plan->link_bytes_per_second;
}

void wd_bandwidth_bucket_reset(struct wd_bandwidth_bucket* bucket) {
    if (!bucket)
    {
        return;
    }
    bucket->tokens         = 0.0;
    bucket->last_refill_ns = 0;
}

uint64_t wd_bandwidth_bucket_available(struct wd_bandwidth_bucket* bucket, uint64_t rate_bytes_per_second, uint64_t burst_bytes,
                                       uint64_t now_ns) {
    if (!bucket)
    {
        return UINT64_MAX;
    }
    if (rate_bytes_per_second == 0 || burst_bytes == 0)
    {
        return 0;
    }
    if (bucket->last_refill_ns == 0 || now_ns < bucket->last_refill_ns)
    {
        bucket->last_refill_ns = now_ns;
        bucket->tokens         = 0.0;
        return 0;
    }

    const uint64_t elapsed_ns = now_ns - bucket->last_refill_ns;
    bucket->last_refill_ns    = now_ns;
    bucket->tokens += ((double)elapsed_ns / 1000000000.0) * (double)rate_bytes_per_second;
    if (bucket->tokens > (double)burst_bytes)
    {
        bucket->tokens = (double)burst_bytes;
    }
    return bucket->tokens >= (double)UINT64_MAX ? UINT64_MAX : (uint64_t)bucket->tokens;
}

uint64_t wd_bandwidth_bucket_consume(struct wd_bandwidth_bucket* bucket, uint64_t bytes) {
    if (!bucket || bytes == 0)
    {
        return 0;
    }
    const uint64_t available = bucket->tokens <= 0.0 ? 0 : (bucket->tokens >= (double)UINT64_MAX ? UINT64_MAX : (uint64_t)bucket->tokens);
    const uint64_t consumed  = bytes < available ? bytes : available;
    bucket->tokens -= (double)consumed;
    if (bucket->tokens < 0.0)
    {
        bucket->tokens = 0.0;
    }
    return consumed;
}

void wd_bandwidth_bucket_refund(struct wd_bandwidth_bucket* bucket, uint64_t bytes, uint64_t burst_bytes) {
    if (!bucket || bytes == 0 || burst_bytes == 0)
    {
        return;
    }
    bucket->tokens += (double)bytes;
    if (bucket->tokens > (double)burst_bytes)
    {
        bucket->tokens = (double)burst_bytes;
    }
}
