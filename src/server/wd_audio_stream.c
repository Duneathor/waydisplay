#define _POSIX_C_SOURCE 200809L

#include "wd_audio_stream.h"

#include "waydisplay/wd_config.h"
#include "waydisplay/wd_eventfd.h"
#include "waydisplay/wd_log.h"
#include "waydisplay/wd_media_clock.h"
#include "waydisplay/wd_protocol.h"
#include "wd_async_tcp.h"
#include "wd_audio_capture.h"
#include "wd_audio_encoder.h"
#include "wd_audio_packetizer.h"
#include "wd_audio_ring.h"

#include <errno.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

static uint64_t wd_audio_tx_max_pending_bytes(uint32_t bitrate) {
    const uint64_t bits_per_millisecond = 8ull * WD_MSEC_PER_SEC;
    const uint64_t payload              = ((uint64_t)bitrate * WD_AUDIO_TX_QUEUE_MS + bits_per_millisecond - 1u) / bits_per_millisecond;
    const uint64_t packets  = (WD_AUDIO_TX_QUEUE_MS + WD_AUDIO_FRAME_DURATION_MS_DEFAULT - 1u) / WD_AUDIO_FRAME_DURATION_MS_DEFAULT;
    const uint64_t overhead = packets * (WD_TCP_HEADER_WIRE_SIZE + sizeof(struct wd_audio_packet_payload_header));
    const uint64_t total    = payload + overhead;
    return total < WD_AUDIO_TX_MIN_PENDING_BYTES ? WD_AUDIO_TX_MIN_PENDING_BYTES : total;
}

static void wd_audio_limit_socket_send_buffer(int fd, uint64_t queue_bytes) {
    if (fd < 0)
    {
        return;
    }
    int requested = queue_bytes > INT32_MAX ? INT32_MAX : (int)queue_bytes;
    if (requested < (int)WD_AUDIO_TX_MIN_PENDING_BYTES)
    {
        requested = (int)WD_AUDIO_TX_MIN_PENDING_BYTES;
    }
    (void)setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &requested, sizeof(requested));
}

static void wd_audio_sleep_us(unsigned usec) {
    struct timespec ts;
    ts.tv_sec  = (time_t)(usec / (WD_USEC_PER_MSEC * WD_MSEC_PER_SEC));
    ts.tv_nsec = (long)(usec % (WD_USEC_PER_MSEC * WD_MSEC_PER_SEC)) * (long)WD_NSEC_PER_USEC;
    while (nanosleep(&ts, &ts) != 0 && errno == EINTR)
    {
    }
}

struct wd_audio_stream {
    pthread_mutex_t lock;
    pthread_t       worker;
    bool            worker_started;
    bool            running;
    bool            stop_requested;
    bool            capture_started;
    bool            force_discontinuity;
    bool            capture_delivery_enabled;
    uint32_t        capture_callbacks_active;
    bool            capture_active_logged;
    bool            capture_idle_logged;
    uint64_t        capture_started_ns;

    int             tcp_fd, secure_wake_fd;
    pthread_mutex_t tx_lock;
    uint8_t         channels;
    uint32_t        bitrate;
    uint16_t        target_latency_ms;
    uint64_t        tx_max_pending_bytes;
    uint64_t        media_clock_start_ns;
    uint64_t        capture_next_pts;
    uint64_t        capture_clock_origin_position;
    uint64_t        capture_clock_origin_pts;
    uint32_t        capture_clock_id;
    uint32_t        capture_clock_rate_num;
    uint32_t        capture_clock_rate_denom;
    bool            capture_pts_valid;
    bool            capture_clock_valid;

    struct wd_audio_capture*     capture;
    struct wd_audio_encoder*     encoder;
    struct wd_async_tcp_sender*  tx;
    float*                       pcm_buffer;
    uint8_t*                     packet_buffer;
    uint8_t*                     payload_buffer;
    struct wd_audio_pcm_ring     ring;
    struct wd_audio_packetizer   packetizer;
    struct wd_audio_stream_stats stats;

