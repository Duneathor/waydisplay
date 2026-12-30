#include "video_decoder.hpp"

#include "video_decoder_conversion.hpp"
#include "waydisplay/wd_log.h"

#include <algorithm>
#include <climits>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <limits>
#include <new>
#include <vector>

#ifndef WAYDISPLAY_HAVE_H265_CLIENT_DECODER
#define WAYDISPLAY_HAVE_H265_CLIENT_DECODER 0
#endif

#ifndef WAYDISPLAY_HAVE_H264_CLIENT_DECODER
#define WAYDISPLAY_HAVE_H264_CLIENT_DECODER 0
#endif

#ifndef WAYDISPLAY_HAVE_AV1_CLIENT_DECODER
#define WAYDISPLAY_HAVE_AV1_CLIENT_DECODER 0
#endif

#ifndef WAYDISPLAY_HAVE_VAAPI_CLIENT_DECODER
#define WAYDISPLAY_HAVE_VAAPI_CLIENT_DECODER 0
#endif

#if WAYDISPLAY_HAVE_H265_CLIENT_DECODER || WAYDISPLAY_HAVE_H264_CLIENT_DECODER || WAYDISPLAY_HAVE_AV1_CLIENT_DECODER
extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/buffer.h>
#include <libavutil/cpu.h>
#include <libavutil/error.h>
#include <libavutil/frame.h>
#include <libavutil/hwcontext.h>
#if WAYDISPLAY_HAVE_VAAPI_CLIENT_DECODER
#include <libavutil/hwcontext_drm.h>
#include <libavutil/hwcontext_vaapi.h>
#include <va/va.h>
#endif
#include <libavutil/pixdesc.h>
#include <libavutil/pixfmt.h>
#include <libswscale/swscale.h>
}

#include "../common/wd_vaapi_device.h"
#endif

