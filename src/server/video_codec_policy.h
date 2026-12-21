#pragma once

#include "waydisplay/wd_protocol.h"
#include "waydisplay/wd_video_caps.h"

/* Select once per session. Estimate bits per pixel at the requested
 * cadence using the actual video budget after link and bitrate caps. */
static inline uint32_t wd_video_choose_codec(struct wd_video_caps encode, struct wd_video_caps decode, uint16_t width,
                                              uint16_t height, uint16_t fps, uint32_t target_kib) {
    const uint32_t common = encode.codecs & decode.codecs & WD_VIDEO_CODEC_MASK;
    if ((common & (common - 1u)) == 0)
        return common; /* Includes no match and a single explicitly requested codec. */

    const uint64_t pixels = (uint64_t)width * height * fps;
    const uint64_t bits   = (uint64_t)target_kib * 8192u;
    const bool     tight  = bits * 100u < pixels * WD_VIDEO_TIGHT_BPP_X100;
    const bool     ample  = bits * 100u >= pixels * WD_VIDEO_AMPLE_BPP_X100;
    const uint32_t both   = common & encode.hardware & decode.hardware;

    if (both)
    {
        if (tight && (both & WD_VIDEO_CODEC_AV1))
            return WD_VIDEO_CODEC_AV1;
        if (ample && (both & WD_VIDEO_CODEC_H264))
            return WD_VIDEO_CODEC_H264;
        if (both & WD_VIDEO_CODEC_H265)
            return WD_VIDEO_CODEC_H265;
        return (both & WD_VIDEO_CODEC_H264) ? WD_VIDEO_CODEC_H264 : WD_VIDEO_CODEC_AV1;
    }

    /* Avoid software AV1 in a latency-sensitive session if AVC/HEVC works.
     * The single-codec case above still permits forced or AV1-only peers. */
    if (!(common & WD_VIDEO_CODEC_H265))
        return WD_VIDEO_CODEC_H264;
    if (!(common & WD_VIDEO_CODEC_H264))
        return WD_VIDEO_CODEC_H265;

    const bool    heavy     = pixels > WD_VIDEO_HEAVY_PIXELS_PER_SECOND;
    const uint8_t enc_min   = heavy ? WD_VIDEO_HEVC_HEAVY_ENCODE_CPUS : WD_VIDEO_HEVC_ENCODE_CPUS;
    const uint8_t dec_min   = heavy ? WD_VIDEO_HEVC_HEAVY_DECODE_CPUS : WD_VIDEO_HEVC_DECODE_CPUS;
    const bool    encode_ok = (encode.hardware & WD_VIDEO_CODEC_H265) || encode.cpus >= enc_min;
    const bool    decode_ok = (decode.hardware & WD_VIDEO_CODEC_H265) || decode.cpus >= dec_min;
    if (!encode_ok || !decode_ok)
        return WD_VIDEO_CODEC_H264;

    /* With enough CPU headroom, offload encoding first, then decoding. */
    const uint32_t avc_hevc = WD_VIDEO_CODEC_H264 | WD_VIDEO_CODEC_H265;
    const uint32_t hw_enc   = encode.hardware & avc_hevc;
    const uint32_t hw_dec   = decode.hardware & avc_hevc;
    if (hw_enc && hw_enc != avc_hevc)
        return hw_enc;
    if (hw_dec && hw_dec != avc_hevc)
        return hw_dec;
    return ample ? WD_VIDEO_CODEC_H264 : WD_VIDEO_CODEC_H265;
}