    /* Immutable after successful creation so process-launch routing can read
     * these identifiers without borrowing storage from a replaceable capture. */
    char sink_name[WD_AUDIO_ROUTING_SINK_MAX];
    char sink_target[WD_AUDIO_ROUTING_TARGET_MAX];
};

static uint64_t wd_audio_graph_ticks_to_samples(uint64_t ticks, uint32_t rate_num, uint32_t rate_denom) {
    if (rate_num == 0 || rate_denom == 0)
    {
        return 0;
    }
    const __uint128_t scaled  = (__uint128_t)ticks * WD_AUDIO_SAMPLE_RATE_DEFAULT * rate_num;
    const __uint128_t samples = scaled / rate_denom;
    return samples > UINT64_MAX ? UINT64_MAX : (uint64_t)samples;
}

static uint64_t wd_audio_abs_difference(uint64_t a, uint64_t b) {
    return a >= b ? a - b : b - a;
}

static void wd_audio_stream_capture(void* userdata, const float* samples, uint32_t frames, uint8_t channels,
                                    const struct wd_audio_capture_timing* timing) {
    struct wd_audio_stream* stream = userdata;
    if (!stream || !timing || (!samples && !timing->silent) || frames == 0 || channels < stream->channels ||
        !__atomic_load_n(&stream->capture_delivery_enabled, __ATOMIC_ACQUIRE))
    {
        return;
    }

    __atomic_add_fetch(&stream->capture_callbacks_active, 1, __ATOMIC_ACQ_REL);
    if (!__atomic_load_n(&stream->capture_delivery_enabled, __ATOMIC_ACQUIRE))
    {
        __atomic_sub_fetch(&stream->capture_callbacks_active, 1, __ATOMIC_ACQ_REL);
        return;
    }

    const uint64_t observed_first_pts =
        wd_media_ns_to_samples(timing->cycle_start_ns, stream->media_clock_start_ns, WD_AUDIO_SAMPLE_RATE_DEFAULT);
    const uint64_t tolerance = (uint64_t)frames * WD_AUDIO_CAPTURE_TIMESTAMP_TOLERANCE_CYCLES;
    uint64_t       first_pts = observed_first_pts;

    if (timing->position_reliable)
    {
        bool clock_continuous = stream->capture_clock_valid && !timing->discontinuity && timing->clock_id == stream->capture_clock_id &&
                                timing->rate_num == stream->capture_clock_rate_num &&
                                timing->rate_denom == stream->capture_clock_rate_denom &&
                                timing->position >= stream->capture_clock_origin_position;
        if (clock_continuous)
        {
            const uint64_t delta_ticks   = timing->position - stream->capture_clock_origin_position;
            const uint64_t delta_samples = wd_audio_graph_ticks_to_samples(delta_ticks, timing->rate_num, timing->rate_denom);
            if (UINT64_MAX - stream->capture_clock_origin_pts < delta_samples)
            {
                clock_continuous = false;
            }
            else
            {
                first_pts = stream->capture_clock_origin_pts + delta_samples;
            }
        }

        if (!clock_continuous)
        {
            if (stream->capture_pts_valid)
            {
                __atomic_store_n(&stream->force_discontinuity, true, __ATOMIC_RELEASE);
            }
            stream->capture_clock_valid           = true;
            stream->capture_clock_origin_position = timing->position;
            stream->capture_clock_origin_pts      = observed_first_pts;
            stream->capture_clock_id              = timing->clock_id;
            stream->capture_clock_rate_num        = timing->rate_num;
            stream->capture_clock_rate_denom      = timing->rate_denom;
            first_pts                             = observed_first_pts;
        }
        else if (stream->capture_pts_valid && wd_audio_abs_difference(first_pts, stream->capture_next_pts) > tolerance)
        {
            /* Defensive fallback for a driver that changes position without
             * setting DISCONT. Re-anchor to the monotonic graph timestamp. */
            __atomic_store_n(&stream->force_discontinuity, true, __ATOMIC_RELEASE);
            stream->capture_clock_origin_position = timing->position;
            stream->capture_clock_origin_pts      = observed_first_pts;
            first_pts                             = observed_first_pts;
        }
    }
    else
    {
        stream->capture_clock_valid = false;
        if (stream->capture_pts_valid)
        {
            const uint64_t difference = wd_audio_abs_difference(observed_first_pts, stream->capture_next_pts);
            if (!timing->discontinuity && difference <= tolerance)
            {
                first_pts = stream->capture_next_pts;
            }
            else
            {
                __atomic_store_n(&stream->force_discontinuity, true, __ATOMIC_RELEASE);
            }
        }
    }

    stream->capture_pts_valid = true;
    stream->capture_next_pts  = UINT64_MAX - first_pts < frames ? UINT64_MAX : first_pts + frames;

    if (!wd_audio_pcm_ring_write_capture(&stream->ring, samples, frames, channels, timing->silent, first_pts))
    {
        __atomic_store_n(&stream->force_discontinuity, true, __ATOMIC_RELEASE);
        __atomic_add_fetch(&stream->stats.capture_overruns, 1, __ATOMIC_RELAXED);
    }
    else
    {
        __atomic_add_fetch(&stream->stats.captured_frames, frames, __ATOMIC_RELAXED);
    }
    __atomic_sub_fetch(&stream->capture_callbacks_active, 1, __ATOMIC_ACQ_REL);
}

