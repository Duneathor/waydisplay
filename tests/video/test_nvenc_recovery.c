#include "../test_check.h"
#include "wd_nvenc_prime.h"
#include "wd_video_encoder.h"

#include <dlfcn.h>
#include <fcntl.h>
#include <libavcodec/avcodec.h>
#include <string.h>
#include <unistd.h>

/* Replace driver calls and NVENC submission only. Exercise actual FFmpeg
 * options, frame ownership, path selection, and the final libx264 encode. */
static unsigned opens, conversions, closes, vaapi_attempts;
static AVBufferRef* pool;
static bool packet_ready, lose_device;

void* __real_dlopen(const char* name, int flags);
void* __wrap_dlopen(const char* name, int flags);
int __wrap_av_hwdevice_ctx_create(AVBufferRef** out, enum AVHWDeviceType type, const char* name, AVDictionary* opts, int flags);
struct wd_nvenc_prime* __wrap_wd_nvenc_prime_create(const char* node, int width, int height);
AVBufferRef* __wrap_wd_nvenc_prime_frames(struct wd_nvenc_prime* state);
void __wrap_wd_nvenc_prime_destroy(struct wd_nvenc_prime* state);
bool __wrap_wd_nvenc_prime_convert(struct wd_nvenc_prime* state, const struct wd_frame* input, AVFrame* frame);
int __real_avcodec_open2(AVCodecContext* ctx, const AVCodec* codec, AVDictionary** opts);
int __wrap_avcodec_open2(AVCodecContext* ctx, const AVCodec* codec, AVDictionary** opts);
int __real_avcodec_send_frame(AVCodecContext* ctx, const AVFrame* frame);
int __wrap_avcodec_send_frame(AVCodecContext* ctx, const AVFrame* frame);
int __real_avcodec_receive_packet(AVCodecContext* ctx, AVPacket* packet);
int __wrap_avcodec_receive_packet(AVCodecContext* ctx, AVPacket* packet);

void* __wrap_dlopen(const char* name, int flags) {
    (void)name;
    return __real_dlopen(NULL, flags);
}

int __wrap_av_hwdevice_ctx_create(AVBufferRef** out, enum AVHWDeviceType type, const char* name, AVDictionary* opts, int flags) {
    (void)name;
    (void)opts;
    (void)flags;
    WD_TEST_CHECK(type == AV_HWDEVICE_TYPE_VAAPI);
    ++vaapi_attempts;
    *out = NULL;
    return AVERROR(ENODEV);
}

struct wd_nvenc_prime* __wrap_wd_nvenc_prime_create(const char* node, int width, int height) {
    WD_TEST_CHECK(!strcmp(node, "/dev/dri/renderD128") && width == 322 && height == 258);
    ++opens;
    pool = av_buffer_allocz(sizeof(AVHWFramesContext));
    return (struct wd_nvenc_prime*)pool;
}

AVBufferRef* __wrap_wd_nvenc_prime_frames(struct wd_nvenc_prime* state) {
    WD_TEST_CHECK(state == (struct wd_nvenc_prime*)pool);
    return pool;
}

void __wrap_wd_nvenc_prime_destroy(struct wd_nvenc_prime* state) {
    if (state)
    {
        ++closes;
        av_buffer_unref(&pool);
    }
}

bool __wrap_wd_nvenc_prime_convert(struct wd_nvenc_prime* state, const struct wd_frame* input, AVFrame* frame) {
    WD_TEST_CHECK(state && input->storage == WD_FRAME_STORAGE_DRM_PRIME);
    if (++conversions > 1)
        return false;
    frame->format = AV_PIX_FMT_CUDA;
    frame->width = 322;
    frame->height = 258;
    frame->data[0] = frame->data[1] = pool->data;
    return true;
}

int __wrap_avcodec_open2(AVCodecContext* ctx, const AVCodec* codec, AVDictionary** opts) {
    if (!strstr(codec->name, "_nvenc"))
        return __real_avcodec_open2(ctx, codec, opts);
    WD_TEST_CHECK(ctx->pix_fmt == AV_PIX_FMT_NV12 || (ctx->pix_fmt == AV_PIX_FMT_CUDA && ctx->hw_frames_ctx));
    return 0;
}

