#include "wd_security_auxiliary.h"

#include "waydisplay/wd_input.h"
#include "waydisplay/wd_protocol_dispatch.h"
#include "wd_security_memory.h"
#include "wd_security_socket.h"

#include <errno.h>
#include <openssl/crypto.h>
#include <stdlib.h>
#include <string.h>

struct wd_security_auxiliary {
    struct wd_security_socket        socket;
    struct wd_security_keys*         keys;
    struct wd_security_binding*      binding;
    struct wd_tcp_reader             reader;
    enum wd_security_auxiliary_state state;
    enum wd_security_channel_class   channel;
    uint8_t                          session_id;
    uint64_t                         token;
    int                              server, error;
    uint64_t                         hello_deadline, frame_deadline;
    struct wd_buffer*                frame;
    size_t                           frame_offset;
    uint32_t                         video_codec;
    uint64_t                         audio_clock_id, audio_epoch, queued_audio_epoch;
    uint32_t                         audio_codec, audio_sample_rate;
    uint16_t                         audio_frame_samples, frame_type;
    uint8_t                          audio_channels;
    int                              video_owned;
    unsigned char                    video_prefix[WD_TCP_HEADER_WIRE_SIZE + sizeof(struct wd_video_frame_payload_header)];
    size_t                           video_data_offset, video_data_size;
};
static int supported(enum wd_security_channel_class channel) {
    return channel == WD_SECURITY_CHANNEL_INPUT || channel == WD_SECURITY_CHANNEL_SELECTION || channel == WD_SECURITY_CHANNEL_VIDEO ||
           channel == WD_SECURITY_CHANNEL_AUDIO;
}
static enum wd_protocol_channel protocol_channel(const struct wd_security_auxiliary* a) {
    switch (a->channel)
    {
    case WD_SECURITY_CHANNEL_INPUT:
        return WD_PROTOCOL_CHANNEL_INPUT;
    case WD_SECURITY_CHANNEL_SELECTION:
        return WD_PROTOCOL_CHANNEL_SELECTION;
    case WD_SECURITY_CHANNEL_VIDEO:
        return WD_PROTOCOL_CHANNEL_VIDEO;
    case WD_SECURITY_CHANNEL_AUDIO:
        return WD_PROTOCOL_CHANNEL_AUDIO;
    default:
        return 0;
    }
}
static uint16_t hello_type(const struct wd_security_auxiliary* a) {
    switch (a->channel)
    {
    case WD_SECURITY_CHANNEL_INPUT:
        return WD_MSG_INPUT_CHANNEL_HELLO;
    case WD_SECURITY_CHANNEL_SELECTION:
        return WD_MSG_SELECTION_CHANNEL_HELLO;
    case WD_SECURITY_CHANNEL_VIDEO:
        return WD_MSG_VIDEO_CHANNEL_HELLO;
    case WD_SECURITY_CHANNEL_AUDIO:
        return WD_MSG_AUDIO_CHANNEL_HELLO;
    default:
        return 0;
    }
}
static void release_frame(struct wd_security_auxiliary* a) {
    wd_buffer_release(a->frame);
    a->frame              = NULL;
    a->frame_offset       = 0;
    a->frame_deadline     = 0;
    a->frame_type         = 0;
    a->queued_audio_epoch = 0;
    a->video_owned        = 0;
    a->video_data_offset  = 0;
    a->video_data_size    = 0;
}
static int stop(struct wd_security_auxiliary* a, int error) {
    if (a->state == WD_SECURITY_AUX_CLOSED)
        return a->error;
    a->state = WD_SECURITY_AUX_CLOSED;
    a->error = error;
    wd_security_socket_close(&a->socket);
    release_frame(a);
    wd_tcp_reader_reset(&a->reader);
    wd_security_binding_destroy(a->binding);
    a->binding = NULL;
    wd_security_tls_destroy(a->socket.tls);
    a->socket.tls = NULL;
    return error;
}
void wd_security_auxiliary_close(struct wd_security_auxiliary* a) {
    if (a)
        (void)stop(a, -ECANCELED);
}
void wd_security_auxiliary_destroy(struct wd_security_auxiliary* a) {
    if (!a)
        return;
    wd_security_auxiliary_close(a);
    wd_tcp_reader_destroy(&a->reader);
    wd_security_secret_free(a, sizeof(*a));
}
static int create(struct wd_security_auxiliary** out, int fd, struct wd_security_keys* keys, uint8_t session_id, uint64_t token) {
    if (!out)
        return -EINVAL;
    *out = NULL;
    if (!session_id || !token)
        return -EINVAL;
    if (!wd_security_keys_live(keys))
        return -EACCES;
    int rc = wd_security_socket_validate(fd, NULL);
    if (rc)
        return rc;
    struct wd_security_auxiliary* a = wd_security_secret_alloc(sizeof(*a));
    if (!a)
        return -ENOMEM;
    a->socket.fd  = -1;
    a->keys       = keys;
    a->session_id = session_id;
    a->token      = token;
    a->state      = WD_SECURITY_AUX_HANDSHAKE;
    _Static_assert(sizeof(struct wd_video_channel_hello_payload) == sizeof(struct wd_audio_channel_hello_payload), "media hello size");
    wd_tcp_reader_init(&a->reader, sizeof(struct wd_video_channel_hello_payload));
    a->reader.sensitive_payloads = true;
    *out                         = a;
    return 0;
}
int wd_security_auxiliary_accept(struct wd_security_auxiliary** out, int fd, const struct wd_security_tls_server* profile,
                                 struct wd_security_keys* keys, uint8_t session_id, uint64_t token, uint64_t now) {
    if (!profile)
    {
        if (out)
            *out = NULL;
        return -EINVAL;
    }
    int rc = create(out, fd, keys, session_id, token);
    if (rc)
        return rc;
    struct wd_security_auxiliary* a = *out;
    a->server                       = 1;
    rc                              = wd_security_tls_accept(&a->socket.tls, profile, now / WD_NSEC_PER_MSEC);
    if (rc)
    {
        wd_security_auxiliary_destroy(a);
        *out = NULL;
        return rc;
    }
    a->socket.fd = fd;
    return 0;
}
int wd_security_auxiliary_adopt(struct wd_security_auxiliary** out, struct wd_security_socket* socket, struct wd_security_keys* keys,
                                const struct wd_server_config_payload* config) {
    if (!out)
        return -EINVAL;
    *out                                   = NULL;
    enum wd_security_channel_class channel = socket ? wd_security_tls_channel(socket->tls) : 0;
    if (!config || !supported(channel))
        return -EINVAL;
    int rc = create(out, socket->fd, keys, config->session_id, config->connection_token);
    if (rc)
        return rc;
    struct wd_security_auxiliary* a = *out;
    a->server                       = 1;
    a->channel                      = channel;
    if (channel == WD_SECURITY_CHANNEL_VIDEO)
    {
        rc = (config->capabilities & WD_SERVER_CAP_VIDEO_STREAM) ? wd_security_auxiliary_set_video_codec(a, config->video_codecs) : -EACCES;
    }
    else if (channel == WD_SECURITY_CHANNEL_AUDIO)
    {
        rc = wd_security_auxiliary_set_audio_config(a, config);
    }
    if (rc)
    {
        wd_security_auxiliary_destroy(a);
        *out = NULL;
        return rc;
    }
    wd_security_socket_move(&a->socket, socket);
    return 0;
}
int wd_security_auxiliary_connect(struct wd_security_auxiliary** out, int fd, enum wd_security_channel_class channel,
                                  const struct wd_security_pin* pin, struct wd_security_keys* keys, uint8_t session_id, uint64_t token,
                                  uint64_t now) {
    if (!supported(channel) || !pin)
    {
        if (out)
            *out = NULL;
        return -EINVAL;
    }
    int rc = create(out, fd, keys, session_id, token);
    if (rc)
        return rc;
    struct wd_security_auxiliary* a = *out;
    a->channel                      = channel;
    rc                              = wd_security_tls_connect(&a->socket.tls, channel, pin, now / WD_NSEC_PER_MSEC);
    if (rc)
    {
        wd_security_auxiliary_destroy(a);
        *out = NULL;
        return rc;
    }
    a->socket.fd = fd;
    return 0;
}
int wd_security_auxiliary_set_video_codec(struct wd_security_auxiliary* a, uint32_t codec) {
    if (!a || a->state != WD_SECURITY_AUX_HANDSHAKE || a->video_codec || (!a->server && a->channel != WD_SECURITY_CHANNEL_VIDEO))
        return -EINVAL;
    if (codec != WD_VIDEO_CODEC_H264 && codec != WD_VIDEO_CODEC_H265 && codec != WD_VIDEO_CODEC_AV1)
        return -EINVAL;
    a->video_codec = codec;
    return 0;
}
int wd_security_auxiliary_set_audio_config(struct wd_security_auxiliary* a, const struct wd_server_config_payload* config) {
    if (!a || !config || a->state != WD_SECURITY_AUX_HANDSHAKE || a->audio_codec || (!a->server && a->channel != WD_SECURITY_CHANNEL_AUDIO))
        return -EINVAL;
    if (!(config->capabilities & WD_SERVER_CAP_AUDIO_STREAM) || config->session_id != a->session_id ||
        config->connection_token != a->token || !config->media_clock_id || config->audio_codec != WD_AUDIO_CODEC_OPUS ||
        config->audio_transport != WD_AUDIO_TRANSPORT_TCP || config->audio_sample_rate != WD_AUDIO_SAMPLE_RATE_DEFAULT ||
        config->audio_reserved || !config->audio_channels || config->audio_channels > WD_AUDIO_CHANNELS_MAX ||
        !wd_audio_frame_samples_is_valid(config->audio_frame_samples))
        return -EINVAL;
    a->audio_codec         = config->audio_codec;
    a->audio_clock_id      = config->media_clock_id;
    a->audio_sample_rate   = config->audio_sample_rate;
    a->audio_channels      = config->audio_channels;
    a->audio_frame_samples = config->audio_frame_samples;
    return 0;
}
enum wd_security_auxiliary_state wd_security_auxiliary_state(const struct wd_security_auxiliary* a) {
    return a ? a->state : WD_SECURITY_AUX_CLOSED;
}
enum wd_security_channel_class wd_security_auxiliary_channel(const struct wd_security_auxiliary* a) {
    return a ? a->channel : 0;
}
uint64_t wd_security_auxiliary_instance(const struct wd_security_auxiliary* a) {
    return a ? wd_security_binding_instance(a->binding) : 0;
}
int wd_security_auxiliary_fd(const struct wd_security_auxiliary* a) {
    return a ? a->socket.fd : -1;
}
int wd_security_auxiliary_belongs(const struct wd_security_auxiliary* a, const struct wd_security_keys* keys) {
    return a && keys && a->keys == keys && wd_security_keys_live(keys);
}
int wd_security_auxiliary_bound(const struct wd_security_auxiliary* a) {
    return a && a->state == WD_SECURITY_AUX_READY && wd_security_binding_current(a->binding);
}
int wd_security_auxiliary_current(const struct wd_security_auxiliary* a) {
    return wd_security_auxiliary_bound(a) && wd_security_keys_active(a->keys);
}
size_t wd_security_auxiliary_pending_ciphertext(const struct wd_security_auxiliary* a) {
    return a ? wd_security_socket_pending(&a->socket) : 0;
}
short wd_security_auxiliary_events(const struct wd_security_auxiliary* a) {
    return a ? wd_security_socket_events(&a->socket, 1) : 0;
}
uint64_t wd_security_auxiliary_deadline_ns(const struct wd_security_auxiliary* a) {
    if (!a || a->state == WD_SECURITY_AUX_CLOSED)
        return 0;
    uint64_t phase = a->state == WD_SECURITY_AUX_HANDSHAKE && !wd_security_tls_channel(a->socket.tls)
                         ? wd_security_ms_ns(wd_security_tls_deadline(a->socket.tls))
                         : wd_security_ms_ns(wd_security_binding_deadline(a->binding));
    phase          = wd_security_earlier(phase, a->hello_deadline);
    phase          = wd_security_earlier(phase, wd_security_ms_ns(wd_security_tls_rekey_deadline(a->socket.tls)));
    return wd_security_earlier(wd_security_earlier(phase, a->frame_deadline),
                               wd_security_earlier(a->socket.output_deadline, wd_tcp_reader_deadline_ns(&a->reader)));
}
int wd_security_auxiliary_admit(struct wd_security_auxiliary* a, uint64_t now) {
    if (!a || a->state != WD_SECURITY_AUX_CANDIDATE)
        return -EACCES;
    int rc = wd_security_binding_commit(a->binding, now / WD_NSEC_PER_MSEC);
    if (rc)
        return stop(a, rc);
    a->state = WD_SECURITY_AUX_BINDING;
    return 0;
}
/* The legacy tuple is only a correlation check after cryptographic binding.
 * No legacy hello is accepted before BIND_OK. */