static bool wd_audio_stream_send_config(struct wd_audio_stream* stream) {
    struct wd_audio_config_payload config;
    memset(&config, 0, sizeof(config));
    config.session_id          = stream->packetizer.session_id;
    config.connection_token    = stream->packetizer.connection_token;
    config.audio_epoch         = stream->packetizer.audio_epoch;
    config.media_clock_id      = stream->packetizer.media_clock_id;
    config.codec               = WD_AUDIO_CODEC_OPUS;
    config.sample_rate         = WD_AUDIO_SAMPLE_RATE_DEFAULT;
    config.channels            = stream->channels;
    config.frame_samples       = WD_AUDIO_FRAME_SAMPLES_DEFAULT;
    config.codec_delay_samples = wd_audio_encoder_delay_samples(stream->encoder);
    config.target_bitrate      = stream->bitrate;

    return wd_async_tcp_send_message(stream->tx, stream->tcp_fd, WD_MSG_AUDIO_CONFIG, &config, sizeof(config));
}

static void wd_audio_stream_drop_stale_queue(struct wd_audio_stream* stream) {
    pthread_mutex_lock(&stream->tx_lock);
    uint32_t dropped = wd_async_tcp_sender_drop_message_type(stream->tx, WD_MSG_AUDIO_PACKET);
    pthread_mutex_unlock(&stream->tx_lock);
    if (dropped != 0)
    {
        __atomic_add_fetch(&stream->stats.queue_drops, dropped, __ATOMIC_RELAXED);
    }
    wd_audio_pcm_ring_drop_all(&stream->ring);
    __atomic_store_n(&stream->force_discontinuity, true, __ATOMIC_RELEASE);
}