namespace waydisplay {

#if WAYDISPLAY_HAVE_H265_CLIENT_DECODER || WAYDISPLAY_HAVE_H264_CLIENT_DECODER || WAYDISPLAY_HAVE_AV1_CLIENT_DECODER
namespace {

struct SubmittedFrameMetadata {
    wd_video_frame_payload_header header{};
    int64_t                       codec_pts = AV_NOPTS_VALUE;
};

struct QueuedDecodedFrame {
    ClientDecodedVideoFrame metadata{};
    ClientVideoFrameBuffer  buffer{};
};

void release_owned_packet_buffer(void* opaque, uint8_t*) {
    wd_buffer_release(static_cast<wd_buffer*>(opaque));
}

bool packet_owner_view(const ClientVideoPacket& packet, size_t& offset) {
    offset = 0;
    if (!packet.owner || !packet.data || packet.header.data_size == 0)
    {
        return false;
    }

    const uint8_t* base = wd_buffer_const_data(packet.owner);
    if (!base)
    {
        return false;
    }

    const uintptr_t base_address = reinterpret_cast<uintptr_t>(base);
    const uintptr_t data_address = reinterpret_cast<uintptr_t>(packet.data);
    if (data_address < base_address)
    {
        return false;
    }

    const uintptr_t distance = data_address - base_address;
    if (distance > static_cast<uintptr_t>(SIZE_MAX))
    {
        return false;
    }
    offset = static_cast<size_t>(distance);

    const size_t data_size = static_cast<size_t>(packet.header.data_size);
    if (!wd_buffer_range_valid(packet.owner, offset, data_size))
    {
        return false;
    }

    const size_t end      = offset + data_size;
    const size_t capacity = wd_buffer_capacity(packet.owner);
    if (end > capacity || capacity - end < AV_INPUT_BUFFER_PADDING_SIZE)
    {
        return false;
    }

    for (size_t i = 0; i < AV_INPUT_BUFFER_PADDING_SIZE; ++i)
    {
        if (base[end + i] != 0)
        {
            return false;
        }
    }
    return true;
}

bool bind_decoder_packet(AVPacket* destination, const ClientVideoPacket& packet, bool& zero_copy) {
    zero_copy = false;
    if (!destination || !packet.data || packet.header.data_size == 0 || packet.header.data_size > static_cast<uint32_t>(INT_MAX))
    {
        return false;
    }

    av_packet_unref(destination);

    size_t owner_offset = 0;
    if (packet_owner_view(packet, owner_offset))
    {
        wd_buffer* retained = wd_buffer_retain(packet.owner);
        if (!retained)
        {
            return false;
        }

        AVBufferRef* ref = av_buffer_create(wd_buffer_data(retained), wd_buffer_capacity(retained), release_owned_packet_buffer, retained,
                                            AV_BUFFER_FLAG_READONLY);
        if (!ref)
        {
            wd_buffer_release(retained);
            return false;
        }

        destination->buf  = ref;
        destination->data = wd_buffer_data(retained) + owner_offset;
        destination->size = static_cast<int>(packet.header.data_size);
        zero_copy         = true;
        return true;
    }

    if (av_new_packet(destination, static_cast<int>(packet.header.data_size)) < 0)
    {
        return false;
    }
    std::memcpy(destination->data, packet.data, packet.header.data_size);
    return true;
}

} // namespace
#endif

struct ClientVideoDecoder {
    ClientVideoDecoderConfig config{};
    bool                     configured = false;
    ClientVideoFrameBuffer   output{};
    ClientDecodedVideoFrame  output_metadata{};
    bool                     output_ready         = false;
    uint64_t                 zero_copy_inputs     = 0;
    uint64_t                 copied_inputs        = 0;
    uint64_t                 gpu_output_frames    = 0;
    uint64_t                 gpu_output_fallbacks = 0;

#if WAYDISPLAY_HAVE_H265_CLIENT_DECODER || WAYDISPLAY_HAVE_H264_CLIENT_DECODER || WAYDISPLAY_HAVE_AV1_CLIENT_DECODER
    const AVCodec*                      codec                  = nullptr;
    AVCodecContext*                     codec_ctx              = nullptr;
    AVFrame*                            frame                  = nullptr;
    AVFrame*                            sw_frame               = nullptr;
    AVFrame*                            converted_frame        = nullptr;
    AVPacket*                           packet                 = nullptr;
    SwsContext*                         sws_ctx                = nullptr;
    AVBufferRef*                        hw_device_ctx          = nullptr;
    bool                                vaapi_requested        = false;
    bool                                vaapi_required         = false;
    bool                                using_vaapi            = false;
    bool                                vaapi_auto_disabled    = false;
    bool                                vaapi_disable_logged   = false;
    bool                                vaapi_probe_complete   = false;
    uint32_t                            vaapi_supported_codecs = 0;
    std::vector<SubmittedFrameMetadata> submitted_frames{};
    std::deque<QueuedDecodedFrame>      decoded_frames{};
#endif
};

#if WAYDISPLAY_HAVE_H265_CLIENT_DECODER || WAYDISPLAY_HAVE_H264_CLIENT_DECODER || WAYDISPLAY_HAVE_AV1_CLIENT_DECODER
void release_decoder_backend(ClientVideoDecoder* decoder) {
    if (!decoder)
    {
        return;
    }

    sws_freeContext(decoder->sws_ctx);
    decoder->sws_ctx = nullptr;

    av_packet_free(&decoder->packet);
    av_frame_free(&decoder->converted_frame);
    av_frame_free(&decoder->sw_frame);
    av_frame_free(&decoder->frame);
    avcodec_free_context(&decoder->codec_ctx);
    av_buffer_unref(&decoder->hw_device_ctx);
    decoder->vaapi_requested = false;
    decoder->vaapi_required  = false;
    decoder->using_vaapi     = false;
    decoder->submitted_frames.clear();
    decoder->decoded_frames.clear();
    decoder->output_metadata = ClientDecodedVideoFrame{};
    decoder->output_ready    = false;
}

#if WAYDISPLAY_HAVE_AV1_CLIENT_DECODER
/* FFmpeg's native decoder named "av1" currently requires a hardware
 * accelerator: returning AV_PIX_FMT_YUV420P from get_format does NOT turn it
 * into a software decoder. Select an actual software implementation. */
const AVCodec* find_av1_software_decoder() {
    const AVCodec* codec = avcodec_find_decoder_by_name("libdav1d");
    if (!codec)
    {
        codec = avcodec_find_decoder_by_name("libaom-av1");
    }
    return codec;
}
#endif

/* Only select native H.264/HEVC decoders. Some distribution FFmpeg builds
 * expose hardware-only wrappers or an OpenH264 placeholder under these codec
 * IDs, even when native software decoding is unavailable. Advertising those
 * as software decoders can negotiate a stream that cannot be decoded. */
const AVCodec* find_decoder_for_codec(uint32_t codec) {
    switch (codec)
    {
#if WAYDISPLAY_HAVE_H264_CLIENT_DECODER
    case WD_VIDEO_CODEC_H264:
        return avcodec_find_decoder_by_name("h264");
#endif
#if WAYDISPLAY_HAVE_H265_CLIENT_DECODER
    case WD_VIDEO_CODEC_H265:
        return avcodec_find_decoder_by_name("hevc");
#endif
#if WAYDISPLAY_HAVE_AV1_CLIENT_DECODER
    case WD_VIDEO_CODEC_AV1:
        return avcodec_find_decoder(AV_CODEC_ID_AV1);
#endif
    default:
        return nullptr;
    }
}

uint32_t supported_software_decoder_codecs() {
    uint32_t codecs = 0;
#if WAYDISPLAY_HAVE_H264_CLIENT_DECODER
    if (find_decoder_for_codec(WD_VIDEO_CODEC_H264))
    {
        codecs |= WD_VIDEO_CODEC_H264;
    }
#endif
#if WAYDISPLAY_HAVE_H265_CLIENT_DECODER
    if (find_decoder_for_codec(WD_VIDEO_CODEC_H265))
    {
        codecs |= WD_VIDEO_CODEC_H265;
    }
#endif
#if WAYDISPLAY_HAVE_AV1_CLIENT_DECODER
    /* FFmpeg's native av1 decoder may be hardware-only.  Only advertise a
     * software AV1 path when an implementation that can actually decode in
     * software is present. */
    if (find_av1_software_decoder())
    {
        codecs |= WD_VIDEO_CODEC_AV1;
    }
#endif
    return codecs;
}

#if WAYDISPLAY_HAVE_VAAPI_CLIENT_DECODER
static bool supports_vaapi_decode(const AVCodec* codec) {
    if (!codec)
        return false;
    for (int i = 0; const auto* config = avcodec_get_hw_config(codec, i); ++i)
    {
        if (config->device_type == AV_HWDEVICE_TYPE_VAAPI && config->pix_fmt == AV_PIX_FMT_VAAPI &&
            (config->methods & AV_CODEC_HW_CONFIG_METHOD_HW_DEVICE_CTX) != 0)
            return true;
    }
    return false;
}

static bool vaapi_profile_has_vld(VADisplay display, VAProfile profile) {
    if (!display)
    {
        return false;
    }

    const int capacity = vaMaxNumEntrypoints(display);
    if (capacity <= 0)
    {
        return false;
    }
    std::vector<VAEntrypoint> entrypoints(static_cast<size_t>(capacity));
    int                       count = 0;
    if (vaQueryConfigEntrypoints(display, profile, entrypoints.data(), &count) != VA_STATUS_SUCCESS || count < 0 || count > capacity)
    {
        return false;
    }
    return std::find(entrypoints.begin(), entrypoints.begin() + count, VAEntrypointVLD) != entrypoints.begin() + count;
}

static uint32_t vaapi_device_decode_codecs(const AVBufferRef* device) {
    if (!device || !device->data)
    {
        return 0;
    }
    const auto*     hw_device = reinterpret_cast<const AVHWDeviceContext*>(device->data);
    const auto*     va_device = hw_device ? static_cast<const AVVAAPIDeviceContext*>(hw_device->hwctx) : nullptr;
    const VADisplay display   = va_device ? va_device->display : nullptr;
    if (!display)
    {
        return 0;
    }

    const int profile_capacity = vaMaxNumProfiles(display);
    if (profile_capacity <= 0)
    {
        return 0;
    }
    std::vector<VAProfile> profiles(static_cast<size_t>(profile_capacity));
    int                    count = 0;
    if (vaQueryConfigProfiles(display, profiles.data(), &count) != VA_STATUS_SUCCESS || count < 0 || count > profile_capacity)
    {
        return 0;
    }
    const auto has_profile = [&](VAProfile profile) {
        return std::find(profiles.begin(), profiles.begin() + count, profile) != profiles.begin() + count &&
               vaapi_profile_has_vld(display, profile);
    };

    uint32_t codecs = 0;
#if WAYDISPLAY_HAVE_H264_CLIENT_DECODER
    /* A Main/Baseline-only decoder cannot promise to handle High streams. */
    if (supports_vaapi_decode(find_decoder_for_codec(WD_VIDEO_CODEC_H264)) && has_profile(VAProfileH264High))
    {
        codecs |= WD_VIDEO_CODEC_H264;
    }
#endif
#if WAYDISPLAY_HAVE_H265_CLIENT_DECODER
    if (supports_vaapi_decode(find_decoder_for_codec(WD_VIDEO_CODEC_H265)) && has_profile(VAProfileHEVCMain))
    {
        codecs |= WD_VIDEO_CODEC_H265;
    }
#endif
#if WAYDISPLAY_HAVE_AV1_CLIENT_DECODER
    if (supports_vaapi_decode(avcodec_find_decoder_by_name("av1")) && has_profile(VAProfileAV1Profile0))
    {
        codecs |= WD_VIDEO_CODEC_AV1;
    }
#endif
    return codecs;
}

static bool vaapi_device_matches_decode_codec(const AVBufferRef* device, void* userdata) {
    if (!userdata)
    {
        return false;
    }
    const uint32_t codec = *static_cast<const uint32_t*>(userdata);
    return (vaapi_device_decode_codecs(device) & codec) != 0;
}

static bool open_vaapi_decode_device(uint32_t codec, AVBufferRef** out_device, char* selected_device, size_t selected_size) {
    if (!out_device || (codec != WD_VIDEO_CODEC_H264 && codec != WD_VIDEO_CODEC_H265 && codec != WD_VIDEO_CODEC_AV1))
    {
        return false;
    }
    return wd_vaapi_open_matching_device(out_device, selected_device, selected_size, nullptr, vaapi_device_matches_decode_codec, &codec) >= 0;
}

static uint32_t supported_vaapi_decoder_codecs(ClientVideoDecoder* decoder) {
    if (!decoder)
    {
        return 0;
    }
    if (decoder->vaapi_probe_complete)
    {
        return decoder->vaapi_supported_codecs;
    }

    decoder->vaapi_probe_complete = true;
    for (const uint32_t codec : {WD_VIDEO_CODEC_H264, WD_VIDEO_CODEC_H265, WD_VIDEO_CODEC_AV1})
    {
        AVBufferRef* device = nullptr;
        if (open_vaapi_decode_device(codec, &device, nullptr, 0))
        {
            decoder->vaapi_supported_codecs |= codec;
        }
        av_buffer_unref(&device);
    }
    WD_LOG_DEBUG("VAAPI video decode codecs: h264=%s h265=%s av1=%s",
                 (decoder->vaapi_supported_codecs & WD_VIDEO_CODEC_H264) != 0 ? "yes" : "no",
                 (decoder->vaapi_supported_codecs & WD_VIDEO_CODEC_H265) != 0 ? "yes" : "no",
                 (decoder->vaapi_supported_codecs & WD_VIDEO_CODEC_AV1) != 0 ? "yes" : "no");
    return decoder->vaapi_supported_codecs;
}
#else
static uint32_t supported_vaapi_decoder_codecs(ClientVideoDecoder*) {
    return 0;
}
#endif

static uint32_t supported_decoder_codecs_for_mode(ClientVideoDecoder* decoder, uint8_t decode_mode) {
    switch (decode_mode)
    {
    case WD_CLIENT_VIDEO_DECODER_SOFTWARE:
        return supported_software_decoder_codecs();
    case WD_CLIENT_VIDEO_DECODER_VAAPI:
        return supported_vaapi_decoder_codecs(decoder);
    case WD_CLIENT_VIDEO_DECODER_AUTO:
        return supported_software_decoder_codecs() |
               (decoder && !decoder->vaapi_auto_disabled ? supported_vaapi_decoder_codecs(decoder) : 0u);
    case WD_CLIENT_VIDEO_DECODER_OFF:
    default:
        return 0;
    }
}

bool decoder_config_matches(const ClientVideoDecoder* decoder, const ClientVideoDecoderConfig& config) {
    return decoder && decoder->configured && decoder->codec_ctx && decoder->config.session_id == config.session_id &&
           decoder->config.connection_token == config.connection_token && decoder->config.content_epoch == config.content_epoch &&
           decoder->config.width == config.width && decoder->config.height == config.height &&
           decoder->config.coded_width == config.coded_width && decoder->config.coded_height == config.coded_height &&
           decoder->config.target_fps == config.target_fps && decoder->config.codec == config.codec &&
           decoder->config.decode_mode == config.decode_mode;
}

#if WAYDISPLAY_HAVE_VAAPI_CLIENT_DECODER
/* A decoder advertising an AV_HWDEVICE_TYPE_VAAPI configuration does not
 * establish that the selected GPU supports that codec. In particular, an AV1
 * encoder may be present on devices without AV1 Profile 0 *decoding*. Check
 * the actual libva display before passing a hardware context to FFmpeg. */
/* libavcodec's default get_format may select a hardware pixel format even
 * without an attached device. AV1 in particular advertises VAAPI/CUDA/
 * VDPAU/Vulkan before software YUV: after a rejected AV1 VAAPI probe, that
 * default causes "Failed to get pixel format" instead of software fallback.
 * Always choose software explicitly unless an allowed VAAPI device exists. */
AVPixelFormat select_decoder_hw_format(AVCodecContext* codec_ctx, const AVPixelFormat* formats) {
    auto*      decoder = codec_ctx ? static_cast<ClientVideoDecoder*>(codec_ctx->opaque) : nullptr;
    const bool can_use_vaapi =
        decoder && decoder->vaapi_requested && !decoder->vaapi_auto_disabled && codec_ctx && codec_ctx->hw_device_ctx;
    AVPixelFormat software_format = AV_PIX_FMT_NONE;
    for (const AVPixelFormat* fmt = formats; fmt && *fmt != AV_PIX_FMT_NONE; ++fmt)
    {
        if (*fmt == AV_PIX_FMT_VAAPI && can_use_vaapi)
        {
            decoder->using_vaapi = true;
            return *fmt;
        }
        const AVPixFmtDescriptor* descriptor = av_pix_fmt_desc_get(*fmt);
        if (software_format == AV_PIX_FMT_NONE && descriptor && (descriptor->flags & AV_PIX_FMT_FLAG_HWACCEL) == 0)
        {
            software_format = *fmt;
        }
    }

    if (decoder)
    {
        decoder->using_vaapi = false;
    }
    /* An explicit VAAPI request must not silently decode in software. */
    return decoder && decoder->vaapi_required ? AV_PIX_FMT_NONE : software_format;
}
#endif

bool mark_vaapi_auto_failed(ClientVideoDecoder* decoder, const char* reason) {
#if WAYDISPLAY_HAVE_VAAPI_CLIENT_DECODER
    if (!decoder || decoder->vaapi_required || !decoder->vaapi_requested)
    {
        return false;
    }

    decoder->vaapi_auto_disabled = true;
    decoder->using_vaapi         = false;
    if (!decoder->vaapi_disable_logged)
    {
        WD_LOG_WARN("VAAPI video decode failed%s%s; falling back to software decode", reason && *reason ? ": " : "",
                    reason && *reason ? reason : "");
        decoder->vaapi_disable_logged = true;
    }
    return true;
#else
    (void)decoder;
    (void)reason;
    return false;
#endif
}

bool transfer_hw_frame_if_needed(ClientVideoDecoder* decoder, AVFrame** frame) {
    if (!decoder || !frame || !*frame)
    {
        return false;
    }

#if WAYDISPLAY_HAVE_VAAPI_CLIENT_DECODER
    if ((*frame)->format == AV_PIX_FMT_VAAPI)
    {
        if (!decoder->sw_frame)
        {
            decoder->sw_frame = av_frame_alloc();
            if (!decoder->sw_frame)
            {
                mark_vaapi_auto_failed(decoder, "software transfer frame allocation failed");
                return false;
            }
        }
        av_frame_unref(decoder->sw_frame);
        if (av_hwframe_transfer_data(decoder->sw_frame, *frame, 0) < 0)
        {
            mark_vaapi_auto_failed(decoder, "hardware frame transfer failed");
            return false;
        }
        *frame = decoder->sw_frame;
    }
#endif

    return true;
}

#if WAYDISPLAY_HAVE_VAAPI_CLIENT_DECODER
bool export_vaapi_frame_to_drm(ClientVideoDecoder* decoder, const wd_video_frame_payload_header& header, ClientVideoFrameBuffer* output,
                               ClientDecodedVideoFrame* out_frame) {
    if (!decoder || !decoder->frame || !output || !out_frame || !decoder->config.prefer_gpu_output ||
        decoder->frame->format != AV_PIX_FMT_VAAPI)
    {
        return false;
    }

    AVFrame* drm_frame = av_frame_alloc();
    if (!drm_frame)
    {
        decoder->gpu_output_fallbacks++;
        return false;
    }
    drm_frame->format = AV_PIX_FMT_DRM_PRIME;

    const int rc = av_hwframe_map(drm_frame, decoder->frame, AV_HWFRAME_MAP_READ);
    if (rc < 0 || !drm_frame->data[0])
    {
        av_frame_free(&drm_frame);
        decoder->gpu_output_fallbacks++;
        return false;
    }

    const AVDRMFrameDescriptor* descriptor = reinterpret_cast<const AVDRMFrameDescriptor*>(drm_frame->data[0]);
    // VAAPI drivers can describe NV12 as a composed layer or separate R8 and GR88 layers.
    constexpr uint32_t nv12     = UINT32_C(0x3231564e);
    const auto&        layer    = descriptor->layers[0];
    const bool         composed = descriptor->nb_layers == 1 && layer.format == nv12 && layer.nb_planes == 2;
    const bool         separate = descriptor->nb_layers == 2 && layer.format == UINT32_C(0x20203852) && layer.nb_planes == 1 &&
                                  descriptor->layers[1].format == UINT32_C(0x38385247) && descriptor->layers[1].nb_planes == 1;
    const auto*        frames =
        decoder->frame->hw_frames_ctx ? reinterpret_cast<const AVHWFramesContext*>(decoder->frame->hw_frames_ctx->data) : nullptr;
    if ((!composed && !separate) || !frames || frames->sw_format != AV_PIX_FMT_NV12 || descriptor->nb_objects < 1 ||
        descriptor->nb_objects > AV_DRM_MAX_PLANES)
    {
        av_frame_free(&drm_frame);
        ++decoder->gpu_output_fallbacks;
        return false;
    }
    wd_frame_drm_plane          planes[WD_FRAME_MAX_PLANES]{};
    for (int i = 0; i < 2; ++i)
    {
        const auto& plane        = separate ? descriptor->layers[i].planes[0] : layer.planes[i];
        const int   object_index = plane.object_index;
        if (object_index < 0 || object_index >= descriptor->nb_objects || plane.pitch <= 0 || plane.offset < 0 || plane.pitch > INT32_MAX ||
            plane.offset > INT32_MAX)
        {
            av_frame_free(&drm_frame);
            decoder->gpu_output_fallbacks++;
            return false;
        }
        const AVDRMObjectDescriptor& object = descriptor->objects[object_index];
        planes[i].fd                        = object.fd;
        planes[i].stride                    = plane.pitch;
        planes[i].offset                    = plane.offset;
        planes[i].modifier                  = object.format_modifier;
    }

    output->clear();
    if (!wd_frame_set_drm_prime_dup(&output->gpu_frame, header.width, header.height, nv12, header.pts_usec, planes, 2))
    {
        av_frame_free(&drm_frame);
        decoder->gpu_output_fallbacks++;
        return false;
    }

    AVFrame* retained = av_frame_clone(decoder->frame);
    if (!retained)
    {
        output->clear();
        av_frame_free(&drm_frame);
        return false;
    }
    output->hardware_surface = std::shared_ptr<void>(retained, [](void* ptr) {
        auto* held = static_cast<AVFrame*>(ptr);
        av_frame_free(&held);
    });
    output->bt709            = retained->colorspace == AVCOL_SPC_BT709;
    output->full_range       = retained->color_range == AVCOL_RANGE_JPEG;
    output->format = ClientVideoPixelFormat::DRMPrime;
    output->width  = header.width;
    output->height = header.height;
    client_video_decoder_assign_metadata(header, *out_frame);
    out_frame->format = ClientVideoPixelFormat::DRMPrime;
    decoder->gpu_output_frames++;
    av_frame_free(&drm_frame);
    return true;
}
#endif

bool convert_decoder_frame(ClientVideoDecoder* decoder, const wd_video_frame_payload_header& header, ClientVideoFrameBuffer* output,
                           ClientDecodedVideoFrame* out_frame) {
    if (!decoder || !decoder->frame || !output || !out_frame) [[unlikely]]
    {
        return false;
    }

#if WAYDISPLAY_HAVE_VAAPI_CLIENT_DECODER
    if (export_vaapi_frame_to_drm(decoder, header, output, out_frame))
    {
        return true;
    }
#endif

    AVFrame* src_frame = decoder->frame;
    if (!transfer_hw_frame_if_needed(decoder, &src_frame)) [[unlikely]]
    {
        return false;
    }

    if (src_frame->width <= 0 || src_frame->height <= 0 || header.width == 0 || header.height == 0) [[unlikely]]
    {
        return false;
    }

    const uint16_t coded_width  = header.coded_width != 0 ? header.coded_width : static_cast<uint16_t>(src_frame->width);
    const uint16_t coded_height = header.coded_height != 0 ? header.coded_height : static_cast<uint16_t>(src_frame->height);
    if (coded_width < header.width || coded_height < header.height || src_frame->width < coded_width || src_frame->height < coded_height)
        [[unlikely]]
    {
        return false;
    }

    /* Keep decoded video in planar 4:2:0. SDL can upload this directly to an
     * IYUV texture, avoiding BGRA conversion and cutting CPU-to-GPU upload
     * traffic from four bytes to roughly one and a half bytes per pixel. */
    const auto src_format     = static_cast<AVPixelFormat>(src_frame->format);

    /* Both layouts already contain the final 4:2:0 pixel grid. A direct
     * visible-plane copy avoids swscale's conversion path and ignores codec
     * padding at the right/bottom edges. */
    bool copied = false;
    if (src_format == AV_PIX_FMT_YUV420P || src_format == AV_PIX_FMT_NV12)
    {
        const uint8_t* const src_planes[3] = {src_frame->data[0], src_frame->data[1], src_frame->data[2]};
        copied                             = client_video_decoder_copy_visible_planes(
            src_format == AV_PIX_FMT_NV12 ? ClientVideoPlaneLayout::NV12 : ClientVideoPlaneLayout::YUV420P, src_planes, src_frame->linesize,
            coded_width, coded_height, header.width, header.height, *output);
    }
    if (!copied)
    {
        /* Convert the coded grid into FFmpeg-owned aligned planes, then crop
         * to the visible grid. Tight SDL-facing storage is not a SIMD target. */
        if (!decoder->converted_frame)
            decoder->converted_frame = av_frame_alloc();
        AVFrame* converted = decoder->converted_frame;
        if (!converted)
            return false;
        if (!converted->buf[0] || converted->width != coded_width || converted->height != coded_height)
        {
            av_frame_unref(converted);
            converted->format = AV_PIX_FMT_YUV420P;
            converted->width = coded_width;
            converted->height = coded_height;
            if (av_frame_get_buffer(converted, WD_VIDEO_FFMPEG_FRAME_ALIGNMENT) < 0)
                return false;
        }
        if (av_frame_make_writable(converted) < 0)
            return false;
        const int scaler_flags = WD_VIDEO_SCALER_USE_FAST_BILINEAR ? SWS_FAST_BILINEAR : SWS_BILINEAR;
        decoder->sws_ctx = sws_getCachedContext(decoder->sws_ctx, coded_width, coded_height, src_format, coded_width, coded_height,
                                                AV_PIX_FMT_YUV420P, scaler_flags, nullptr, nullptr, nullptr);
        if (!decoder->sws_ctx || sws_scale(decoder->sws_ctx, src_frame->data, src_frame->linesize, 0, coded_height,
                                          converted->data, converted->linesize) != coded_height)
            return false;
        const uint8_t* const planes[3] = {converted->data[0], converted->data[1], converted->data[2]};
        if (!client_video_decoder_copy_visible_planes(ClientVideoPlaneLayout::YUV420P, planes, converted->linesize,
                                                       coded_width, coded_height, header.width, header.height, *output))
            return false;
    }

    client_video_decoder_assign_metadata(header, *out_frame);

    return true;
}

bool take_submitted_metadata(ClientVideoDecoder* decoder, wd_video_frame_payload_header* header) {
    if (!decoder || !decoder->frame || !header || decoder->submitted_frames.empty())
    {
        return false;
    }

    auto          metadata     = decoder->submitted_frames.end();
    const int64_t timestamps[] = {
        decoder->frame->pts,
        decoder->frame->best_effort_timestamp,
    };
    for (const int64_t codec_pts : timestamps)
    {
        if (codec_pts == AV_NOPTS_VALUE)
        {
            continue;
        }
        metadata = std::find_if(decoder->submitted_frames.begin(), decoder->submitted_frames.end(),
                                [codec_pts](const SubmittedFrameMetadata& candidate) { return candidate.codec_pts == codec_pts; });
        if (metadata != decoder->submitted_frames.end())
        {
            break;
        }
    }
    if (metadata == decoder->submitted_frames.end())
    {
        if (decoder->submitted_frames.size() != 1)
        {
            return false;
        }
        metadata = decoder->submitted_frames.begin();
    }

    *header = metadata->header;
    decoder->submitted_frames.erase(metadata);
    return true;
}

bool queue_decoder_frame(ClientVideoDecoder* decoder) {
    if (!decoder || decoder->decoded_frames.size() >= WD_CLIENT_VIDEO_DECODED_QUEUE_CAPACITY) [[unlikely]]
    {
        return false;
    }

    wd_video_frame_payload_header header{};
    if (!take_submitted_metadata(decoder, &header))
    {
        return false;
    }

    QueuedDecodedFrame queued{};
    if (decoder->decoded_frames.empty() && !decoder->output_ready)
    {
        queued.buffer = std::move(decoder->output);
    }
    if (!convert_decoder_frame(decoder, header, &queued.buffer, &queued.metadata))
    {
        return false;
    }

    try
    { decoder->decoded_frames.push_back(std::move(queued)); }
    catch (...)
    { return false; }
    return true;
}

bool receive_decoder_frames(ClientVideoDecoder* decoder) {
    if (!decoder || !decoder->codec_ctx || !decoder->frame)
    {
        return false;
    }

    for (;;)
    {
        av_frame_unref(decoder->frame);
        const int rc = avcodec_receive_frame(decoder->codec_ctx, decoder->frame);
        if (rc == AVERROR(EAGAIN) || rc == AVERROR_EOF) [[likely]]
        {
            return true;
        }
        if (rc < 0) [[unlikely]]
        {
            if (rc != AVERROR_INVALIDDATA)
            {
                mark_vaapi_auto_failed(decoder, "hardware frame receive failed");
            }
            return false;
        }
        if (!queue_decoder_frame(decoder)) [[unlikely]]
        {
            av_frame_unref(decoder->frame);
            return false;
        }
    }
}

bool activate_next_output(ClientVideoDecoder* decoder, ClientDecodedVideoFrame* out_frame) {
    if (!decoder || decoder->output_ready || decoder->decoded_frames.empty())
    {
        return false;
    }

    QueuedDecodedFrame queued = std::move(decoder->decoded_frames.front());
    decoder->decoded_frames.pop_front();
    decoder->output          = std::move(queued.buffer);
    decoder->output_metadata = queued.metadata;
    decoder->output_ready    = true;
    if (out_frame)
    {
        *out_frame = decoder->output_metadata;
    }
    return true;
}
#endif

bool ClientVideoFrameBuffer::download_nv12() {
#if WAYDISPLAY_HAVE_VAAPI_CLIENT_DECODER &&                                                                                                \
    (WAYDISPLAY_HAVE_H265_CLIENT_DECODER || WAYDISPLAY_HAVE_H264_CLIENT_DECODER || WAYDISPLAY_HAVE_AV1_CLIENT_DECODER)
    if (!gpu_valid() || !hardware_surface)
        return false;
    AVFrame* cpu = av_frame_alloc();
    if (!cpu)
        return false;
    bool ok = av_hwframe_transfer_data(cpu, static_cast<AVFrame*>(hardware_surface.get()), 0) >= 0 && cpu->format == AV_PIX_FMT_NV12 &&
              cpu->width >= int(width) && cpu->height >= int(height);
    if (ok)
    {
        const uint8_t* planes[3] = {cpu->data[0], cpu->data[1], nullptr};
        ok = client_video_decoder_copy_visible_planes(ClientVideoPlaneLayout::NV12, planes, cpu->linesize, cpu->width, cpu->height, width,
                                                      height, *this);
    }
    av_frame_free(&cpu);
    return ok;
#else
    return false;
#endif
}

bool client_video_decoder_create(ClientVideoDecoder** out_decoder) {
    if (!out_decoder)
    {
        return false;
    }

    *out_decoder = new (std::nothrow) ClientVideoDecoder();
#if WAYDISPLAY_HAVE_H265_CLIENT_DECODER || WAYDISPLAY_HAVE_H264_CLIENT_DECODER || WAYDISPLAY_HAVE_AV1_CLIENT_DECODER
    if (*out_decoder)
    {
        (*out_decoder)->codec = nullptr;
        try
        { (*out_decoder)->submitted_frames.reserve(WD_CLIENT_VIDEO_METADATA_QUEUE_CAPACITY); }
        catch (...)
        {
            delete *out_decoder;
            *out_decoder = nullptr;
        }
    }
#endif
    return *out_decoder != nullptr;
}

void client_video_decoder_destroy(ClientVideoDecoder* decoder) {
#if WAYDISPLAY_HAVE_H265_CLIENT_DECODER || WAYDISPLAY_HAVE_H264_CLIENT_DECODER || WAYDISPLAY_HAVE_AV1_CLIENT_DECODER
    release_decoder_backend(decoder);
#endif
    delete decoder;
}

void client_video_decoder_reset(ClientVideoDecoder* decoder) {
    if (!decoder)
    {
        return;
    }

#if WAYDISPLAY_HAVE_H265_CLIENT_DECODER || WAYDISPLAY_HAVE_H264_CLIENT_DECODER || WAYDISPLAY_HAVE_AV1_CLIENT_DECODER
    release_decoder_backend(decoder);
    decoder->codec = nullptr;
#endif

    decoder->config     = ClientVideoDecoderConfig{};
    decoder->configured = false;
    decoder->output.clear();
    decoder->output_metadata = ClientDecodedVideoFrame{};
    decoder->output_ready    = false;
}

bool client_video_decoder_swap_output_frame(ClientVideoDecoder* decoder, ClientVideoFrameBuffer& frame) {
    if (!decoder || !decoder->output_ready || !decoder->output.valid())
    {
        return false;
    }

    std::swap(frame, decoder->output);
    decoder->output_metadata = ClientDecodedVideoFrame{};
    decoder->output_ready    = false;
    return true;
}

bool client_video_decoder_take_frame(ClientVideoDecoder* decoder, ClientDecodedVideoFrame* out_frame) {
    if (out_frame)
    {
        *out_frame = ClientDecodedVideoFrame{};
    }
#if WAYDISPLAY_HAVE_H265_CLIENT_DECODER || WAYDISPLAY_HAVE_H264_CLIENT_DECODER || WAYDISPLAY_HAVE_AV1_CLIENT_DECODER
    return activate_next_output(decoder, out_frame);
#else
    (void)decoder;
    return false;
#endif
}

bool client_video_decoder_available(const ClientVideoDecoder* decoder) {
#if WAYDISPLAY_HAVE_H265_CLIENT_DECODER || WAYDISPLAY_HAVE_H264_CLIENT_DECODER || WAYDISPLAY_HAVE_AV1_CLIENT_DECODER
    return decoder && supported_decoder_codecs_for_mode(const_cast<ClientVideoDecoder*>(decoder), WD_CLIENT_VIDEO_DECODER_AUTO) != 0;
#else
    (void)decoder;
    return false;
#endif
}

wd_video_caps client_video_decoder_capabilities(ClientVideoDecoder* decoder, uint8_t decode_mode) {
    wd_video_caps caps{};
    caps.codecs = client_video_decoder_supported_codecs_for_mode(decoder, decode_mode);
#if WAYDISPLAY_HAVE_H265_CLIENT_DECODER || WAYDISPLAY_HAVE_H264_CLIENT_DECODER || WAYDISPLAY_HAVE_AV1_CLIENT_DECODER
    if (caps.codecs && decode_mode != WD_CLIENT_VIDEO_DECODER_SOFTWARE && !decoder->vaapi_auto_disabled)
        caps.hardware = caps.codecs & supported_vaapi_decoder_codecs(decoder);
    if (caps.codecs != caps.hardware)
        caps.cpus = wd_video_cpu_bucket(av_cpu_count());
#endif
    return caps;
}

uint32_t client_video_decoder_supported_codecs(const ClientVideoDecoder* decoder) {
#if WAYDISPLAY_HAVE_H265_CLIENT_DECODER || WAYDISPLAY_HAVE_H264_CLIENT_DECODER || WAYDISPLAY_HAVE_AV1_CLIENT_DECODER
    return decoder ? supported_decoder_codecs_for_mode(const_cast<ClientVideoDecoder*>(decoder), WD_CLIENT_VIDEO_DECODER_AUTO) : 0;
#else
    (void)decoder;
    return 0;
#endif
}

uint32_t client_video_decoder_supported_codecs_for_mode(const ClientVideoDecoder* decoder, uint8_t decode_mode) {
#if WAYDISPLAY_HAVE_H265_CLIENT_DECODER || WAYDISPLAY_HAVE_H264_CLIENT_DECODER || WAYDISPLAY_HAVE_AV1_CLIENT_DECODER
    return decoder ? supported_decoder_codecs_for_mode(const_cast<ClientVideoDecoder*>(decoder), decode_mode) : 0;
#else
    (void)decoder;
    (void)decode_mode;
    return 0;
#endif
}

const char* client_video_decoder_backend_name(const ClientVideoDecoder* decoder) {
#if WAYDISPLAY_HAVE_H265_CLIENT_DECODER || WAYDISPLAY_HAVE_H264_CLIENT_DECODER || WAYDISPLAY_HAVE_AV1_CLIENT_DECODER
    if (decoder && decoder->configured && decoder->using_vaapi)
    {
        return decoder->config.codec == WD_VIDEO_CODEC_H264  ? "h264+vaapi"
               : decoder->config.codec == WD_VIDEO_CODEC_AV1 ? "av1+vaapi"
                                                             : "hevc+vaapi";
    }
    if (decoder && decoder->codec && decoder->codec->name)
    {
        return decoder->codec->name;
    }
    if (supported_decoder_codecs_for_mode(const_cast<ClientVideoDecoder*>(decoder), WD_CLIENT_VIDEO_DECODER_AUTO) == WD_VIDEO_CODEC_MASK)
    {
        return "h264/hevc/av1";
    }
    if (supported_decoder_codecs_for_mode(const_cast<ClientVideoDecoder*>(decoder), WD_CLIENT_VIDEO_DECODER_AUTO) ==
        (WD_VIDEO_CODEC_H264 | WD_VIDEO_CODEC_AV1))
    {
        return "h264/av1";
    }
    if (supported_decoder_codecs_for_mode(const_cast<ClientVideoDecoder*>(decoder), WD_CLIENT_VIDEO_DECODER_AUTO) ==
        (WD_VIDEO_CODEC_H265 | WD_VIDEO_CODEC_AV1))
    {
        return "hevc/av1";
    }
    if (supported_decoder_codecs_for_mode(const_cast<ClientVideoDecoder*>(decoder), WD_CLIENT_VIDEO_DECODER_AUTO) ==
        (WD_VIDEO_CODEC_H264 | WD_VIDEO_CODEC_H265))
    {
        return "h264/hevc";
    }
    if ((supported_decoder_codecs_for_mode(const_cast<ClientVideoDecoder*>(decoder), WD_CLIENT_VIDEO_DECODER_AUTO) & WD_VIDEO_CODEC_H264) !=
        0)
    {
        return "h264";
    }
    if ((supported_decoder_codecs_for_mode(const_cast<ClientVideoDecoder*>(decoder), WD_CLIENT_VIDEO_DECODER_AUTO) & WD_VIDEO_CODEC_H265) !=
        0)
    {
        return "hevc";
    }
    if ((supported_decoder_codecs_for_mode(const_cast<ClientVideoDecoder*>(decoder), WD_CLIENT_VIDEO_DECODER_AUTO) & WD_VIDEO_CODEC_AV1) !=
        0)
    {
        return "av1";
    }
#endif
    (void)decoder;
    return "none";
}

bool client_video_decoder_hwdecode_failed_auto(const ClientVideoDecoder* decoder) {
#if (WAYDISPLAY_HAVE_H265_CLIENT_DECODER || WAYDISPLAY_HAVE_H264_CLIENT_DECODER || WAYDISPLAY_HAVE_AV1_CLIENT_DECODER) &&                  \
    WAYDISPLAY_HAVE_VAAPI_CLIENT_DECODER
    return decoder && decoder->vaapi_auto_disabled;
#else
    (void)decoder;
    return false;
#endif
}

uint64_t client_video_decoder_zero_copy_inputs(const ClientVideoDecoder* decoder) {
    return decoder ? decoder->zero_copy_inputs : 0;
}

uint64_t client_video_decoder_copied_inputs(const ClientVideoDecoder* decoder) {
    return decoder ? decoder->copied_inputs : 0;
}

uint64_t client_video_decoder_gpu_output_frames(const ClientVideoDecoder* decoder) {
    return decoder ? decoder->gpu_output_frames : 0;
}

uint64_t client_video_decoder_gpu_output_fallbacks(const ClientVideoDecoder* decoder) {
    return decoder ? decoder->gpu_output_fallbacks : 0;
}

bool client_video_decoder_configure(ClientVideoDecoder* decoder, const ClientVideoDecoderConfig& config) {
    if (!decoder || (config.codec != WD_VIDEO_CODEC_H265 && config.codec != WD_VIDEO_CODEC_H264 && config.codec != WD_VIDEO_CODEC_AV1) ||
        config.width == 0 || config.height == 0 || config.coded_width < config.width || config.coded_height < config.height ||
        config.decode_mode == WD_CLIENT_VIDEO_DECODER_OFF || config.decode_mode > WD_CLIENT_VIDEO_DECODER_OFF) [[unlikely]]
    {
        return false;
    }

#if WAYDISPLAY_HAVE_H265_CLIENT_DECODER || WAYDISPLAY_HAVE_H264_CLIENT_DECODER || WAYDISPLAY_HAVE_AV1_CLIENT_DECODER
    decoder->codec = find_decoder_for_codec(config.codec);
#if WAYDISPLAY_HAVE_AV1_CLIENT_DECODER
    if (config.codec == WD_VIDEO_CODEC_AV1)
    {
        const AVCodec* hardware_decoder = avcodec_find_decoder_by_name("av1");
        const bool     needs_software   = config.decode_mode == WD_CLIENT_VIDEO_DECODER_SOFTWARE ||
                                          (config.decode_mode == WD_CLIENT_VIDEO_DECODER_AUTO &&
                                           (decoder->vaapi_auto_disabled || !hardware_decoder || !WAYDISPLAY_HAVE_VAAPI_CLIENT_DECODER));
        decoder->codec                  = needs_software ? find_av1_software_decoder() : hardware_decoder;
        if (!decoder->codec)
        {
            WD_LOG_WARN("AV1 %s decoder unavailable: FFmpeg needs %s", needs_software ? "software" : "VAAPI",
                        needs_software ? "libdav1d or libaom-av1" : "the native av1 hardware decoder");
        }
    }
#endif
    if (!decoder->codec)
    {
        return false;
    }

    if (decoder_config_matches(decoder, config)) [[likely]]
    {
        decoder->config.prefer_gpu_output = config.prefer_gpu_output;
        return true;
    }

    release_decoder_backend(decoder);

    decoder->codec_ctx = avcodec_alloc_context3(decoder->codec);
    decoder->frame     = av_frame_alloc();
    decoder->packet    = av_packet_alloc();
    if (!decoder->codec_ctx || !decoder->frame || !decoder->packet) [[unlikely]]
    {
        release_decoder_backend(decoder);
        return false;
    }

    decoder->codec_ctx->width  = config.coded_width != 0 ? config.coded_width : config.width;
    decoder->codec_ctx->height = config.coded_height != 0 ? config.coded_height : config.height;
    decoder->codec_ctx->flags |= AV_CODEC_FLAG_LOW_DELAY;
    decoder->codec_ctx->thread_count = WD_CLIENT_VIDEO_DECODER_THREADS;

#if WAYDISPLAY_HAVE_VAAPI_CLIENT_DECODER
    /* Install the selector on both paths: it keeps H.264/HEVC software-only
     * modes from choosing hardware formats and gates native AV1 VAAPI. */
    decoder->codec_ctx->opaque     = decoder;
    decoder->codec_ctx->get_format = select_decoder_hw_format;
    decoder->vaapi_required        = config.decode_mode == WD_CLIENT_VIDEO_DECODER_VAAPI;
    decoder->vaapi_requested =
        config.decode_mode != WD_CLIENT_VIDEO_DECODER_SOFTWARE && (decoder->vaapi_required || !decoder->vaapi_auto_disabled);
    if (decoder->vaapi_requested)
    {
        char selected_device[PATH_MAX] = {};
        if (open_vaapi_decode_device(config.codec, &decoder->hw_device_ctx, selected_device, sizeof(selected_device)))
        {
            if (decoder->hw_device_ctx)
            {
                WD_LOG_INFO("VAAPI video decode device initialized: %s", selected_device);
                decoder->codec_ctx->hw_device_ctx = av_buffer_ref(decoder->hw_device_ctx);
                if (!decoder->codec_ctx->hw_device_ctx)
                {
                    release_decoder_backend(decoder);
                    return false;
                }
            }
        }
        else if (decoder->vaapi_required)
        {
            release_decoder_backend(decoder);
            return false;
        }
        else if (config.codec == WD_VIDEO_CODEC_AV1)
        {
            (void)mark_vaapi_auto_failed(decoder, "no VAAPI decode device available");
            release_decoder_backend(decoder);
            return client_video_decoder_configure(decoder, config);
        }
    }
#else
    if (config.decode_mode == WD_CLIENT_VIDEO_DECODER_VAAPI)
    {
        release_decoder_backend(decoder);
        return false;
    }
#endif

    if (avcodec_open2(decoder->codec_ctx, decoder->codec, nullptr) < 0) [[unlikely]]
    {
#if WAYDISPLAY_HAVE_VAAPI_CLIENT_DECODER
        const bool retry_software =
            decoder->vaapi_requested && !decoder->vaapi_required && mark_vaapi_auto_failed(decoder, "hardware decoder open failed");
        if (retry_software)
        {
            release_decoder_backend(decoder);
            return client_video_decoder_configure(decoder, config);
        }
#endif
        release_decoder_backend(decoder);
        return false;
    }

    decoder->output.clear();
    decoder->output_metadata = ClientDecodedVideoFrame{};
    decoder->output_ready    = false;

    decoder->config     = config;
    decoder->configured = true;
    return true;
#else
    decoder->config     = config;
    decoder->configured = true;
    return client_video_decoder_available(decoder);
#endif
}

bool client_video_decoder_decode(ClientVideoDecoder* decoder, const ClientVideoPacket& packet, ClientDecodedVideoFrame* out_frame) {
    if (out_frame)
    {
        *out_frame = ClientDecodedVideoFrame{};
    }

    if (!decoder || !decoder->configured ||
        (packet.header.codec != WD_VIDEO_CODEC_H265 && packet.header.codec != WD_VIDEO_CODEC_H264 &&
         packet.header.codec != WD_VIDEO_CODEC_AV1) ||
        !packet.data || packet.header.data_size == 0) [[unlikely]]
    {
        return false;
    }

#if WAYDISPLAY_HAVE_H265_CLIENT_DECODER || WAYDISPLAY_HAVE_H264_CLIENT_DECODER || WAYDISPLAY_HAVE_AV1_CLIENT_DECODER
    if (!decoder->codec_ctx || !decoder->frame || !decoder->packet || decoder->output_ready ||
        packet.header.pts_usec > static_cast<uint64_t>(std::numeric_limits<int64_t>::max()))
    {
        return false;
    }

    bool zero_copy_input = false;
    if (!bind_decoder_packet(decoder->packet, packet, zero_copy_input)) [[unlikely]]
    {
        return false;
    }
    if (zero_copy_input)
    {
        decoder->zero_copy_inputs++;
    }
    else
    {
        decoder->copied_inputs++;
    }
    const int64_t codec_pts = static_cast<int64_t>(packet.header.pts_usec);
    decoder->packet->pts    = codec_pts;

    if (decoder->submitted_frames.size() >= WD_CLIENT_VIDEO_METADATA_QUEUE_CAPACITY) [[unlikely]]
    {
        av_packet_unref(decoder->packet);
        return false;
    }

    bool sent_packet = false;

    for (int attempt = 0; attempt < 2 && !sent_packet; ++attempt)
    {
        int rc = avcodec_send_packet(decoder->codec_ctx, decoder->packet);
        if (rc == 0) [[likely]]
        {
            SubmittedFrameMetadata metadata{};
            metadata.header    = packet.header;
            metadata.codec_pts = codec_pts;
            decoder->submitted_frames.push_back(metadata);
            sent_packet = true;
            break;
        }
        if (rc != AVERROR(EAGAIN))
        {
            /* INVALIDDATA is a bitstream error, not evidence that VAAPI is
             * broken. Keep hardware decode available for the next keyframe. */
            if (rc != AVERROR_INVALIDDATA)
            {
                mark_vaapi_auto_failed(decoder, "hardware packet submit failed");
            }
            av_packet_unref(decoder->packet);
            return false;
        }

        if (!receive_decoder_frames(decoder)) [[unlikely]]
        {
            av_packet_unref(decoder->packet);
            return false;
        }
    }

    av_packet_unref(decoder->packet);
    if (!sent_packet) [[unlikely]]
    {
        return false;
    }

    if (!receive_decoder_frames(decoder))
    {
        return false;
    }

    (void)activate_next_output(decoder, out_frame);
    return true;
#else
    (void)packet;
    return client_video_decoder_available(decoder);
#endif
}

} // namespace waydisplay
