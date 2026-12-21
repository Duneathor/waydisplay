#include "wd_tile_policy.h"
#include "wd_video_transition.h"

#include "waydisplay/wd_config.h"

#include <array>
#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <string>
#include <vector>

namespace {

void require(bool condition, const char* message) {
    if (!condition)
    {
        std::cerr << "test failure: " << message << '\n';
        std::exit(1);
    }
}

void test_encode_pipeline_capacity_keeps_workers_fed() {
    require(wd_tile_encode_pipeline_capacity(100, 4, 4) == 16, "completion-driven scheduling should queue several worker waves");
    require(wd_tile_encode_pipeline_capacity(3, 4, 4) == 3, "pipeline capacity should not exceed available work");
    require(wd_tile_encode_pipeline_capacity(8, 0, 0) == 1, "zero worker and wave inputs should degrade to one job");
    require(wd_tile_encode_pipeline_capacity(0, 4, 4) == 0, "no available jobs should produce no work");
}

void test_payload_probe_and_fragment_limits() {
    constexpr uint16_t floor = WD_MIN_PROBED_UDP_PAYLOAD;
    require(wd_tile_normalize_udp_payload_target(floor - 1, 1200, 1400) == 1200, "unusable probe uses the configured fallback");
    require(wd_tile_normalize_udp_payload_target(floor, 1200, 1400) == floor, "minimum accepted probe should be used");
    require(wd_tile_normalize_udp_payload_target(1500, 1200, 1400) == 1400, "probe is bounded by the link maximum");
    for (uint16_t fallback : std::array<uint16_t, 2>{0, 1500})
    {
        require(wd_tile_normalize_udp_payload_target(0, fallback, 1400) == 1400, "invalid fallback must respect the maximum");
    }
    require(wd_tile_normalize_udp_payload_target(1200, 1400, 0) == 0, "zero capacity must stay disabled");
    require(wd_tile_packet_count_for_payload(0, 1200) == 0 && wd_tile_packet_count_for_payload(1200, 0) == 0,
            "empty payload or disabled link cannot produce packets");
    require(wd_tile_packet_count_for_payload(1200, 1200) == 1 && wd_tile_packet_count_for_payload(1201, 1200) == 2,
            "one byte over the payload budget needs a second datagram");
    require(wd_tile_packet_count_for_payload(UINT16_MAX, 1) == UINT16_MAX &&
                wd_tile_packet_count_for_payload(UINT16_MAX + 1u, 1) == 0, "unrepresentable packet count must fail");
    require(wd_tile_wire_bytes_for_payload(1200, 1200, 20, 19) == 0, "first header must include the base header");
    require(wd_tile_wire_bytes_for_payload(65535u * 65535u, UINT16_MAX, 20, 28) == 0, "wire charge must not wrap");
}

void test_wire_bytes_account_for_one_extended_header() {
    require(wd_tile_wire_bytes_for_payload(1000, 400, 20, 28) == 1068, "three packets should include one extended and two base headers");
    require(wd_tile_wire_bytes_for_payload(400, 400, 20, 28) == 428, "single packet should use the first-packet header size");
}

void test_auto_video_entry_uses_sustained_wire_cost() {
    wd_video_auto_entry_metrics metrics{};
    metrics.frame_samples                 = 1048;
    metrics.changed_frame_samples         = 753;
    metrics.dirty_coverage_per_mille_sum  = 200168;
    metrics.dirty_coverage_per_mille_peak = 1000;
    metrics.tile_wire_bytes               = 9u * 1024u * 1024u;
    metrics.tile_budget_bytes_per_second  = 10u * 1024u * 1024u;
    metrics.requested_session_fps         = 120;
    metrics.adaptive_capture_fps          = 120;
    metrics.minimum_dirty_percent         = 60;

    const wd_video_auto_entry_result video = wd_video_auto_entry_evaluate(&metrics);
    require(video.candidate, "sustained partial-screen video near the tile budget should enter video mode");
    metrics.selection_suppressed               = true;
    const wd_video_auto_entry_result bootstrap = wd_video_auto_entry_evaluate(&metrics);
    require(!bootstrap.candidate, "bootstrap and recovery refresh traffic must not select video mode");
    metrics.selection_suppressed = false;
    require(video.changed_frame_percent >= 70 && video.average_dirty_percent >= 19,
            "classifier should expose changed-frame frequency and all-frame dirty coverage");

    metrics.changed_frame_samples          = 2;
    metrics.dirty_coverage_per_mille_sum   = 2000;
    const wd_video_auto_entry_result burst = wd_video_auto_entry_evaluate(&metrics);
    require(!burst.candidate, "isolated full-screen bursts should not look like video");

    metrics.frame_samples                  = 60;
    metrics.changed_frame_samples          = 30;
    metrics.dirty_coverage_per_mille_sum   = 9000;
    metrics.dirty_coverage_per_mille_peak  = 400;
    metrics.tile_wire_bytes                = 1024;
    metrics.tile_budget_bytes_per_second   = 10u * 1024u * 1024u;
    const wd_video_auto_entry_result cheap = wd_video_auto_entry_evaluate(&metrics);
    require(!cheap.candidate, "cheap small animations should stay on tiles");

    metrics.dirty_coverage_per_mille_sum        = 36000;
    metrics.dirty_coverage_per_mille_peak       = 900;
    metrics.adaptive_capture_fps                = 60;
    const wd_video_auto_entry_result suppressed = wd_video_auto_entry_evaluate(&metrics);
    require(suppressed.candidate, "capture suppression should be a usable cost signal");

    metrics.frame_samples                          = 60;
    metrics.changed_frame_samples                  = 60;
    metrics.dirty_coverage_per_mille_sum           = 30000; // 50% average across all frames.
    metrics.dirty_coverage_per_mille_peak          = 500;
    metrics.tile_wire_bytes                        = 0;
    metrics.estimated_tile_demand_bytes_per_second = 0;
    metrics.adaptive_capture_fps                   = 120;
    metrics.minimum_dirty_percent                  = 50;
    require(wd_video_auto_entry_evaluate(&metrics).candidate,
            "sustained 50 percent all-frame turnover should favor video without waiting for congestion");

    metrics.dirty_coverage_per_mille_sum           = 18000; // 30% average.
    metrics.estimated_tile_demand_bytes_per_second = 9u * 1024u * 1024u;
    metrics.tile_budget_bytes_per_second           = 10u * 1024u * 1024u;
    require(wd_video_auto_entry_evaluate(&metrics).candidate,
            "predicted tile demand above 85 percent should favor video below the content threshold");
}

void test_tile_demand_estimate_uses_all_frame_dirty_average() {
    const uint64_t demand = wd_tile_estimate_demand_bytes_per_second(60, 30000, 60000, 60, 1900, 120, 1100);
    require(demand == 114000000u, "demand should scale average wire bytes by dirty coverage, tile count, and requested FPS");
    require(wd_tile_estimate_demand_bytes_per_second(0, 0, 0, 0, 1900, 120, 1100) == 0,
            "missing frame samples should produce no demand estimate");
}

void test_video_control_selection_is_authoritative() {
    require(!wd_video_control_allows_entry(WD_VIDEO_MODE_OFF, true, true, true),
            "video off must block entry even when every transport prerequisite is ready");
    require(!wd_video_control_allows_entry(WD_VIDEO_MODE_FORCE, false, true, true),
            "forced video must still require successful negotiation");
    require(!wd_video_control_allows_entry(WD_VIDEO_MODE_FORCE, true, false, true), "forced video must still require the video channel");
    require(!wd_video_control_allows_entry(WD_VIDEO_MODE_FORCE, true, true, false), "forced video must still require an encoder");
    require(wd_video_control_allows_entry(WD_VIDEO_MODE_FORCE, true, true, true),
            "forced video may bypass content thresholds only after control prerequisites are satisfied");
}

void test_compression_requires_material_savings() {
    require(!wd_tile_compression_is_worthwhile(980, 1000, 400, 20, 20, 64, 3), "minor byte savings should not pay compression cost");
    require(wd_tile_compression_is_worthwhile(700, 1000, 400, 20, 20, 64, 3), "material wire savings should select compression");
    require(!wd_tile_compression_is_worthwhile(1000, 1000, 400, 20, 20, 0, 0), "ties should prefer uncompressed payloads");
}

void test_locality_with_starvation_bound() {
    const std::array<uint16_t, 4> ids{0, 7, 9, 15};
    std::array<uint64_t, 16>      queued{};
    queued[0]  = 900;
    queued[7]  = 800;
    queued[9]  = 700;
    queued[15] = 100;
    require(wd_tile_select_local_region_index(ids.data(), ids.size(), 4, 8, queued.data(), queued.size(), 1000, 0) == 2,
            "nearest region should win without starvation");
    require(wd_tile_select_local_region_index(ids.data(), ids.size(), 4, 8, queued.data(), queued.size(), 1000, 500) == 3,
            "oldest region should win once starvation threshold is reached");
}

void test_region_ties_and_starvation_deadline() {
    // On a 4-column grid, 4 and 6 are equally close to cursor region 5.
    const std::array<uint16_t, 3> ids{6, 4, 15};
    std::array<uint64_t, 16>      queued{};
    auto select = [&](uint64_t now) {
        return ids.at(wd_tile_select_local_region_index(ids.data(), ids.size(), 4, 5, queued.data(), queued.size(), now, 500));
    };
    require(select(1000) == 4, "equal distances without timestamps use the smaller ID");
    queued[6] = 900;
    queued[4] = 950;
    queued[15] = 501;
    require(select(1000) == 6, "older neighbor should win until starvation");
    require(select(1001) == 15, "an overdue remote region wins exactly at its deadline");
    queued[4] = 800;
    require(select(1000) == 4, "swapping enqueue order changes the winner");
    require(wd_tile_select_local_region_index(ids.data(), ids.size(), 0, 5, nullptr, 0, 1000, 500) == SIZE_MAX,
            "an invalid region grid cannot produce an index");
}

void test_xrgb_compression_prefilter() {
    std::vector<uint32_t> flat(256, 0x00112233u);
    require(wd_tile_xrgb_payload_may_compress(reinterpret_cast<const uint8_t*>(flat.data()),
                                              static_cast<uint32_t>(flat.size() * sizeof(uint32_t))),
            "flat tiles should reach the compressor");

    std::vector<uint32_t> gradient(256);
    for (uint32_t i = 0; i < gradient.size(); ++i)
    {
        gradient[i] = i;
    }
    require(wd_tile_xrgb_payload_may_compress(reinterpret_cast<const uint8_t*>(gradient.data()),
                                              static_cast<uint32_t>(gradient.size() * sizeof(uint32_t))),
            "regular gradients should reach the compressor");

    std::vector<uint32_t> noise(256);
    uint32_t              state = 0x12345678u;
    for (uint32_t& pixel : noise)
    {
        state = state * 1664525u + 1013904223u;
        pixel = state & 0x00ffffffu;
    }
    require(!wd_tile_xrgb_payload_may_compress(reinterpret_cast<const uint8_t*>(noise.data()),
                                               static_cast<uint32_t>(noise.size() * sizeof(uint32_t))),
            "high-entropy tiles should bypass zstd");
}

void test_entropy_decisions() {
    uint32_t seed = 71;
    for (unsigned trial = 0; trial < 2048; ++trial)
    {
        std::vector<uint32_t> pixels(17 + trial % 137);
        for (auto& pixel : pixels)
        {
            seed = seed * 1664525u + 1013904223u;
            pixel = ((seed >> 8) % (trial % 512 + 1)) | (seed & 0xff000000u);
        }
        const unsigned n = std::min<unsigned>(pixels.size(), WD_TILE_ADVISOR_ENTROPY_SAMPLE_COUNT);
        std::vector<uint32_t> unique;
        unsigned adjacent = 0, repeated = 0;
        uint32_t previous = 0, delta = 0;
        for (unsigned i = 0; i < n; ++i)
        {
            const uint32_t color = pixels[i * (pixels.size() - 1) / (n - 1)] & 0xffffffu;
            if (std::find(unique.begin(), unique.end(), color) == unique.end())
                unique.push_back(color);
            adjacent += i && color == previous;
            repeated += i > 1 && color - previous == delta;
            delta = color - previous;
            previous = color;
        }
        const bool expected = unique.size() <= n * WD_TILE_ADVISOR_MAX_UNIQUE_NUMERATOR / WD_TILE_ADVISOR_MAX_UNIQUE_DENOMINATOR ||
                              adjacent >= WD_TILE_ADVISOR_MIN_ADJACENT_REPEATS || repeated >= n / WD_TILE_ADVISOR_REPEATED_DELTA_DIVISOR;
        require(wd_tile_xrgb_payload_may_compress(reinterpret_cast<const uint8_t*>(pixels.data()), pixels.size() * 4) == expected,
                "fast entropy decisions agree with exhaustive sample counting");
    }
}

void test_compression_benchmark_modes() {
    uint8_t mode = 255;
    require(wd_tile_compression_benchmark_mode_parse("auto", &mode) && mode == WD_TILE_COMPRESSION_BENCH_AUTO,
            "auto benchmark mode should parse");
    require(wd_tile_compression_benchmark_mode_parse("off", &mode) && mode == WD_TILE_COMPRESSION_BENCH_OFF,
            "off benchmark mode should parse");
    require(wd_tile_compression_benchmark_mode_parse("attempt", &mode) && mode == WD_TILE_COMPRESSION_BENCH_ATTEMPT,
            "attempt benchmark mode should parse");
    require(wd_tile_compression_benchmark_mode_parse("force", &mode) && mode == WD_TILE_COMPRESSION_BENCH_FORCE,
            "force benchmark mode should parse");
    require(!wd_tile_compression_benchmark_mode_parse("invalid", &mode), "unknown benchmark modes should be rejected");

    require(!wd_tile_compression_benchmark_should_attempt(WD_TILE_COMPRESSION_BENCH_AUTO, false, true),
            "auto should respect the entropy prefilter");
    require(!wd_tile_compression_benchmark_should_attempt(WD_TILE_COMPRESSION_BENCH_AUTO, true, false),
            "auto should respect adaptive backoff");
    require(!wd_tile_compression_benchmark_should_attempt(WD_TILE_COMPRESSION_BENCH_OFF, true, true),
            "off should skip every compression attempt");
    require(wd_tile_compression_benchmark_should_attempt(WD_TILE_COMPRESSION_BENCH_ATTEMPT, false, false),
            "attempt should bypass prefilters for measurement");
    require(wd_tile_compression_benchmark_should_attempt(WD_TILE_COMPRESSION_BENCH_FORCE, false, false),
            "force should bypass prefilters for measurement");

    require(!wd_tile_compression_benchmark_choose_compressed(WD_TILE_COMPRESSION_BENCH_ATTEMPT, true, false),
            "attempt should still choose the smaller wire representation");
    require(wd_tile_compression_benchmark_choose_compressed(WD_TILE_COMPRESSION_BENCH_FORCE, true, false),
            "force should select any successful compressed result");
    require(!wd_tile_compression_benchmark_choose_compressed(WD_TILE_COMPRESSION_BENCH_FORCE, false, true),
            "force cannot select a failed compression result");
    require(std::string(wd_tile_compression_benchmark_mode_name(WD_TILE_COMPRESSION_BENCH_ATTEMPT)) == "attempt",
            "benchmark mode names should be stable for logs");
}

void test_compression_advisor_backs_off_and_resamples() {
    wd_tile_compression_advisor advisor{};
    for (int i = 0; i < 8; ++i)
    {
        require(wd_tile_compression_advisor_should_attempt(&advisor), "advisor should initially sample every candidate");
        wd_tile_compression_advisor_record(&advisor, false);
    }
    uint32_t attempts = 0;
    for (int i = 0; i < 32; ++i)
    {
        if (wd_tile_compression_advisor_should_attempt(&advisor))
        {
            attempts++;
        }
    }
    require(attempts == 2, "backoff should periodically resample rather than disable compression permanently");
    wd_tile_compression_advisor_record(&advisor, true);
    require(wd_tile_compression_advisor_should_attempt(&advisor), "a successful sample should immediately restore normal attempts");
}

void test_visible_damage() {
    std::array<uint32_t, 16> previous{};
    previous.fill(0xff102030u);
    auto current = previous;
    require(!wd_tile_xrgb_row_changed(current.data(), previous.data(), 16), "identical row");
    current.fill(0x00102030u);
    require(!wd_tile_xrgb_row_changed(current.data(), previous.data(), 16), "X-only changes are invisible");
    for (uint32_t channel : {1u, 0x100u, 0x10000u})
    {
        current[15] ^= channel;
        require(wd_tile_xrgb_row_changed(current.data(), previous.data(), 16), "visible change after padding differences");
        require(!wd_tile_xrgb_row_changed(current.data(), previous.data(), 15), "ignore outside clipped edge");
        current[15] ^= channel;
    }
}

void test_single_datagram_candidates() {
    for (const uint16_t target : {512, 1024, 1200, 1400, 4096})
    {
        for (const uint16_t first_header : {20, 28})
        {
            const uint32_t fit = wd_tile_wire_bytes_for_payload(target, target, 20, first_header);
            const uint32_t over = wd_tile_wire_bytes_for_payload(target + 1, target, 20, first_header);
            require(wd_tile_candidate_fits(target, target, fit, fit, false), "exact payload and wire budget should fit");
            require(!wd_tile_candidate_fits(target, target, fit, fit - 1, false), "the first header counts against the byte budget");
            require(!wd_tile_candidate_fits(target + 1, target, over, UINT64_MAX, false),
                    "one byte over the payload limit must split even with unlimited tokens");
            require(!wd_tile_candidate_fits(target, target - 1, fit, UINT64_MAX, false),
                    "a smaller send-time path limit invalidates the worker result");
        }
    }
    require(wd_tile_candidate_fits(1024, 512, 1064, 1064, true), "an indivisible base tile must still progress");
    require(!wd_tile_candidate_fits(1024, 512, 1064, 1063, true), "even the base tile must respect the byte budget");
    require(!wd_tile_candidate_fits(1024, 0, 1044, 1044, true), "never accept a zero payload target");
    require(!wd_tile_candidate_fits(0, 1400, 0, 1500, false), "no empty candidates");
}

void test_delivery_status_waits_for_seal_and_reports_failure() {
    wd_tile_delivery_status status{};
    wd_tile_delivery_status_add(&status);
    wd_tile_delivery_status_add(&status);
    bool failed = false;
    require(!wd_tile_delivery_status_complete(&status, true, &failed), "completion before seal should not finalize a tile");
    require(!wd_tile_delivery_status_seal(&status, &failed), "sealed tile should wait for remaining packets");
    require(wd_tile_delivery_status_complete(&status, false, &failed), "last packet should finalize a sealed tile");
    require(failed, "any failed packet should fail the tile delivery");
}

void test_tile_recovery_waits_for_client_presentation() {
    require(wd_tile_recovery_decide(false, 9, 9, 20, 5) == WD_TILE_RECOVERY_WAIT, "recovery cannot finish before the full refresh is sent");
    require(wd_tile_recovery_decide(true, 9, 9, 0, 5) == WD_TILE_RECOVERY_COMPLETE_PRESENTED,
            "client tile presentation should complete recovery");
    require(wd_tile_recovery_decide(true, 9, 8, 4, 5) == WD_TILE_RECOVERY_WAIT, "recovery should remain sticky before its timeout");
    require(wd_tile_recovery_decide(true, 9, 8, 5, 5) == WD_TILE_RECOVERY_COMPLETE_TIMEOUT,
            "recovery should have a bounded acknowledgement timeout");
    require(!wd_video_entry_allowed(false, true, 0, true, WD_VIDEO_RECOVERY_PLANNED),
            "video entry must be blocked while tile recovery is active");
    require(!wd_video_entry_allowed(false, false, 1, false, WD_VIDEO_RECOVERY_PLANNED),
            "video entry must respect the post-recovery cooldown");
    require(wd_video_entry_allowed(false, false, 0, false, WD_VIDEO_RECOVERY_NONE), "video entry may resume after recovery and cooldown");
}

void test_video_health_distinguishes_audio_wait_from_failure() {
    wd_client_video_health_metrics metrics{};
    metrics.server_frames_tx                        = 60;
    metrics.client_reports                          = 1;
    metrics.client_frames_seen                      = 60;
    metrics.client_frames_decoded                   = 60;
    metrics.client_audio_video_sync_holds           = 2;
    metrics.client_audio_playback_state             = WD_CLIENT_AUDIO_PLAYBACK_BUFFERING;
    metrics.client_audio_video_startup_hold_ms      = 500;
    metrics.client_audio_video_sync_hold_current_ms = 500;
    metrics.client_queue_depth                      = 3;
    require(wd_client_video_health_classify(&metrics) == WD_CLIENT_VIDEO_HEALTH_AUDIO_WAIT,
            "decoded frames queued behind audio should not be a video failure");

    metrics.client_audio_video_startup_timeouts     = 1;
    metrics.client_audio_video_sync_hold_current_ms = 0;
    require(wd_client_video_health_classify(&metrics) == WD_CLIENT_VIDEO_HEALTH_PIPELINE_STALL,
            "audio startup timeout should expose a presentation stall after the active hold is released");
    metrics.client_audio_video_startup_timeouts = 0;

    metrics.client_audio_video_sync_holds = 0;
    require(wd_client_video_health_classify(&metrics) == WD_CLIENT_VIDEO_HEALTH_PIPELINE_STALL,
            "decoded frames with no presentation explanation should be a stall");

    metrics.client_decode_failures = 1;
    require(wd_client_video_health_classify(&metrics) == WD_CLIENT_VIDEO_HEALTH_HARD_FAILURE,
            "explicit decoder errors should dominate health classification");

    metrics.client_decode_failures  = 0;
    metrics.client_frames_presented = 1;
    require(wd_client_video_health_classify(&metrics) == WD_CLIENT_VIDEO_HEALTH_NORMAL,
            "a presented frame should establish normal video health");
}

void test_periodic_capture_is_capped_to_output_refresh() {
    require(wd_cap_periodic_capture_fps(120, 60) == 60, "periodic capture should not outrun the compositor refresh");
    require(wd_cap_periodic_capture_fps(30, 60) == 30, "lower requested capture rates should remain unchanged");
    require(wd_cap_periodic_capture_fps(120, 0) == 120, "unknown refresh rate should not impose a cap");
}

} // namespace

int main() {
    test_entropy_decisions();
    test_encode_pipeline_capacity_keeps_workers_fed();
    test_payload_probe_and_fragment_limits();
    test_wire_bytes_account_for_one_extended_header();
    test_auto_video_entry_uses_sustained_wire_cost();
    test_tile_demand_estimate_uses_all_frame_dirty_average();
    test_video_control_selection_is_authoritative();
    test_compression_requires_material_savings();
    test_region_ties_and_starvation_deadline();
    test_locality_with_starvation_bound();
    test_xrgb_compression_prefilter();
    test_compression_benchmark_modes();
    test_compression_advisor_backs_off_and_resamples();
    test_visible_damage();
    test_single_datagram_candidates();
    test_delivery_status_waits_for_seal_and_reports_failure();
    test_periodic_capture_is_capped_to_output_refresh();
    test_video_health_distinguishes_audio_wait_from_failure();
    test_tile_recovery_waits_for_client_presentation();
    return 0;
}