static void* wd_audio_stream_worker(void* userdata) {
    struct wd_audio_stream* stream  = userdata;
    float*                  pcm     = stream->pcm_buffer;
    uint8_t*                packet  = stream->packet_buffer;
    uint8_t*                payload = stream->payload_buffer;

    while (!__atomic_load_n(&stream->stop_requested, __ATOMIC_ACQUIRE))
    {
        if (!wd_audio_capture_healthy(stream->capture))
        {
            WD_LOG_ERROR("audio capture backend failed; closing audio channel");
            __atomic_store_n(&stream->running, false, __ATOMIC_RELEASE);
            __atomic_store_n(&stream->stop_requested, true, __ATOMIC_RELEASE);
            if (stream->tcp_fd >= 0)
            {
                (void)shutdown(stream->tcp_fd, SHUT_RDWR);
            }
            else if (stream->secure_wake_fd >= 0)
            {
                (void)wd_eventfd_signal(stream->secure_wake_fd);
            }
            break;
        }

        const uint64_t captured_frames = __atomic_load_n(&stream->stats.captured_frames, __ATOMIC_RELAXED);
        if (captured_frames != 0 && !stream->capture_active_logged)
        {
            stream->capture_active_logged = true;
            WD_LOG_INFO("private audio route active: sink=%s captured_frames=%llu", wd_audio_capture_sink_name(stream->capture),
                        (unsigned long long)captured_frames);
        }
        else if (captured_frames == 0 && !stream->capture_idle_logged &&
                 wd_now_ns() - stream->capture_started_ns >= WD_AUDIO_CAPTURE_IDLE_DIAGNOSTIC_NS)
        {
            stream->capture_idle_logged = true;
            WD_LOG_DEBUG("private audio sink has received no PCM for %llu seconds: "
                         "sink=%s target=%s; the launched application may be idle "
                         "or its playback stream may not be routed to WayDisplay",
                         (unsigned long long)(WD_AUDIO_CAPTURE_IDLE_DIAGNOSTIC_NS / WD_NSEC_PER_SEC),
                         wd_audio_capture_sink_name(stream->capture), wd_audio_capture_sink_target(stream->capture));
        }

        pthread_mutex_lock(&stream->tx_lock);
        wd_async_tcp_sender_reap(stream->tx);
        const bool queue_full = wd_async_tcp_sender_pending_bytes(stream->tx) >= stream->tx_max_pending_bytes;
        pthread_mutex_unlock(&stream->tx_lock);
        if (queue_full)
        {
            wd_audio_stream_drop_stale_queue(stream);
            wd_audio_sleep_us(WD_AUDIO_WORKER_SLEEP_US);
            continue;
        }

        uint64_t pts_samples = 0;
        bool     continuity  = true;
        uint32_t got         = wd_audio_pcm_ring_read(&stream->ring, pcm, WD_AUDIO_FRAME_SAMPLES_DEFAULT, &pts_samples, &continuity);
        if (got != WD_AUDIO_FRAME_SAMPLES_DEFAULT)
        {
            wd_audio_sleep_us(WD_AUDIO_WORKER_SLEEP_US);
            continue;
        }

        if (!continuity || __atomic_exchange_n(&stream->force_discontinuity, false, __ATOMIC_ACQ_REL))
        {
            if (!wd_audio_encoder_reset(stream->encoder))
            {
                __atomic_add_fetch(&stream->stats.encode_failures, 1, __ATOMIC_RELAXED);
                __atomic_store_n(&stream->force_discontinuity, true, __ATOMIC_RELEASE);
                continue;
            }
            wd_audio_packetizer_mark_discontinuity(&stream->packetizer);
            __atomic_add_fetch(&stream->stats.discontinuities, 1, __ATOMIC_RELAXED);
        }

        uint32_t packet_size = 0;
        if (!wd_audio_encoder_encode(stream->encoder, pcm, WD_AUDIO_FRAME_SAMPLES_DEFAULT, packet, WD_AUDIO_PACKET_MAX_PAYLOAD_BYTES,
                                     &packet_size))
        {
            __atomic_add_fetch(&stream->stats.encode_failures, 1, __ATOMIC_RELAXED);
            __atomic_store_n(&stream->force_discontinuity, true, __ATOMIC_RELEASE);
            continue;
        }

        struct wd_audio_packet_payload_header header;
        if (!wd_audio_packetizer_make_packet(&stream->packetizer, pts_samples, WD_AUDIO_FRAME_SAMPLES_DEFAULT, packet_size, &header))
        {
            continue;
        }
        memcpy(payload, &header, sizeof(header));
        memcpy(payload + sizeof(header), packet, packet_size);

        pthread_mutex_lock(&stream->tx_lock);
        const bool queued =
            wd_async_tcp_send_message(stream->tx, stream->tcp_fd, WD_MSG_AUDIO_PACKET, payload, (uint32_t)sizeof(header) + packet_size);
        pthread_mutex_unlock(&stream->tx_lock);
        if (!queued)
        {
            wd_audio_stream_drop_stale_queue(stream);
            continue;
        }

        __atomic_add_fetch(&stream->stats.encoded_packets, 1, __ATOMIC_RELAXED);
        __atomic_add_fetch(&stream->stats.encoded_bytes, packet_size, __ATOMIC_RELAXED);
    }

    for (unsigned i = 0; stream->tcp_fd >= 0 && i < WD_AUDIO_TX_DRAIN_POLLS && wd_async_tcp_sender_inflight(stream->tx) != 0; ++i)
    {
        wd_async_tcp_sender_reap(stream->tx);
        wd_audio_sleep_us(WD_AUDIO_TX_DRAIN_SLEEP_US);
    }

    return NULL;
}