int __wrap_avcodec_send_frame(AVCodecContext* ctx, const AVFrame* frame) {
    if (!strstr(ctx->codec->name, "_nvenc"))
        return __real_avcodec_send_frame(ctx, frame);
    if (lose_device)
        return AVERROR(EIO);
    WD_TEST_CHECK(frame->pict_type == AV_PICTURE_TYPE_I && frame->data[0] && frame->data[1]);
    packet_ready = true;
    return 0;
}

int __wrap_avcodec_receive_packet(AVCodecContext* ctx, AVPacket* packet) {
    if (!strstr(ctx->codec->name, "_nvenc"))
        return __real_avcodec_receive_packet(ctx, packet);
    if (!packet_ready)
        return AVERROR(EAGAIN);
    packet_ready = false;
    WD_TEST_CHECK(av_new_packet(packet, 16) == 0);
    memset(packet->data, 0, 16);
    packet->flags |= AV_PKT_FLAG_KEY;
    return 0;
}

int main(void) {
    if (!avcodec_find_encoder_by_name("h264_nvenc") || !avcodec_find_encoder_by_name("libx264"))
        return 77;
    struct wd_video_encoder* encoder = NULL;
    struct wd_video_encoder_config config = {
        .width = 321, .height = 257, .session_id = 1, .connection_token = 2, .content_epoch = 3,
        .codec = WD_VIDEO_CODEC_H264, .target_fps = 30, .bitrate_kib_per_second = 512,
    };
    WD_TEST_CHECK(wd_video_encoder_create(&encoder, "auto"));
    wd_video_encoder_set_render_node(encoder, "/dev/dri/renderD128");
    WD_TEST_CHECK(wd_video_encoder_configure(encoder, &config));
    WD_TEST_CHECK(wd_video_encoder_supports_drm_prime(encoder) && opens == 1 && !vaapi_attempts);

    struct wd_frame frame;
    wd_frame_init(&frame);
    struct wd_frame_drm_plane plane = {.fd = open("/dev/null", O_RDONLY), .stride = 321 * 4};
    WD_TEST_CHECK(wd_frame_set_drm_prime_dup(&frame, 321, 257, 0x34325258, 500000, &plane, 1));
    close(plane.fd);
    struct wd_video_encoder_packet packet = {0};
    WD_TEST_CHECK(wd_video_encoder_encode_frame(encoder, &frame, &packet));
    WD_TEST_CHECK(packet.data && packet.header.frame_id == 1);
    wd_video_encoder_packet_release(&packet);

    WD_TEST_CHECK(!wd_video_encoder_encode_frame(encoder, &frame, &packet));
    WD_TEST_CHECK(!wd_video_encoder_supports_drm_prime(encoder) && closes == 1);
    wd_frame_reset(&frame);
    WD_TEST_CHECK(wd_video_encoder_configure(encoder, &config));
    WD_TEST_CHECK(!wd_video_encoder_supports_drm_prime(encoder) && wd_video_encoder_is_nvenc(encoder) && opens == 1);
#if WAYDISPLAY_TEST_VAAPI_VPP
    WD_TEST_CHECK(vaapi_attempts > 0);
#endif
    static uint32_t pixels[321 * 257];
    struct wd_video_encoder_input_xrgb8888 input = {pixels, 321, 257, 321, 1000000};
    WD_TEST_CHECK(wd_video_encoder_encode_xrgb8888(encoder, &input, &packet));
    WD_TEST_CHECK(packet.header.frame_id == 2 && (packet.header.flags & WD_VIDEO_FRAME_KEYFRAME));
    wd_video_encoder_packet_release(&packet);

    lose_device = true;
    input.pts_usec += 33333;
    WD_TEST_CHECK(wd_video_encoder_encode_xrgb8888(encoder, &input, &packet));
    WD_TEST_CHECK(packet.data && packet.header.frame_id == 3 && (packet.header.flags & WD_VIDEO_FRAME_KEYFRAME));
    WD_TEST_CHECK(packet.header.pts_usec == input.pts_usec && !strcmp(wd_video_encoder_backend_name(encoder), "libx264"));
    wd_video_encoder_packet_release(&packet);
    wd_video_encoder_destroy(encoder);
    return 0;
}
