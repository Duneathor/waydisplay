#include "waydisplay/wd_config.h"
#include "wd_bandwidth_plan.h"

#include <cstdint>
#include <cstdio>

namespace {
int failures = 0;
#define CHECK(expr)                                                                                                                        \
    do                                                                                                                                     \
    {                                                                                                                                      \
        if (!(expr))                                                                                                                       \
        {                                                                                                                                  \
            std::fprintf(stderr, "CHECK failed: %s:%d: %s\n", __FILE__, __LINE__, #expr);                                                  \
            ++failures;                                                                                                                    \
        }                                                                                                                                  \
    } while (0)

uint64_t pct(uint64_t value, uint32_t percent) {
    return (value / 100u) * percent + ((value % 100u) * percent) / 100u;
}
} // namespace

int main() {
    CHECK(wd_audio_limit_for_rate(999999, true, false));
    CHECK(!wd_audio_limit_for_rate(1000000, true, false));
    CHECK(!wd_audio_limit_for_rate(999999, true, true));
    CHECK(!wd_audio_limit_for_rate(999999, false, false));
    CHECK(wd_audio_limit_for_rate(wd_bandwidth_session_rate(10000000, 512), true, false));
    constexpr uint64_t initial = 1024u * 1024u;
    CHECK(wd_tcp_tile_estimate(initial, 0, false, false, 0) == initial);
    CHECK(wd_tcp_tile_estimate(initial, 2048, true, true, 0) < initial);
    CHECK(wd_tcp_tile_estimate(initial, initial, true, true, 0) == initial);
    CHECK(wd_tcp_tile_estimate(initial, initial, true, false, 512) == initial / 2);
    CHECK(wd_tcp_tile_estimate(initial, initial / 3, true, false, 0) == initial);
    CHECK(wd_tcp_tile_estimate(initial, initial, false, false, 0) == initial + initial / 8);
    uint64_t estimate = initial;
    for (int i = 0; i < 3; ++i)
        estimate = wd_tcp_tile_estimate(estimate, estimate * 3 / 4, true, false, 0);
    CHECK(estimate == initial * 8);
    CHECK(wd_tcp_tile_queue_limit(1) > 32768);
    CHECK(wd_tcp_tile_queue_limit(initial) == initial / 10);
    CHECK(wd_tcp_tile_queue_limit(UINT64_MAX) == WD_SERVER_CONTROL_TX_PENDING_BYTES / 8);
    constexpr uint64_t link = 12399ull * 1024ull;

    const auto video = wd_bandwidth_plan_build(link, WD_BANDWIDTH_MODE_VIDEO, true, 128000u);
    CHECK(wd_bandwidth_plan_is_valid(&video, WD_BANDWIDTH_MODE_VIDEO));
    CHECK(video.video_bytes_per_second == pct(link, 75u));
    CHECK(video.control_bytes_per_second == pct(link, 10u));
    CHECK(video.audio_cap_bytes_per_second == pct(link, 10u));
    CHECK(video.overhead_bytes_per_second == pct(link, 5u));
    CHECK(video.audio_required_bytes_per_second > 128000u / 8u);
    CHECK(video.audio_reserved_bytes_per_second == video.audio_required_bytes_per_second);
    CHECK(video.audio_reserved_bytes_per_second < video.audio_cap_bytes_per_second);
    CHECK(wd_bandwidth_plan_media_bytes(&video, WD_BANDWIDTH_MODE_VIDEO) == video.video_bytes_per_second);

    CHECK(wd_bandwidth_video_target_kib(video.video_bytes_per_second, 0) == WD_VIDEO_DEFAULT_BITRATE_KIB_PER_SECOND);
    CHECK(wd_bandwidth_video_target_kib(video.video_bytes_per_second, 2000) == 2000);
    CHECK(wd_bandwidth_video_target_kib(3200ull * 1024, 8192) == 3200);
    CHECK(wd_bandwidth_video_target_kib(0, 3500) == 3500);
    CHECK(wd_bandwidth_video_target_kib(UINT64_MAX, UINT32_MAX) == UINT32_MAX);
    CHECK(wd_bandwidth_video_target_kib(1023, 0) == 1);

    const auto tiles = wd_bandwidth_plan_build(link, WD_BANDWIDTH_MODE_TILES, true, 128000u);
    CHECK(wd_bandwidth_plan_is_valid(&tiles, WD_BANDWIDTH_MODE_TILES));
    CHECK(tiles.fresh_tile_bytes_per_second == pct(link, 70u));
    CHECK(tiles.repair_bytes_per_second == pct(link, 5u));
    const uint64_t tile_media         = wd_bandwidth_plan_media_bytes(&tiles, WD_BANDWIDTH_MODE_TILES);
    const uint64_t nominal_tile_media = pct(link, 75u);
    CHECK(tile_media <= nominal_tile_media);
    CHECK(nominal_tile_media - tile_media <= 1u);

    const auto slow = wd_bandwidth_plan_build(64u * 1024u, WD_BANDWIDTH_MODE_VIDEO, true, 128000u);
    CHECK(!wd_bandwidth_plan_is_valid(&slow, WD_BANDWIDTH_MODE_VIDEO));
    CHECK(slow.audio_required_bytes_per_second > slow.audio_cap_bytes_per_second);
    CHECK(slow.audio_reserved_bytes_per_second == slow.audio_cap_bytes_per_second);

    const uint32_t slow_bitrate = wd_bandwidth_audio_select_bitrate(64u * 1024u, WD_AUDIO_BITRATE_DEFAULT, WD_AUDIO_BITRATE_MIN);
    CHECK(slow_bitrate >= WD_AUDIO_BITRATE_MIN && slow_bitrate < WD_AUDIO_BITRATE_DEFAULT);
    const auto slow_fitted = wd_bandwidth_plan_build(64u * 1024u, WD_BANDWIDTH_MODE_VIDEO, true, slow_bitrate);
    CHECK(wd_bandwidth_plan_is_valid(&slow_fitted, WD_BANDWIDTH_MODE_VIDEO));
    CHECK(slow_fitted.audio_required_bytes_per_second <= slow_fitted.audio_cap_bytes_per_second);
    CHECK(wd_bandwidth_audio_select_bitrate(24u * 1024u, WD_AUDIO_BITRATE_DEFAULT, WD_AUDIO_BITRATE_MIN) == 0);

    const auto silent = wd_bandwidth_plan_build(link, WD_BANDWIDTH_MODE_TILES, false, 0);
    CHECK(silent.audio_reserved_bytes_per_second == 0);

    const uint64_t odd_links[] = {1u, 99u, 101u, 100003u, UINT64_C(123456789)};
    for (uint64_t odd_link : odd_links)
    {
        const uint32_t odd_bitrate = wd_bandwidth_audio_select_bitrate(odd_link, WD_AUDIO_BITRATE_DEFAULT, WD_AUDIO_BITRATE_MIN);
        const bool     odd_audio   = odd_bitrate != 0;
        const auto     odd_video   = wd_bandwidth_plan_build(odd_link, WD_BANDWIDTH_MODE_VIDEO, odd_audio, odd_bitrate);
        const auto     odd_tiles   = wd_bandwidth_plan_build(odd_link, WD_BANDWIDTH_MODE_TILES, odd_audio, odd_bitrate);
        CHECK(wd_bandwidth_plan_is_valid(&odd_video, WD_BANDWIDTH_MODE_VIDEO));
        CHECK(wd_bandwidth_plan_is_valid(&odd_tiles, WD_BANDWIDTH_MODE_TILES));
        CHECK(odd_video.video_bytes_per_second + odd_video.audio_cap_bytes_per_second + odd_video.control_bytes_per_second +
                  odd_video.overhead_bytes_per_second <=
              odd_link);
        CHECK(odd_tiles.fresh_tile_bytes_per_second + odd_tiles.repair_bytes_per_second + odd_tiles.audio_cap_bytes_per_second +
                  odd_tiles.control_bytes_per_second + odd_tiles.overhead_bytes_per_second <=
              odd_link);
    }

    wd_bandwidth_plan impossible{};
    impossible.link_bytes_per_second           = UINT64_MAX;
    impossible.overhead_bytes_per_second       = UINT64_MAX;
    impossible.control_bytes_per_second        = UINT64_MAX;
    impossible.audio_cap_bytes_per_second      = UINT64_MAX;
    impossible.audio_required_bytes_per_second = UINT64_MAX;
    impossible.audio_reserved_bytes_per_second = UINT64_MAX;
    impossible.video_bytes_per_second          = UINT64_MAX;
    CHECK(!wd_bandwidth_plan_is_valid(&impossible, WD_BANDWIDTH_MODE_VIDEO));
    CHECK(!wd_bandwidth_plan_is_valid(&video, static_cast<wd_bandwidth_mode>(255)));
    CHECK(wd_bandwidth_plan_media_bytes(&video, static_cast<wd_bandwidth_mode>(255)) == 0);

    wd_bandwidth_bucket bucket{};
    CHECK(wd_bandwidth_bucket_available(&bucket, 1000u, 250u, 1000000000ull) == 0u);
    CHECK(wd_bandwidth_bucket_available(&bucket, 1000u, 250u, 1100000000ull) == 100u);
    CHECK(wd_bandwidth_bucket_consume(&bucket, 60u) == 60u);
    CHECK(wd_bandwidth_bucket_available(&bucket, 1000u, 250u, 1200000000ull) == 140u);
    CHECK(wd_bandwidth_bucket_consume(&bucket, 500u) == 140u);
    wd_bandwidth_bucket_refund(&bucket, 400u, 250u);
    CHECK(wd_bandwidth_bucket_consume(&bucket, 300u) == 250u);
    wd_bandwidth_bucket_reset(&bucket);
    CHECK(wd_bandwidth_bucket_available(&bucket, 1000u, 250u, 1300000000ull) == 0u);

    return failures == 0 ? 0 : 1;
}