static void wd_audio_stream_reset_stats(struct wd_audio_stream* stream) {
    if (!stream)
    {
        return;
    }
    __atomic_store_n(&stream->stats.captured_frames, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&stream->stats.capture_overruns, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&stream->stats.encoded_packets, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&stream->stats.encoded_bytes, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&stream->stats.queue_drops, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&stream->stats.discontinuities, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&stream->stats.encode_failures, 0, __ATOMIC_RELAXED);
}

static bool wd_audio_stream_capture_identity_locked(struct wd_audio_stream* stream) {
    const char* sink_name   = wd_audio_capture_sink_name(stream->capture);
    const char* sink_target = wd_audio_capture_sink_target(stream->capture);
    if (!sink_name || !sink_target || sink_name[0] == '\0' || sink_target[0] == '\0' || strlen(sink_name) >= sizeof(stream->sink_name) ||
        strlen(sink_target) >= sizeof(stream->sink_target))
    {
        return false;
    }
    if (stream->sink_name[0] != '\0')
    {
        return strcmp(stream->sink_name, sink_name) == 0 && strcmp(stream->sink_target, sink_target) == 0;
    }
    memcpy(stream->sink_name, sink_name, strlen(sink_name) + 1u);
    memcpy(stream->sink_target, sink_target, strlen(sink_target) + 1u);
    return true;
}

static bool wd_audio_stream_ensure_capture_locked(struct wd_audio_stream* stream) {
    if (!stream)
    {
        return false;
    }
    if (wd_audio_capture_healthy(stream->capture))
    {
        return true;
    }
    if (stream->worker_started || stream->capture_started)
    {
        return false;
    }

    if (stream->capture)
    {
        WD_LOG_WARN("recreating unavailable PipeWire private audio sink");
        wd_audio_capture_destroy(stream->capture);
        stream->capture = NULL;
    }
    if (!wd_audio_capture_create(&stream->capture, WD_AUDIO_CHANNELS_MAX, wd_audio_stream_capture, stream))
    {
        WD_LOG_ERROR("failed to recreate PipeWire private audio sink");
        return false;
    }
    if (!wd_audio_stream_capture_identity_locked(stream))
    {
        WD_LOG_ERROR("recreated private audio sink changed routing identity");
        wd_audio_capture_destroy(stream->capture);
        stream->capture = NULL;
        return false;
    }
    return true;
}

bool wd_audio_stream_create(struct wd_audio_stream** out_stream) {
    if (!out_stream)
    {
        return false;
    }
    *out_stream = NULL;
    if (!wd_audio_capture_available() || !wd_audio_encoder_available())
    {
        return false;
    }
    struct wd_audio_stream* stream = calloc(1, sizeof(*stream));
    if (!stream || pthread_mutex_init(&stream->lock, NULL) != 0)
    {
        free(stream);
        return false;
    }
    if (pthread_mutex_init(&stream->tx_lock, NULL) != 0)
    {
        pthread_mutex_destroy(&stream->lock);
        free(stream);
        return false;
    }
    stream->tcp_fd = -1;
    if (!wd_audio_stream_ensure_capture_locked(stream))
    {
        pthread_mutex_destroy(&stream->tx_lock);
        pthread_mutex_destroy(&stream->lock);
        free(stream);
        return false;
    }
    *out_stream = stream;
    return true;
}

void wd_audio_stream_destroy(struct wd_audio_stream* stream) {
    if (!stream)
    {
        return;
    }
    wd_audio_stream_stop(stream);
    wd_audio_capture_destroy(stream->capture);
    stream->capture = NULL;
    pthread_mutex_destroy(&stream->tx_lock);
    pthread_mutex_destroy(&stream->lock);
    free(stream);
}

bool wd_audio_stream_available(void) {
    return wd_audio_capture_available() && wd_audio_encoder_available();
}

