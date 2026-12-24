#include "../test_check.h"
#include "wd_video_encoder.h"
#include "video_encoder_priority.h"

#include <libavutil/hwcontext.h>
#include <string.h>

/* Exercise an unavailable driver even on GPU-equipped runners. Only calls
 * from WayDisplay are wrapped. Keep FFmpeg and its software encoders real. */
static unsigned cuda_loads;
static unsigned vaapi_attempts;
static unsigned expected_cuda_loads;

void* __wrap_dlopen(const char* name, int flags);
int __wrap_av_hwdevice_ctx_create(AVBufferRef** device, enum AVHWDeviceType type, const char* name, AVDictionary* options, int flags);

void* __wrap_dlopen(const char* name, int flags) {
    (void)flags;
    WD_TEST_CHECK(strcmp(name, "libcuda.so.1") == 0);
    ++cuda_loads;
    return NULL;
}

int __wrap_av_hwdevice_ctx_create(AVBufferRef** device, enum AVHWDeviceType type, const char* name, AVDictionary* options, int flags) {
    (void)name;
    (void)options;
    (void)flags;
    WD_TEST_CHECK(type == AV_HWDEVICE_TYPE_VAAPI);
    /* In auto mode NVENC must already have been tried for this encoder. */
    WD_TEST_CHECK(cuda_loads == expected_cuda_loads);
    ++vaapi_attempts;
    *device = NULL;
    return AVERROR(ENODEV);
}

static void check_priority(void) {
    struct wd_encoder_candidates paths = {true, true, true, true, true};
    WD_TEST_CHECK(wd_encoder_preferred_path(paths) == WD_ENCODE_NVENC_PRIME);
    paths.nvenc_prime = false;
    WD_TEST_CHECK(wd_encoder_preferred_path(paths) == WD_ENCODE_VAAPI_PRIME);
    paths.vaapi_prime = false;
    WD_TEST_CHECK(wd_encoder_preferred_path(paths) == WD_ENCODE_NVENC_UPLOAD);
    paths.nvenc = false;
    WD_TEST_CHECK(wd_encoder_preferred_path(paths) == WD_ENCODE_VAAPI_UPLOAD);
    paths.vaapi = false;
    WD_TEST_CHECK(wd_encoder_preferred_path(paths) == WD_ENCODE_SOFTWARE);
    paths.software = false;
    paths.nvenc_prime = paths.vaapi_prime = true;
    WD_TEST_CHECK(wd_encoder_preferred_path(paths) == WD_ENCODE_NONE);
}

int main(void) {
    check_priority();
    struct wd_video_encoder* encoder = NULL;
    struct wd_video_encoder_config config = {
        .session_id = 1, .connection_token = 1, .content_epoch = 1, .width = 320, .height = 240,
        .target_fps = 30, .bitrate_kib_per_second = 512, .codec = WD_VIDEO_CODEC_H264,
    };
    WD_TEST_CHECK(wd_video_encoder_create(&encoder, "nvenc"));
    WD_TEST_CHECK(strcmp(wd_video_encoder_backend_name(encoder), "nvenc") == 0);
    WD_TEST_CHECK(!wd_video_encoder_available(encoder));
    WD_TEST_CHECK(!wd_video_encoder_configure(encoder, &config));
    WD_TEST_CHECK(!wd_video_encoder_capabilities(encoder).hardware);
    WD_TEST_CHECK(cuda_loads == 1 && !vaapi_attempts);
    wd_video_encoder_destroy(encoder);

    WD_TEST_CHECK(wd_video_encoder_create(&encoder, "software"));
    const uint32_t software = wd_video_encoder_supported_codecs(encoder);
    wd_video_encoder_destroy(encoder);
    WD_TEST_CHECK(cuda_loads == 1 && !vaapi_attempts);

    WD_TEST_CHECK(wd_video_encoder_create(&encoder, "auto"));
    expected_cuda_loads = 2;
    const struct wd_video_caps caps = wd_video_encoder_capabilities(encoder);
    WD_TEST_CHECK(caps.codecs == software && caps.hardware == 0);
    const unsigned probes = vaapi_attempts;
    if (software)
    {
        config.codec = (software & WD_VIDEO_CODEC_H264) ? WD_VIDEO_CODEC_H264 :
                       (software & WD_VIDEO_CODEC_H265) ? WD_VIDEO_CODEC_H265 : WD_VIDEO_CODEC_AV1;
        WD_TEST_CHECK(wd_video_encoder_configure(encoder, &config));
        WD_TEST_CHECK(strncmp(wd_video_encoder_backend_name(encoder), "lib", 3) == 0);
        static uint32_t pixels[320 * 240];
        struct wd_video_encoder_input_xrgb8888 input = {pixels, 320, 240, 320, 1000000};
        struct wd_video_encoder_packet packet = {0};
        WD_TEST_CHECK(wd_video_encoder_encode_xrgb8888(encoder, &input, &packet));
        WD_TEST_CHECK(packet.data && (packet.header.flags & WD_VIDEO_FRAME_KEYFRAME));
        wd_video_encoder_packet_release(&packet);
    }
    wd_video_encoder_reset(encoder);
    WD_TEST_CHECK(wd_video_encoder_supported_codecs(encoder) == software);
    WD_TEST_CHECK(cuda_loads == 2 && vaapi_attempts == probes);
    wd_video_encoder_destroy(encoder);
    /* A direct configuration without prior capability discovery must use
     * the same order. Explicit VAAPI must never load the NVIDIA driver. */
    if (software)
    {
        WD_TEST_CHECK(wd_video_encoder_create(&encoder, "auto"));
        expected_cuda_loads = 3;
        WD_TEST_CHECK(wd_video_encoder_configure(encoder, &config));
        WD_TEST_CHECK(cuda_loads == 3 && vaapi_attempts > probes);
        wd_video_encoder_destroy(encoder);

        const unsigned previous = vaapi_attempts;
        WD_TEST_CHECK(wd_video_encoder_create(&encoder, "vaapi"));
        WD_TEST_CHECK(!wd_video_encoder_configure(encoder, &config));
        WD_TEST_CHECK(cuda_loads == 3 && vaapi_attempts > previous);
        wd_video_encoder_destroy(encoder);
    }
    return 0;
}
