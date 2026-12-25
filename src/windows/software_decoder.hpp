#pragma once

#include "waydisplay/wd_protocol.h"
#include "waydisplay/wd_video_caps.h"
#include "video_keyframe_recovery.h"
#include <algorithm>
#include <chrono>
#include <cstring>
#include <vector>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/cpu.h>
#include <libswscale/swscale.h>
}

namespace waydisplay {

inline const char* videoName(uint32_t codec) {
    switch (codec) {
    case WD_VIDEO_CODEC_H264: return "h264";
    case WD_VIDEO_CODEC_H265: return "h265";
    case WD_VIDEO_CODEC_AV1: return "av1";
    default: return "none";
    }
}

inline const AVCodec* softwareCodec(uint32_t codec) {
    switch (codec) {
    case WD_VIDEO_CODEC_H264: return avcodec_find_decoder_by_name("h264");
    case WD_VIDEO_CODEC_H265: return avcodec_find_decoder_by_name("hevc");
    case WD_VIDEO_CODEC_AV1: return avcodec_find_decoder_by_name("libdav1d");
    default: return nullptr;
    }
}

inline uint32_t softwareCodecs() {
    uint32_t mask = 0;
    for (auto codec : {WD_VIDEO_CODEC_H264, WD_VIDEO_CODEC_H265, WD_VIDEO_CODEC_AV1})
        if (softwareCodec(codec)) mask |= codec;
    return mask;
}

// The server sends one low-delay access unit per message, without B frames.
// Convert directly to SDL's CPU surface layout, cropping any coded padding.
class SoftwareDecoder {
    AVCodecContext* context = nullptr;
    AVPacket* packet = av_packet_alloc();
    AVFrame* frame = av_frame_alloc();
    SwsContext* scaler = nullptr;

    bool open(uint32_t codec) {
        const AVCodec* decoder = softwareCodec(codec);
        if (!decoder || !packet || !frame) return false;
        context = avcodec_alloc_context3(decoder);
        if (!context) return false;
        context->max_pixels = int64_t(WD_MAX_VIDEO_CODED_WIDTH) * WD_MAX_VIDEO_CODED_HEIGHT;
        context->thread_count = std::clamp(av_cpu_count(), 1, 4);
        context->thread_type = FF_THREAD_SLICE;
        context->flags |= AV_CODEC_FLAG_LOW_DELAY;
        return avcodec_open2(context, decoder, nullptr) == 0;
    }

  public:
    SoftwareDecoder() = default;
    SoftwareDecoder(const SoftwareDecoder&) = delete;
    ~SoftwareDecoder() {
        av_packet_free(&packet);
        av_frame_free(&frame);
        avcodec_free_context(&context);
        sws_freeContext(scaler);
    }

    void reset() {
        avcodec_free_context(&context);
        if (frame) av_frame_unref(frame);
    }

    bool decode(const wd_video_frame_payload_header& h, const uint8_t* bytes, std::vector<uint32_t>& pixels) {
        if (!context && (wd_client_video_keyframe_validate(h.codec, bytes, h.data_size) != WD_CLIENT_VIDEO_KEYFRAME_VALID ||
                         !open(h.codec))) return false;
        if (av_new_packet(packet, int(h.data_size)) < 0) return false;
        std::memcpy(packet->data, bytes, h.data_size);
        int rc = avcodec_send_packet(context, packet);
        av_packet_unref(packet);
        if (rc < 0 || avcodec_receive_frame(context, frame) < 0 || frame->decode_error_flags ||
            (frame->flags & AV_FRAME_FLAG_CORRUPT) || frame->width < h.width || frame->height < h.height ||
            frame->width > h.coded_width || frame->height > h.coded_height) [[unlikely]] return false;

        scaler = sws_getCachedContext(scaler, h.width, h.height, AVPixelFormat(frame->format),
                                      h.width, h.height, AV_PIX_FMT_BGRA, SWS_FAST_BILINEAR, nullptr, nullptr, nullptr);
        if (!scaler) return false;
        // Leave SIMD tail padding beyond the last row, never exposed to SDL.
        pixels.resize(size_t(h.width) * h.height + 16);
        uint8_t* dst[] = {reinterpret_cast<uint8_t*>(pixels.data()), nullptr, nullptr, nullptr};
        int stride[] = {int(h.width) * 4, 0, 0, 0};
        rc = sws_scale(scaler, frame->data, frame->linesize, 0, h.height, dst, stride);
        av_frame_unref(frame);
        pixels.resize(size_t(h.width) * h.height);
        return rc == h.height;
    }
};
} // namespace waydisplay