bool wd_audio_stream_prepare(struct wd_audio_stream* stream) {
    if (!stream || !wd_audio_stream_available())
    {
        return false;
    }
    pthread_mutex_lock(&stream->lock);
    const bool ready = wd_audio_stream_ensure_capture_locked(stream);
    pthread_mutex_unlock(&stream->lock);
    return ready;
}

bool wd_audio_stream_ready(struct wd_audio_stream* stream) {
    if (!stream || !wd_audio_stream_available())
    {
        return false;
    }
    pthread_mutex_lock(&stream->lock);
    const bool ready = wd_audio_capture_healthy(stream->capture);
    pthread_mutex_unlock(&stream->lock);
    return ready;
}

const char* wd_audio_stream_sink_name(const struct wd_audio_stream* stream) {
    return stream && stream->sink_name[0] != '\0' ? stream->sink_name : NULL;
}

const char* wd_audio_stream_sink_target(const struct wd_audio_stream* stream) {
    return stream && stream->sink_target[0] != '\0' ? stream->sink_target : NULL;
}

const char* wd_audio_stream_capture_backend_name(void) {
    return wd_audio_capture_backend_name();
}

const char* wd_audio_stream_encoder_backend_name(void) {
    return wd_audio_encoder_backend_name();
}

static bool wd_audio_stream_start_transport(struct wd_audio_stream* stream, int tcp_fd, uint64_t generation, int wake_fd,
                                            uint8_t session_id, uint64_t connection_token, uint64_t audio_epoch, uint64_t media_clock_id,
                                            uint64_t media_clock_start_ns, uint8_t channels, uint32_t bitrate, uint16_t target_latency_ms) {
    if (!stream || (generation ? tcp_fd != -1 : tcp_fd < 0) || session_id == 0 || connection_token == 0 || audio_epoch == 0 ||
        media_clock_id == 0 || media_clock_start_ns == 0 || channels == 0 || channels > WD_AUDIO_CHANNELS_MAX ||
        !wd_audio_stream_available())
    {
        return false;
    }

    wd_audio_stream_stop(stream);
    pthread_mutex_lock(&stream->lock);
    if (!wd_audio_stream_ensure_capture_locked(stream))
    {
        pthread_mutex_unlock(&stream->lock);
        return false;
    }

    wd_audio_stream_reset_stats(stream);
    stream->tcp_fd                        = tcp_fd;
    stream->secure_wake_fd                = generation ? wake_fd : -1;
    stream->channels                      = channels;
    stream->bitrate                       = bitrate ? bitrate : WD_AUDIO_BITRATE_DEFAULT;
    stream->target_latency_ms             = target_latency_ms;
    stream->tx_max_pending_bytes          = wd_audio_tx_max_pending_bytes(stream->bitrate);
    stream->media_clock_start_ns          = media_clock_start_ns;
    stream->capture_next_pts              = 0;
    stream->capture_clock_origin_position = 0;
    stream->capture_clock_origin_pts      = 0;
    stream->capture_clock_id              = 0;
    stream->capture_clock_rate_num        = 0;
    stream->capture_clock_rate_denom      = 0;
    stream->capture_pts_valid             = false;
    stream->capture_clock_valid           = false;
    stream->capture_active_logged         = false;
    stream->capture_idle_logged           = false;
    stream->capture_started_ns            = wd_now_ns();
    if (!generation)
        wd_audio_limit_socket_send_buffer(tcp_fd, stream->tx_max_pending_bytes);
    stream->stop_requested      = false;
    stream->force_discontinuity = true;

    const uint32_t capacity_frames = (WD_AUDIO_SAMPLE_RATE_DEFAULT * WD_AUDIO_CAPTURE_RING_MS) / WD_MSEC_PER_SEC;
    const uint32_t sample_count    = WD_AUDIO_FRAME_SAMPLES_DEFAULT * channels;
    bool           ok              = wd_audio_pcm_ring_init(&stream->ring, capacity_frames, channels) &&
                                     wd_audio_encoder_create(&stream->encoder, channels, stream->bitrate) &&
                                     (generation ? wd_async_tcp_sender_create_secure(&stream->tx, generation)
                                                 : wd_async_tcp_sender_create(&stream->tx, WD_AUDIO_TX_RING_ENTRIES));
    if (generation)
        wd_async_tcp_sender_set_secure_wake(stream->tx, wake_fd);
    if (ok)
    {
        stream->pcm_buffer     = calloc(sample_count, sizeof(*stream->pcm_buffer));
        stream->packet_buffer  = malloc(WD_AUDIO_PACKET_MAX_PAYLOAD_BYTES);
        stream->payload_buffer = malloc(sizeof(struct wd_audio_packet_payload_header) + WD_AUDIO_PACKET_MAX_PAYLOAD_BYTES);
        ok                     = stream->pcm_buffer && stream->packet_buffer && stream->payload_buffer;
    }
    if (stream->tx)
    {
        wd_async_tcp_sender_set_max_pending_bytes(stream->tx, stream->tx_max_pending_bytes);
    }
    if (ok)
    {
        wd_audio_packetizer_begin(&stream->packetizer, session_id, connection_token, audio_epoch, media_clock_id);
        ok = wd_audio_stream_send_config(stream);
    }
    if (ok)
    {
        ok                     = pthread_create(&stream->worker, NULL, wd_audio_stream_worker, stream) == 0;
        stream->worker_started = ok;
    }
    if (ok)
    {
        __atomic_store_n(&stream->capture_delivery_enabled, true, __ATOMIC_RELEASE);
        ok                      = wd_audio_capture_start(stream->capture);
        stream->capture_started = ok;
        if (!ok)
        {
            __atomic_store_n(&stream->capture_delivery_enabled, false, __ATOMIC_RELEASE);
        }
    }
    if (ok)
    {
        __atomic_store_n(&stream->running, true, __ATOMIC_RELEASE);
        WD_LOG_INFO(
            "audio stream started: capture=%s encoder=%s codec=opus rate=%u channels=%u frame_samples=%u bitrate=%u target_latency_ms=%u",
            wd_audio_capture_backend_name(), wd_audio_encoder_backend_name(), WD_AUDIO_SAMPLE_RATE_DEFAULT, channels,
            (unsigned)WD_AUDIO_FRAME_SAMPLES_DEFAULT, stream->bitrate, target_latency_ms);
        WD_LOG_DEBUG("audio transport queue: userspace_max=%llu bytes target_ms=%u", (unsigned long long)stream->tx_max_pending_bytes,
                     WD_AUDIO_TX_QUEUE_MS);
        pthread_mutex_unlock(&stream->lock);
        return true;
    }

    __atomic_store_n(&stream->stop_requested, true, __ATOMIC_RELEASE);
    __atomic_store_n(&stream->capture_delivery_enabled, false, __ATOMIC_RELEASE);
    if (stream->capture_started)
    {
        wd_audio_capture_stop(stream->capture);
        stream->capture_started = false;
    }
    while (__atomic_load_n(&stream->capture_callbacks_active, __ATOMIC_ACQUIRE) != 0)
    {
        wd_audio_sleep_us(WD_AUDIO_TX_DRAIN_SLEEP_US);
    }
    if (stream->worker_started)
    {
        pthread_join(stream->worker, NULL);
        stream->worker_started = false;
    }
    wd_async_tcp_sender_destroy(stream->tx);
    wd_audio_encoder_destroy(stream->encoder);
    wd_audio_pcm_ring_finish(&stream->ring);
    free(stream->payload_buffer);
    free(stream->packet_buffer);
    free(stream->pcm_buffer);
    stream->payload_buffer = NULL;
    stream->packet_buffer  = NULL;
    stream->pcm_buffer     = NULL;
    stream->tx             = NULL;
    stream->encoder        = NULL;
    stream->tcp_fd         = -1;
    pthread_mutex_unlock(&stream->lock);
    return false;
}

