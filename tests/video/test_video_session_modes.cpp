#include "waydisplay/wd_video_offer.h"
#include "video_codec_policy.h"
#include "wd_bandwidth_plan.h"
#include "wd_video_transition.h"

#include <cstdio>
#include <cstdlib>

#define CHECK(x)                                                                                                                           \
    do                                                                                                                                     \
    {                                                                                                                                      \
        if (!(x))                                                                                                                          \
        {                                                                                                                                  \
            std::fprintf(stderr, "FAIL:%d: %s\n", __LINE__, #x);                                                                           \
            std::exit(1);                                                                                                                  \
        }                                                                                                                                  \
    } while (0)

static void check_offer(uint8_t mode, uint8_t decoder, bool expect_video) {
    const auto offer = wd_client_video_offer_decide(mode, decoder, WD_VIDEO_CODEC_H264 | WD_VIDEO_CODEC_H265, WD_VIDEO_CODEC_H265);
    CHECK(((offer.capabilities & WD_CLIENT_CAP_VIDEO_STREAM) != 0) == expect_video);
    CHECK(((offer.capabilities & WD_CLIENT_CAP_VIDEO_FEEDBACK) != 0) == expect_video);
    CHECK((offer.codecs != 0) == expect_video);
    CHECK((offer.transport == WD_VIDEO_TRANSPORT_TCP) == expect_video);
    CHECK(wd_video_session_bootstrap_required(mode, offer.capabilities) == expect_video);
}

static void test_mode_matrix() {
    check_offer(WD_VIDEO_MODE_AUTO, WD_CLIENT_VIDEO_DECODER_AUTO, true);
    check_offer(WD_VIDEO_MODE_FORCE, WD_CLIENT_VIDEO_DECODER_AUTO, true);
    check_offer(WD_VIDEO_MODE_OFF, WD_CLIENT_VIDEO_DECODER_AUTO, false);
    check_offer(WD_VIDEO_MODE_AUTO, WD_CLIENT_VIDEO_DECODER_OFF, false);
    check_offer(WD_VIDEO_MODE_FORCE, WD_CLIENT_VIDEO_DECODER_OFF, false);
    check_offer(WD_VIDEO_MODE_AUTO, 255, false);

    const auto unsupported =
        wd_client_video_offer_decide(WD_VIDEO_MODE_AUTO, WD_CLIENT_VIDEO_DECODER_AUTO, WD_VIDEO_CODEC_H264, WD_VIDEO_CODEC_H265);
    CHECK(unsupported.capabilities == 0);
    CHECK(unsupported.codecs == 0);
    CHECK(unsupported.transport == 0);
}

static void test_reconnect_mode_sequences() {
    /* Auto -> hard tiles -> auto must re-advertise video from scratch. */
    auto first = wd_client_video_offer_decide(WD_VIDEO_MODE_AUTO, WD_CLIENT_VIDEO_DECODER_AUTO, WD_VIDEO_CODEC_H265, WD_VIDEO_CODEC_H265);
    auto tiles = wd_client_video_offer_decide(WD_VIDEO_MODE_OFF, WD_CLIENT_VIDEO_DECODER_AUTO, WD_VIDEO_CODEC_H265, WD_VIDEO_CODEC_H265);
    auto again = wd_client_video_offer_decide(WD_VIDEO_MODE_AUTO, WD_CLIENT_VIDEO_DECODER_AUTO, WD_VIDEO_CODEC_H265, WD_VIDEO_CODEC_H265);
    CHECK(first.capabilities != 0);
    CHECK(tiles.capabilities == 0 && tiles.codecs == 0 && tiles.transport == 0);
    CHECK(again.capabilities == first.capabilities && again.codecs == first.codecs);

    /* Decoder-off is also a tiles-only session even when policy remains auto. */
    auto decoder_off =
        wd_client_video_offer_decide(WD_VIDEO_MODE_AUTO, WD_CLIENT_VIDEO_DECODER_OFF, WD_VIDEO_CODEC_H265, WD_VIDEO_CODEC_H265);
    CHECK(decoder_off.capabilities == 0);
    CHECK(!wd_video_session_bootstrap_required(WD_VIDEO_MODE_AUTO, decoder_off.capabilities));
    CHECK(wd_video_session_bootstrap_required(WD_VIDEO_MODE_AUTO, again.capabilities));

    /* Force -> off -> force follows the same isolation rule. */
    auto forced = wd_client_video_offer_decide(WD_VIDEO_MODE_FORCE, WD_CLIENT_VIDEO_DECODER_AUTO, WD_VIDEO_CODEC_H265, WD_VIDEO_CODEC_H265);
    CHECK(wd_video_session_bootstrap_required(WD_VIDEO_MODE_FORCE, forced.capabilities));
    CHECK(!wd_video_session_bootstrap_required(WD_VIDEO_MODE_OFF, forced.capabilities));
}

static void test_codec_selection() {
    constexpr uint32_t avc = WD_VIDEO_CODEC_H264, hevc = WD_VIDEO_CODEC_H265, av1 = WD_VIDEO_CODEC_AV1;
    constexpr uint32_t all = WD_VIDEO_CODEC_MASK;
    constexpr wd_video_caps gpu{all, all, 0}, cpu{all, 0, 8};
    const auto choose = [](wd_video_caps enc, wd_video_caps dec, uint32_t kib, uint16_t fps = 60) {
        return wd_video_choose_codec(enc, dec, 1920, 1080, fps, kib);
    };

    CHECK(wd_video_cpu_bucket(-1) == 0 && wd_video_cpu_bucket(1) == 1 && wd_video_cpu_bucket(3) == 2);
    CHECK(wd_video_cpu_bucket(7) == 4 && wd_video_cpu_bucket(32) == 8);
    CHECK(choose(gpu, gpu, 1000) == av1);
    CHECK(choose(gpu, gpu, 2000) == hevc);
    CHECK(choose(gpu, gpu, 4000) == avc);
    CHECK(choose(gpu, gpu, 2000, 30) == avc);
    CHECK(choose(gpu, {all, avc, 8}, 1000) == avc);
    CHECK(choose({all, hevc, 8}, gpu, 4000) == hevc);
    CHECK(choose(cpu, cpu, 1000) == hevc);
    CHECK(choose(cpu, cpu, 4000) == avc);
    CHECK(choose(cpu, {all, 0, 2}, 1000) == avc);
    CHECK(choose({all, 0, 4}, cpu, 1000) == avc);
    CHECK(choose({all, 0, 4}, {all, 0, 2}, 1000, 30) == hevc);
    CHECK(choose({all, hevc, 0}, {all, avc, 0}, 1000) == avc);
    CHECK(choose({all, hevc, 0}, {all, avc, 4}, 1000) == hevc);
    CHECK(choose(cpu, {av1, 0, 1}, 4000) == av1);
    CHECK(choose({avc, avc, 8}, {hevc, hevc, 8}, 1000) == 0);
    CHECK(choose(gpu, {0x80000000u, 0, 8}, 4000) == 0);

    const uint64_t measured = 16u * 1024u * 1024u;
    CHECK(wd_bandwidth_session_rate(measured, 0) == measured);
    CHECK(wd_bandwidth_session_rate(measured, UINT32_MAX) == measured);
    const auto rate = wd_bandwidth_session_rate(measured, 1024);
    CHECK(rate == 1024u * 1024u);
    const auto plan = wd_bandwidth_plan_build(rate, WD_BANDWIDTH_MODE_VIDEO, true, WD_AUDIO_BITRATE_DEFAULT);
    CHECK(choose(gpu, gpu, wd_bandwidth_video_target_kib(plan.video_bytes_per_second, 0)) == av1);
    CHECK(choose(gpu, gpu, wd_bandwidth_video_target_kib(measured, 1800)) == hevc);

    /* Exhaust all valid capability combinations, including disabled peers. */
    for (uint32_t enc = 0; enc <= all; ++enc)
        for (uint32_t dec = 0; dec <= all; ++dec)
            for (uint32_t eh = 0; eh <= all; ++eh)
                for (uint32_t dh = 0; dh <= all; ++dh)
                {
                    if ((eh & ~enc) || (dh & ~dec))
                        continue;
                    const uint32_t c = choose({enc, eh, 4}, {dec, dh, 2}, 2000);
                    CHECK((c != 0) == ((enc & dec) != 0));
                    CHECK(!(c & (c - 1u)) && !(c & ~(enc & dec)));
                    CHECK(!(eh & dh) || (c & eh & dh));
                }
}

int main() {
    test_codec_selection();
    test_mode_matrix();
    test_reconnect_mode_sequences();
    std::puts("video session mode transitions: PASS");
    return 0;
}