static int start_hello(struct wd_security_auxiliary* a, uint64_t now) {
    a->state          = WD_SECURITY_AUX_HELLO;
    a->hello_deadline = wd_security_after(now, wd_security_ms_ns(WD_SECURITY_BIND_TIMEOUT_MS));
    if (a->server)
        return 0;
    struct wd_input_channel_hello_payload hello = {.session_id = a->session_id, .connection_token = a->token};
    _Static_assert(sizeof(hello) == sizeof(struct wd_selection_channel_hello_payload), "aux hello layout");
    if (a->channel == WD_SECURITY_CHANNEL_VIDEO)
    {
        struct wd_video_channel_hello_payload video = {.session_id       = a->session_id,
                                                       .connection_token = a->token,
                                                       .video_codecs     = a->video_codec,
                                                       .video_transport  = WD_VIDEO_TRANSPORT_TCP};
        a->frame                                    = wd_buffer_alloc(WD_TCP_HEADER_WIRE_SIZE + sizeof(video));
        if (!a->frame)
            return -ENOMEM;
        unsigned char* bytes = wd_buffer_data(a->frame);
        if (!wd_tcp_frame_header_encode(bytes, hello_type(a), sizeof(video)))
            return -EPROTO;
        memcpy(bytes + WD_TCP_HEADER_WIRE_SIZE, &video, sizeof(video));
        return 0;
    }
    if (a->channel == WD_SECURITY_CHANNEL_AUDIO)
    {
        struct wd_audio_channel_hello_payload audio = {.session_id       = a->session_id,
                                                       .connection_token = a->token,
                                                       .audio_codecs     = a->audio_codec,
                                                       .audio_transport  = WD_AUDIO_TRANSPORT_TCP};
        a->frame                                    = wd_buffer_alloc(WD_TCP_HEADER_WIRE_SIZE + sizeof(audio));
        if (!a->frame)
            return -ENOMEM;
        unsigned char* bytes = wd_buffer_data(a->frame);
        if (!wd_tcp_frame_header_encode(bytes, hello_type(a), sizeof(audio)))
            return -EPROTO;
        memcpy(bytes + WD_TCP_HEADER_WIRE_SIZE, &audio, sizeof(audio));
        return 0;
    }
    a->frame = wd_buffer_alloc(WD_TCP_HEADER_WIRE_SIZE + sizeof(hello));
    if (!a->frame)
        return -ENOMEM;
    unsigned char* bytes = wd_buffer_data(a->frame);
    if (!wd_tcp_frame_header_encode(bytes, hello_type(a), sizeof(hello)))
        return -EPROTO;
    memcpy(bytes + WD_TCP_HEADER_WIRE_SIZE, &hello, sizeof(hello));
    return 0;
}
static void ready(struct wd_security_auxiliary* a) {
    a->state           = WD_SECURITY_AUX_READY;
    a->hello_deadline  = 0;
    const uint32_t max = wd_protocol_channel_max_payload(protocol_channel(a), WD_PROTOCOL_PHASE_ESTABLISHED,
                                                         a->server ? WD_PROTOCOL_CLIENT_TO_SERVER : WD_PROTOCOL_SERVER_TO_CLIENT);
    /* The input channel has no server->client application messages. Keep
     * reading TLS control records, but reject all application message types. */
    a->reader.max_payload_size = max ? max : 1u;
}
static int valid_hello(const struct wd_security_auxiliary* a, const struct wd_tcp_message* m) {
    if (a->channel == WD_SECURITY_CHANNEL_VIDEO)
    {
        struct wd_video_channel_hello_payload video;
        if (m->message_type != hello_type(a) || m->payload_size != sizeof(video))
            return 0;
        memcpy(&video, m->payload, sizeof(video));
        return video.session_id == a->session_id && video.connection_token == a->token && video.video_codecs == a->video_codec &&
               video.video_transport == WD_VIDEO_TRANSPORT_TCP;
    }
    if (a->channel == WD_SECURITY_CHANNEL_AUDIO)
    {
        struct wd_audio_channel_hello_payload audio;
        if (m->message_type != hello_type(a) || m->payload_size != sizeof(audio))
            return 0;
        memcpy(&audio, m->payload, sizeof(audio));
        return audio.session_id == a->session_id && audio.connection_token == a->token && audio.audio_codecs == a->audio_codec &&
               audio.audio_transport == WD_AUDIO_TRANSPORT_TCP;
    }
    struct wd_input_channel_hello_payload hello;
    if (m->message_type != hello_type(a) || m->payload_size != sizeof(hello))
        return 0;
    memcpy(&hello, m->payload, sizeof(hello));
    return hello.session_id == a->session_id && hello.connection_token == a->token;
}
static int valid_video(const struct wd_security_auxiliary* a, const struct wd_video_frame_payload_header* h, uint32_t size) {
    return wd_video_frame_payload_size_is_valid(h, size) && h->session_id == a->session_id && h->connection_token == a->token &&
           h->codec == a->video_codec && h->width <= WD_MAX_RENDER_WIDTH && h->height <= WD_MAX_RENDER_HEIGHT &&
           h->coded_width <= WD_MAX_VIDEO_CODED_WIDTH && h->coded_height <= WD_MAX_VIDEO_CODED_HEIGHT;
}
static int valid_frame(const struct wd_security_auxiliary* a, uint16_t type, const void* data, uint32_t size, int outgoing) {
    enum wd_protocol_direction dir = a->server == outgoing ? WD_PROTOCOL_SERVER_TO_CLIENT : WD_PROTOCOL_CLIENT_TO_SERVER;
    if (!wd_protocol_message_allowed(type, protocol_channel(a), WD_PROTOCOL_PHASE_ESTABLISHED, dir, size) ||
        !wd_protocol_payload_validate(type, data, size))
        return 0;
    if (type == WD_MSG_VIDEO_FRAME)
    {
        struct wd_video_frame_payload_header video;
        memcpy(&video, data, sizeof(video));
        return valid_video(a, &video, size);
    }
    if (type == WD_MSG_AUDIO_CONFIG)
    {
        struct wd_audio_config_payload config;
        memcpy(&config, data, sizeof(config));
        return wd_audio_config_payload_is_valid(&config, size) && config.session_id == a->session_id &&
               config.connection_token == a->token && config.media_clock_id == a->audio_clock_id && config.codec == a->audio_codec &&
               config.sample_rate == a->audio_sample_rate && config.channels == a->audio_channels &&
               config.frame_samples == a->audio_frame_samples;
    }
    if (type == WD_MSG_AUDIO_PACKET)
    {
        struct wd_audio_packet_payload_header packet;
        memcpy(&packet, data, sizeof(packet));
        return wd_audio_packet_payload_size_is_valid(&packet, size) && packet.session_id == a->session_id &&
               packet.connection_token == a->token && packet.media_clock_id == a->audio_clock_id && a->audio_epoch &&
               packet.audio_epoch == a->audio_epoch &&
               ((packet.flags & WD_AUDIO_PACKET_END_OF_STREAM) ||
                (packet.duration_samples == a->audio_frame_samples && UINT64_MAX - packet.pts_samples >= packet.duration_samples));
    }
    if (type == WD_MSG_KEYBOARD_KEY)
    {
        struct wd_keyboard_event_payload key;
        memcpy(&key, data, sizeof(key));
        return wd_keyboard_event_payload_is_valid(&key, size) && key.session_id == a->session_id && key.connection_token == a->token;
    }
    if (type == WD_MSG_POINTER_EVENT || type == WD_MSG_PRIMARY_PASTE)
    {
        struct wd_pointer_event_payload pointer;
        memcpy(&pointer, data, sizeof(pointer));
        return wd_pointer_event_payload_is_valid(&pointer, size) && pointer.session_id == a->session_id &&
               pointer.connection_token == a->token &&
               (type != WD_MSG_PRIMARY_PASTE ||
                (pointer.event_type == WD_POINTER_EVENT_BUTTON && pointer.button == WD_INPUT_BUTTON_MIDDLE &&
                 pointer.button_state == WD_POINTER_BUTTON_PRESSED));
    }
    if (type == WD_MSG_FILE)
    {
        struct wd_file_header h;
        memcpy(&h, data, sizeof(h));
        return h.session_id == a->session_id && h.connection_token == a->token;
    }
    if (type == WD_MSG_CLIPBOARD_SET || type == WD_MSG_PRIMARY_SET)
    {
        struct wd_selection_payload_header h;
        memcpy(&h, data, sizeof(h));
        return wd_selection_payload_size_is_valid(&h, size) && h.session_id == a->session_id && h.connection_token == a->token &&
               (h.mime_type == WD_SELECTION_MIME_TEXT_UTF8 || h.mime_type == WD_SELECTION_MIME_TEXT_PLAIN ||
                (type == WD_MSG_CLIPBOARD_SET && h.mime_type == WD_SELECTION_MIME_PNG));
    }
    return 1; /* Empty selection requests/paste: descriptor checks exact size. */
}
int wd_security_auxiliary_queue(struct wd_security_auxiliary* a, struct wd_buffer* frame, uint64_t now) {
    if (!wd_security_auxiliary_current(a))
        return -EACCES;
    if (wd_security_auxiliary_queued(a))
        return -EAGAIN;
    const size_t         size = wd_buffer_size(frame);
    const unsigned char* data = wd_buffer_const_data(frame);
    struct wd_tcp_header h;
    if (!data || size < WD_TCP_HEADER_WIRE_SIZE || !wd_tcp_header_decode(data, &h) || h.magic != WD_TCP_MAGIC ||
        h.protocol_version != WD_PROTOCOL_VERSION || size - WD_TCP_HEADER_WIRE_SIZE != h.payload_size ||
        !valid_frame(a, h.message_type, data + WD_TCP_HEADER_WIRE_SIZE, h.payload_size, 1))
        return -EPROTO;
    a->frame = wd_buffer_retain(frame);
    if (!a->frame)
        return -ENOMEM;
    a->frame_type = h.message_type;
    if (h.message_type == WD_MSG_AUDIO_CONFIG)
    {
        struct wd_audio_config_payload config;
        memcpy(&config, data + WD_TCP_HEADER_WIRE_SIZE, sizeof(config));
        a->queued_audio_epoch = config.audio_epoch;
    }
    a->frame_deadline = wd_security_after(now, WD_TCP_FRAME_MAX_LIFETIME_NS);
    return 0;
}
int wd_security_auxiliary_queue_video(struct wd_security_auxiliary* a, const struct wd_video_frame_payload_header* header,
                                      struct wd_buffer* packet, size_t offset, uint64_t now) {
    if (!wd_security_auxiliary_current(a) || !a->server || a->channel != WD_SECURITY_CHANNEL_VIDEO)
        return -EACCES;
    if (wd_security_auxiliary_queued(a))
        return -EAGAIN;
    if (!header || header->data_size > WD_VIDEO_FRAME_MAX_PAYLOAD_BYTES)
        return -EPROTO;
    const uint32_t size = (uint32_t)sizeof(*header) + header->data_size;
    if (!valid_video(a, header, size) ||
        (header->data_size ? (!packet || !wd_buffer_range_valid(packet, offset, header->data_size)) : (packet || offset)))
        return -EPROTO;
    if (!wd_tcp_frame_header_encode(a->video_prefix, WD_MSG_VIDEO_FRAME, size))
        return -EPROTO;
    memcpy(a->video_prefix + WD_TCP_HEADER_WIRE_SIZE, header, sizeof(*header));
    if (packet)
    {
        a->frame = wd_buffer_retain(packet);
        if (!a->frame)
            return -ENOMEM;
    }
    a->video_owned       = 1;
    a->video_data_offset = offset;
    a->video_data_size   = header->data_size;
    a->frame_deadline    = wd_security_after(now, WD_TCP_FRAME_MAX_LIFETIME_NS);
    return 0;
}
int wd_security_auxiliary_cancel_video(struct wd_security_auxiliary* a) {
    if (!wd_security_auxiliary_current(a) || !a->server || a->channel != WD_SECURITY_CHANNEL_VIDEO)
        return -EACCES;
    if (!wd_security_auxiliary_queued(a))
        return wd_security_socket_pending(&a->socket) ? -EBUSY : 0;
    if (a->frame_offset || wd_security_tls_retry_operation(a->socket.tls) == WD_SECURITY_TLS_RETRY_WRITE)
        return -EBUSY;
    release_frame(a);
    return 1;
}
int wd_security_auxiliary_cancel_audio(struct wd_security_auxiliary* a) {
    if (!wd_security_auxiliary_current(a) || !a->server || a->channel != WD_SECURITY_CHANNEL_AUDIO)
        return -EACCES;
    if (!wd_security_auxiliary_queued(a))
        return wd_security_socket_pending(&a->socket) ? -EBUSY : 0;
    if (a->frame_type != WD_MSG_AUDIO_PACKET || a->frame_offset ||
        wd_security_tls_retry_operation(a->socket.tls) == WD_SECURITY_TLS_RETRY_WRITE)
        return -EBUSY;
    struct wd_audio_packet_payload_header packet;
    memcpy(&packet, wd_buffer_const_data(a->frame) + WD_TCP_HEADER_WIRE_SIZE, sizeof(packet));
    if (packet.flags & WD_AUDIO_PACKET_END_OF_STREAM)
        return -EBUSY;
    release_frame(a);
    return 1;
}
int wd_security_auxiliary_queued(const struct wd_security_auxiliary* a) {
    return a && (a->frame || a->video_owned);
}
static size_t frame_size(const struct wd_security_auxiliary* a) {
    return a->video_owned ? sizeof(a->video_prefix) + a->video_data_size : wd_buffer_size(a->frame);
}
static ssize_t write_frame(struct wd_security_auxiliary* a) {
    const unsigned char* data;
    size_t               remaining;
    if (!a->video_owned)
    {
        data      = wd_buffer_const_data(a->frame) + a->frame_offset;
        remaining = wd_buffer_size(a->frame) - a->frame_offset;
    }
    else if (a->frame_offset < sizeof(a->video_prefix))
    {
        data      = a->video_prefix + a->frame_offset;
        remaining = sizeof(a->video_prefix) - a->frame_offset;
    }
    else
    {
        const size_t offset = a->frame_offset - sizeof(a->video_prefix);
        data                = wd_buffer_const_data(a->frame) + a->video_data_offset + offset;
        remaining           = a->video_data_size - offset;
    }
    return wd_security_tls_write(a->socket.tls, data, remaining);
}
static ssize_t read_plain(void* context, void* data, size_t size) {
    return wd_security_tls_read(((struct wd_security_auxiliary*)context)->socket.tls, data, size);
}
static const struct wd_tcp_transport_ops read_ops = {.read_some = read_plain};
int wd_security_auxiliary_step(struct wd_security_auxiliary* a, uint64_t now, struct wd_tcp_message* message) {
    if (!a || !message)
        return -EINVAL;
    memset(message, 0, sizeof(*message));
    if (a->state == WD_SECURITY_AUX_CLOSED)
        return a->error;
    /* No bytes from a revoked or replaced instance may be published or sent. */
    if (!wd_security_keys_live(a->keys) || (a->state >= WD_SECURITY_AUX_HELLO && !wd_security_binding_current(a->binding)))
        return stop(a, -EACCES);
    uint64_t deadline = wd_security_auxiliary_deadline_ns(a);
    if (deadline && now >= deadline)
        return stop(a, -ETIMEDOUT);
    int progress = wd_security_socket_output(&a->socket, now);
    if (progress < 0)
        return stop(a, progress);
    int rc = wd_security_socket_input(&a->socket);
    if (rc < 0)
        return stop(a, rc);
    progress |= rc;
    rc = wd_security_tls_rekey_step(a->socket.tls, now / WD_NSEC_PER_MSEC);
    if (rc < 0 && rc != -EAGAIN)
        return stop(a, rc);
    if (rc > 0)
        progress = 1;
    if (a->state == WD_SECURITY_AUX_HANDSHAKE)
    {
        rc = wd_security_tls_handshake(a->socket.tls, now / WD_NSEC_PER_MSEC);
        if (rc == 1)
        {
            a->channel = wd_security_tls_channel(a->socket.tls);
            if (!supported(a->channel) || (a->channel == WD_SECURITY_CHANNEL_VIDEO && !a->video_codec) ||
                (a->channel == WD_SECURITY_CHANNEL_AUDIO && !a->audio_codec))
                return stop(a, -EPROTO);
            rc = wd_security_binding_create(&a->binding, a->keys, a->socket.tls, now / WD_NSEC_PER_MSEC);
            if (rc)
                return stop(a, rc);
            a->state = WD_SECURITY_AUX_BINDING;
            progress = 1;
        }
        else if (rc != -EAGAIN)
            return stop(a, rc < 0 ? rc : -EPROTO);
    }
    if (a->state == WD_SECURITY_AUX_BINDING || a->state == WD_SECURITY_AUX_CANDIDATE)
    {
        rc = wd_security_binding_step(a->binding, now / WD_NSEC_PER_MSEC);
        if (rc == 2)
        {
            if (a->state != WD_SECURITY_AUX_CANDIDATE)
            {
                a->state = WD_SECURITY_AUX_CANDIDATE;
                progress = 1;
            }
        }
        else if (rc == 1)
        {
            rc = start_hello(a, now);
            if (rc)
                return stop(a, rc);
            progress = 1;
        }
        else if (rc == 0)
            progress = 1;
        else if (rc != -EAGAIN)
            return stop(a, rc);
    }
    if (a->state == WD_SECURITY_AUX_HELLO || wd_security_auxiliary_current(a))
    {
        if (wd_security_auxiliary_queued(a) && wd_security_tls_retry_operation(a->socket.tls) != WD_SECURITY_TLS_RETRY_READ)
        {
            ssize_t n = write_frame(a);
            if (n > 0)
            {
                a->frame_offset += (size_t)n;
                progress = 1;
                if (a->frame_offset == frame_size(a))
                {
                    if (a->frame_type == WD_MSG_AUDIO_CONFIG)
                        a->audio_epoch = a->queued_audio_epoch;
                    release_frame(a);
                    if (a->state == WD_SECURITY_AUX_HELLO)
                        ready(a);
                }
            }
            else if (n != -EAGAIN)
                return stop(a, n < 0 ? (int)n : -EPIPE);
        }
        if (((a->state == WD_SECURITY_AUX_HELLO && a->server) || wd_security_auxiliary_current(a)) &&
            wd_security_tls_retry_operation(a->socket.tls) != WD_SECURITY_TLS_RETRY_WRITE)
        {
            const struct wd_tcp_transport stream = wd_tcp_transport_adapter(&read_ops, a);
            enum wd_tcp_reader_status     status = wd_tcp_reader_receive_transport(&a->reader, &stream, now, WD_TCP_FRAME_IDLE_TIMEOUT_NS,
                                                                                   WD_TCP_FRAME_MAX_LIFETIME_NS, message);
            if (status == WD_TCP_READER_MESSAGE)
            {
                if (a->state == WD_SECURITY_AUX_HELLO)
                {
                    int ok = valid_hello(a, message);
                    wd_tcp_message_release(message);
                    if (!ok)
                        return stop(a, -EPROTO);
                    ready(a);
                    progress = 1;
                }
                else
                {
                    if (!wd_security_auxiliary_current(a) ||
                        !valid_frame(a, message->message_type, message->payload, message->payload_size, 0))
                    {
                        wd_tcp_message_release(message);
                        return stop(a, -EPROTO);
                    }
                    if (message->message_type == WD_MSG_AUDIO_CONFIG)
                    {
                        struct wd_audio_config_payload config;
                        memcpy(&config, message->payload, sizeof(config));
                        a->audio_epoch = config.audio_epoch;
                    }
                    wd_security_socket_arm(&a->socket, now);
                    return 1;
                }
            }
            else if (status != WD_TCP_READER_NEED_MORE)
                return stop(a, status == WD_TCP_READER_TIMED_OUT ? -ETIMEDOUT : status == WD_TCP_READER_PEER_CLOSED ? -EPIPE : -EPROTO);
        }
    }
    rc = wd_security_tls_rekey_step(a->socket.tls, now / WD_NSEC_PER_MSEC);
    if (rc < 0 && rc != -EAGAIN)
        return stop(a, rc);
    if (rc > 0)
        progress = 1;
    wd_security_socket_arm(&a->socket, now);
    return progress ? 2 : 0;
}

void wd_security_auxiliary_get_metrics(const struct wd_security_auxiliary* a, struct wd_security_tcp_metrics* out) {
    if (!out)
        return;
    *out = (struct wd_security_tcp_metrics){0};
    if (a)
    {
        wd_security_socket_get_metrics(&a->socket, out);
        out->terminal_error = a->error;
    }
}