bool wd_audio_stream_start(struct wd_audio_stream* stream, int tcp_fd, uint8_t session_id, uint64_t connection_token, uint64_t audio_epoch,
                           uint64_t media_clock_id, uint64_t media_clock_start_ns, uint8_t channels, uint32_t bitrate,
                           uint16_t target_latency_ms) {
    return wd_audio_stream_start_transport(stream, tcp_fd, 0, -1, session_id, connection_token, audio_epoch, media_clock_id,
                                           media_clock_start_ns, channels, bitrate, target_latency_ms);
}
bool wd_audio_stream_start_secure(struct wd_audio_stream* stream, uint64_t generation, int wake_fd, uint8_t session_id,
                                  uint64_t connection_token, uint64_t audio_epoch, uint64_t media_clock_id, uint64_t media_clock_start_ns,
                                  uint8_t channels, uint32_t bitrate, uint16_t target_latency_ms) {
    return wd_audio_stream_start_transport(stream, -1, generation, wake_fd, session_id, connection_token, audio_epoch, media_clock_id,
                                           media_clock_start_ns, channels, bitrate, target_latency_ms);
}
int wd_audio_stream_drain_secure(struct wd_audio_stream* stream, uint64_t generation, bool drained, wd_tcp_queue_sink_fn sink,
                                 void* context, uint64_t now) {
    if (!wd_audio_stream_running(stream))
        return -EPIPE;
    pthread_mutex_lock(&stream->tx_lock);
    if (drained)
        wd_async_tcp_sender_secure_finish(stream->tx, generation);
    int rc = wd_async_tcp_sender_drain_secure(stream->tx, generation, sink, context, now);
    pthread_mutex_unlock(&stream->tx_lock);
    return rc;
}

