#pragma once

#include "waydisplay/wd_buffer.h"
#include "waydisplay/wd_frame.h"
#include "waydisplay/wd_protocol.h"
#include "waydisplay/wd_video_caps.h"

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

struct wd_video_encoder;

struct wd_video_encoder_config {
    uint8_t  session_id;
    uint64_t connection_token;
    uint64_t content_epoch;
    uint16_t width;
    uint16_t height;
    uint16_t target_fps;
    uint32_t bitrate_kib_per_second;
    uint32_t codec;
};

struct wd_video_encoder_input_xrgb8888 {
    const uint32_t* pixels;
    uint32_t        width;
    uint32_t        height;
    uint32_t        stride_pixels;
    uint64_t        pts_usec;
};

struct wd_video_encoder_packet {
    struct wd_video_frame_payload_header header;

    /* Explicit owner for the encoded bytes. The caller must release the
     * packet even if the encoder is reset or destroyed before transmission. */
    struct wd_buffer* buffer;
    const uint8_t*    data;
};

bool wd_video_encoder_create(struct wd_video_encoder** out_encoder, const char* video_encoder_backend);
/* Set the renderer preference before publishing the encoder to workers. */
void wd_video_encoder_set_render_node(struct wd_video_encoder* encoder, const char* render_node);
void wd_video_encoder_destroy(struct wd_video_encoder* encoder);
void wd_video_encoder_reset(struct wd_video_encoder* encoder);

/* Capability/query helpers may inspect or update backend-probe caches. The
 * owner must serialize them with configure/reset/encode using the same encoder
 * lock; they are not safe to call merely because a separate session lock is held. */
bool        wd_video_encoder_available(const struct wd_video_encoder* encoder);
uint32_t    wd_video_encoder_supported_codecs(const struct wd_video_encoder* encoder);
struct wd_video_caps wd_video_encoder_capabilities(struct wd_video_encoder* encoder);
const char* wd_video_encoder_backend_name(const struct wd_video_encoder* encoder);
const char* wd_video_encoder_vaapi_device_path(const struct wd_video_encoder* encoder);

bool wd_video_encoder_configure(struct wd_video_encoder* encoder, const struct wd_video_encoder_config* config);
/* Advance the ownership epoch after the first keyframe is queued without
 * tearing down an otherwise unchanged encoder or restarting frame IDs.
 * The caller must serialize this with encode/configure/reset. */
bool wd_video_encoder_adopt_content_epoch(struct wd_video_encoder* encoder, uint8_t session_id, uint64_t connection_token,
                                          uint64_t old_epoch, uint64_t new_epoch);
bool wd_video_encoder_request_keyframe(struct wd_video_encoder* encoder);
bool wd_video_encoder_is_nvenc(const struct wd_video_encoder* encoder);
uint64_t wd_video_encoder_nvenc_convert_ns(const struct wd_video_encoder* encoder);
bool wd_video_encoder_supports_drm_prime(const struct wd_video_encoder* encoder);
bool wd_video_encoder_encode_frame(struct wd_video_encoder* encoder, const struct wd_frame* frame, struct wd_video_encoder_packet* packet);
bool wd_video_encoder_encode_xrgb8888(struct wd_video_encoder* encoder, const struct wd_video_encoder_input_xrgb8888* input,
                                      struct wd_video_encoder_packet* packet);
void wd_video_encoder_packet_release(struct wd_video_encoder_packet* packet);

#ifdef __cplusplus
}
#endif