void wd_audio_stream_stop(struct wd_audio_stream* stream) {
    if (!stream)
    {
        return;
    }
    pthread_mutex_lock(&stream->lock);
    __atomic_store_n(&stream->stop_requested, true, __ATOMIC_RELEASE);
    __atomic_store_n(&stream->capture_delivery_enabled, false, __ATOMIC_RELEASE);
    if (stream->capture_started)
    {
        wd_audio_capture_stop(stream->capture);
        stream->capture_started = false;
    }
    while (__atomic_load_n(&stream->capture_callbacks_active, __ATOMIC_ACQUIRE) != 0)
    {
        wd_audio_sleep_us(WD_AUDIO_TX_DRAIN_SLEEP_US);
    }
    if (stream->worker_started)
    {
        pthread_join(stream->worker, NULL);
        stream->worker_started = false;
    }
    wd_async_tcp_sender_destroy(stream->tx);
    wd_audio_encoder_destroy(stream->encoder);
    wd_audio_pcm_ring_finish(&stream->ring);
    free(stream->payload_buffer);
    free(stream->packet_buffer);
    free(stream->pcm_buffer);
    stream->payload_buffer = NULL;
    stream->packet_buffer  = NULL;
    stream->pcm_buffer     = NULL;
    stream->tx             = NULL;
    stream->encoder        = NULL;
    stream->tcp_fd         = -1;
    __atomic_store_n(&stream->running, false, __ATOMIC_RELEASE);
    pthread_mutex_unlock(&stream->lock);
}

bool wd_audio_stream_running(const struct wd_audio_stream* stream) {
    return stream && __atomic_load_n(&stream->running, __ATOMIC_ACQUIRE);
}

void wd_audio_stream_get_stats(const struct wd_audio_stream* stream, struct wd_audio_stream_stats* stats) {
    if (!stats)
    {
        return;
    }
    memset(stats, 0, sizeof(*stats));
    if (!stream)
    {
        return;
    }
    stats->captured_frames  = __atomic_load_n(&stream->stats.captured_frames, __ATOMIC_RELAXED);
    stats->capture_overruns = __atomic_load_n(&stream->stats.capture_overruns, __ATOMIC_RELAXED);
    stats->encoded_packets  = __atomic_load_n(&stream->stats.encoded_packets, __ATOMIC_RELAXED);
    stats->encoded_bytes    = __atomic_load_n(&stream->stats.encoded_bytes, __ATOMIC_RELAXED);
    stats->queue_drops      = __atomic_load_n(&stream->stats.queue_drops, __ATOMIC_RELAXED);
    stats->discontinuities  = __atomic_load_n(&stream->stats.discontinuities, __ATOMIC_RELAXED);
    stats->encode_failures  = __atomic_load_n(&stream->stats.encode_failures, __ATOMIC_RELAXED);
}
