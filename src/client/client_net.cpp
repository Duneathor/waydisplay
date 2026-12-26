#include "waydisplay/wd_file.h"
#include "waydisplay/wd_endpoint.h"
#include "client_net.hpp"
#include <netdb.h>
#include "waydisplay/wd_generation.h"

#include "client_async_tcp.hpp"
#include "client_async_udp.hpp"
#include "client_config_validation.hpp"
#include "client_receive.hpp"
#include "client_transport.hpp"
#include "waydisplay/wd_eventfd.h"
#if WD_SECURITY_BACKEND_BUILT
#include "waydisplay/wd_tcp_connect.h"
#include "wd_password_input.h"
#include "wd_secure_connect.h"
#include "wd_secure_control_dispatch.h"
#include "wd_security_probe.h"
#include "wd_security_lite.h"

#include <sys/eventfd.h>
extern "C" {
#include "wd_security_memory.h"
}
#endif
#include "content_order.hpp"
#include "repair_policy.hpp"
#include "selection_sync.hpp"
#include "video_decode_queue_policy.h"
#include "video_decoder.hpp"
#include "video_keyframe_recovery.h"
#include "video_output_policy.hpp"
#include "video_packet_validation.h"
#include "waydisplay/wd_config.h"
#include "waydisplay/wd_input.h"
#include "waydisplay/wd_log.h"
#include "waydisplay/wd_media_clock.h"
#include "waydisplay/wd_net.h"
#include "waydisplay/wd_protocol.h"
#include "waydisplay/wd_protocol_dispatch.h"
#include "waydisplay/wd_selection.h"
#include "waydisplay/wd_time.h"
#include "waydisplay/wd_video_offer.h"

#include <algorithm>
#include <arpa/inet.h>
#include <array>
#include <climits>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <errno.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <unistd.h>
#include <vector>

namespace waydisplay {
#if WD_SECURITY_BACKEND_BUILT
struct ClientSecureSession {
    wd_security_runtime*                         runtime  = nullptr;
    wd_security_session_registry*                registry = nullptr;
    wd_endpoint                                  peer{};
    wd_security_handle                           control = 0, auxiliary[4]{}, paths[2]{};
    wd_secure_control_negotiation                negotiation{};
    bool                                         probes[2]{}, finished_path[2]{}, config_received = false;
    wd_buffer*                                   report[2]{};
    std::array<uint8_t, WD_IPV4_UDP_PAYLOAD_MAX> probe_buffer{};

    ~ClientSecureSession() {
        for (auto* frame : report)
            wd_buffer_release(frame);
        wd_secure_control_negotiation_clear(&negotiation);
        wd_security_session_registry_destroy(registry);
        wd_security_runtime_destroy(runtime);
    }
};
#endif

static bool flush_deferred_selection_texts(ClientState& state);
static bool resynchronize_selection_transport(ClientState& state);

namespace {

constexpr size_t MAX_TILE_REPAIR_REQUEST_PAYLOAD_BYTES = WD_TCP_MAX_PAYLOAD_SIZE;
constexpr size_t MAX_RETRANSMIT_REQUEST_ENTRY_CAP =
    (MAX_TILE_REPAIR_REQUEST_PAYLOAD_BYTES - sizeof(wd_tile_repair_request_payload_header)) / sizeof(wd_tile_repair_entry);
constexpr size_t MAX_RETRANSMIT_ENTRIES_PER_MESSAGE =
    MAX_RETRANSMIT_REQUEST_ENTRY_CAP > WD_GENERATION_BATCH ? WD_GENERATION_BATCH : MAX_RETRANSMIT_REQUEST_ENTRY_CAP;
constexpr uint64_t RETRANSMIT_GRACE_MIN_NS                = WD_LINK_RETRANSMIT_INFLIGHT_MIN_NS;
constexpr uint64_t RETRANSMIT_GRACE_DEFAULT_NS            = WD_LINK_RETRANSMIT_INFLIGHT_DEFAULT_NS;
constexpr uint64_t RETRANSMIT_GRACE_MAX_NS                = WD_LINK_RETRANSMIT_INFLIGHT_MAX_NS;
constexpr uint64_t MTU_PROBE_SERVER_STARTUP_DELAY_NS      = WD_NET_PROBE_STARTUP_DELAY_MS * WD_NSEC_PER_MSEC;
constexpr size_t   CLIENT_VIDEO_DECODE_QUEUE_CAPACITY     = WD_CLIENT_VIDEO_DECODE_INPUT_QUEUE_CAPACITY;
constexpr size_t   CLIENT_AUDIO_DECODE_QUEUE_CAPACITY     = WD_CLIENT_AUDIO_DECODE_QUEUE_CAPACITY;
constexpr uint64_t CLIENT_SELECTION_RECONNECT_INTERVAL_NS = 500u * WD_NSEC_PER_MSEC;

struct DeferredVideoFeedback {
    ClientState& state;
    uint32_t     flags = 0;

    ~DeferredVideoFeedback() noexcept {
        if (flags == 0)
        {
            return;
        }
        const uint16_t depth =
            static_cast<uint16_t>(std::min<uint32_t>(state.stats.video_decode_queue_depth.load(std::memory_order_relaxed), UINT16_MAX));
        (void)client_send_video_feedback(state, flags, depth, static_cast<uint16_t>(CLIENT_VIDEO_DECODE_QUEUE_CAPACITY));
    }
};

const char* video_mode_name(uint8_t mode) {
    switch (mode)
    {
    case WD_VIDEO_MODE_AUTO:
        return "auto";
    case WD_VIDEO_MODE_OFF:
        return "off";
    case WD_VIDEO_MODE_FORCE:
        return "force";
    default:
        return "unknown";
    }
}

const char* video_codec_name(uint32_t codec) {
    switch (codec)
    {
    case WD_VIDEO_CODEC_H264:
        return "h264";
    case WD_VIDEO_CODEC_H265:
        return "h265";
    case WD_VIDEO_CODEC_AV1:
        return "av1";
    case WD_VIDEO_CODEC_MASK:
        return "auto";
    default:
        return "none";
    }
}

const char* video_decoder_mode_name(uint8_t mode) {
    switch (mode)
    {
    case WD_CLIENT_VIDEO_DECODER_AUTO:
        return "auto";
    case WD_CLIENT_VIDEO_DECODER_OFF:
        return "off";
    case WD_CLIENT_VIDEO_DECODER_SOFTWARE:
        return "software";
    case WD_CLIENT_VIDEO_DECODER_VAAPI:
        return "vaapi";
    default:
        return "unknown";
    }
}

uint64_t clamp_retransmit_grace_ns(uint64_t ns) {
    return std::max(RETRANSMIT_GRACE_MIN_NS, std::min(RETRANSMIT_GRACE_MAX_NS, ns));
}

uint64_t ms_to_ns(uint16_t ms, uint64_t fallback_ns) {
    if (ms == 0)
    {
        return fallback_ns;
    }
    return static_cast<uint64_t>(ms) * WD_NSEC_PER_MSEC;
}

uint64_t clamp_timer_ns(uint64_t ns, uint64_t min_ns, uint64_t max_ns) {
    return std::max(min_ns, std::min(max_ns, ns));
}

uint64_t udp_gap_pressure_ns(const ClientState& state) {
    return clamp_timer_ns(state.udp_gap_pressure_ns.load(std::memory_order_relaxed), 0, WD_LINK_RTT_MAX_NS);
}

uint64_t summary_retransmit_grace_ns(const ClientState& state) {
    uint64_t grace_ns = clamp_timer_ns(state.summary_retransmit_grace_ns.load(std::memory_order_relaxed), WD_LINK_SUMMARY_GRACE_MIN_NS,
                                       WD_LINK_SUMMARY_GRACE_MAX_NS);
    uint64_t gap_ns   = udp_gap_pressure_ns(state);
    if (gap_ns >= WD_LINK_RUNTIME_GAP_PRESSURE_MIN_NS)
    {
        uint64_t gap_grace_ns = gap_ns + WD_NET_CLIENT_GAP_GRACE_NS;
        grace_ns = std::max(grace_ns, clamp_timer_ns(gap_grace_ns, WD_LINK_SUMMARY_GRACE_MIN_NS, WD_LINK_SUMMARY_GRACE_MAX_NS));
    }
    return grace_ns;
}

uint64_t retransmit_request_interval_ns(const ClientState& state) {
    uint64_t request_interval_ns = clamp_timer_ns(state.retransmit_request_interval_ns.load(std::memory_order_relaxed),
                                                  WD_LINK_RETRANSMIT_REQUEST_INTERVAL_MIN_NS, WD_LINK_RETRANSMIT_REQUEST_INTERVAL_MAX_NS);
    uint64_t gap_ns              = udp_gap_pressure_ns(state);
    if (gap_ns >= WD_LINK_RUNTIME_GAP_PRESSURE_MIN_NS)
    {
        request_interval_ns = std::max(request_interval_ns, clamp_timer_ns(gap_ns * 2ull, WD_LINK_RETRANSMIT_REQUEST_INTERVAL_MIN_NS,
                                                                           WD_LINK_RETRANSMIT_REQUEST_INTERVAL_MAX_NS));
    }
    return request_interval_ns;
}

uint64_t retransmit_inflight_grace_ns_locked(const ClientState& state) {
    uint64_t inflight_ns =
        clamp_timer_ns(state.retx_inflight_grace_ns, WD_LINK_RETRANSMIT_INFLIGHT_MIN_NS, WD_LINK_RETRANSMIT_INFLIGHT_MAX_NS);
    uint64_t gap_ns = udp_gap_pressure_ns(state);
    if (gap_ns >= WD_LINK_RUNTIME_GAP_PRESSURE_MIN_NS)
    {
        inflight_ns =
            std::max(inflight_ns, clamp_timer_ns(gap_ns * 2ull, WD_LINK_RETRANSMIT_INFLIGHT_MIN_NS, WD_LINK_RETRANSMIT_INFLIGHT_MAX_NS));
    }
    return inflight_ns;
}

uint64_t summary_clean_interval_ns_locked(const ClientState& state) {
    return clamp_timer_ns(ms_to_ns(state.config.clean_summary_interval_ms, WD_LINK_CLEAN_SUMMARY_INTERVAL_DEFAULT_NS),
                          WD_LINK_CLEAN_SUMMARY_INTERVAL_MIN_NS, WD_LINK_CLEAN_SUMMARY_INTERVAL_MAX_NS);
}

uint64_t large_summary_repair_grace_ns_locked(const ClientState& state) {
    return std::max({summary_retransmit_grace_ns(state), retransmit_request_interval_ns(state), summary_clean_interval_ns_locked(state)});
}

bool recent_concrete_repair_loss_signal(const ClientState& state, uint64_t now_ns) {
    const uint64_t until_ns = state.summary_repair_loss_signal_until_ns.load(std::memory_order_relaxed);
    return until_ns != 0 && now_ns < until_ns;
}

bool large_summary_repair_batch_locked(ClientState& state, uint16_t total_tiles, size_t candidate_count, uint64_t min_candidate_age_ns,
                                       uint64_t now_ns, bool record_suppressed) {
    if (total_tiles == 0 || candidate_count == 0 ||
        candidate_count * 100ull < static_cast<uint64_t>(total_tiles) * WD_LINK_LARGE_SUMMARY_REPAIR_PERCENT)
    {
        return false;
    }

    if (recent_concrete_repair_loss_signal(state, now_ns))
    {
        return false;
    }

    const uint64_t large_grace_ns = large_summary_repair_grace_ns_locked(state);
    const bool     blocked        = min_candidate_age_ns < large_grace_ns ||
                                    (state.summary_large_repair_not_before_ns != 0 && now_ns < state.summary_large_repair_not_before_ns);

    if (blocked)
    {
        if (record_suppressed)
        {
            state.stats.summary_retx_tiles_throttled.fetch_add(candidate_count, std::memory_order_relaxed);
        }
        return true;
    }

    const uint64_t cooldown_ns = std::max<uint64_t>(WD_LINK_LARGE_SUMMARY_REPAIR_COOLDOWN_NS, summary_clean_interval_ns_locked(state));
    state.summary_large_repair_not_before_ns = now_ns + cooldown_ns;
    return false;
}

void apply_link_timers_from_config(ClientState& state, const wd_server_config_payload& config) {
    const uint64_t summary_grace_ns = clamp_timer_ns(ms_to_ns(config.summary_retransmit_grace_ms, WD_LINK_SUMMARY_GRACE_DEFAULT_NS),
                                                     WD_LINK_SUMMARY_GRACE_MIN_NS, WD_LINK_SUMMARY_GRACE_MAX_NS);
    const uint64_t request_interval_ns =
        clamp_timer_ns(ms_to_ns(config.retransmit_request_interval_ms, WD_LINK_RETRANSMIT_REQUEST_INTERVAL_DEFAULT_NS),
                       WD_LINK_RETRANSMIT_REQUEST_INTERVAL_MIN_NS, WD_LINK_RETRANSMIT_REQUEST_INTERVAL_MAX_NS);
    const uint64_t inflight_ns   = clamp_timer_ns(ms_to_ns(config.retransmit_inflight_grace_ms, WD_LINK_RETRANSMIT_INFLIGHT_DEFAULT_NS),
                                                  WD_LINK_RETRANSMIT_INFLIGHT_MIN_NS, WD_LINK_RETRANSMIT_INFLIGHT_MAX_NS);
    const uint64_t reassembly_ns = clamp_timer_ns(ms_to_ns(config.tile_reassembly_timeout_ms, WD_LINK_TILE_REASSEMBLY_DEFAULT_NS),
                                                  WD_LINK_TILE_REASSEMBLY_MIN_NS, WD_LINK_TILE_REASSEMBLY_MAX_NS);
    const uint64_t reassembly_floor_ns = clamp_timer_ns(std::max<uint64_t>(WD_LINK_TILE_REASSEMBLY_MIN_NS, reassembly_ns / 2),
                                                        WD_LINK_TILE_REASSEMBLY_MIN_NS, WD_LINK_TILE_REASSEMBLY_MAX_NS);

    state.summary_retransmit_grace_ns.store(summary_grace_ns, std::memory_order_relaxed);
    state.retransmit_request_interval_ns.store(request_interval_ns, std::memory_order_relaxed);

    {
        std::lock_guard<std::mutex> lock(state.retx_mutex);
        state.retx_inflight_grace_ns = inflight_ns;
    }

    {
        std::lock_guard<std::mutex> lock(state.tile_reassembly_timeout_mutex);
        state.tile_reassembly_floor_ns.store(reassembly_floor_ns, std::memory_order_relaxed);
        state.tile_reassembly_timeout_ns.store(reassembly_ns, std::memory_order_relaxed);
        state.tile_reassembly_ewma_ns      = static_cast<double>(reassembly_ns);
        state.tile_reassembly_deviation_ns = static_cast<double>(reassembly_ns) / WD_CLIENT_RETRANSMIT_JITTER_INITIAL_DEVIATION_DIVISOR;
    }
}

uint64_t next_input_sequence(ClientState& state) {
    uint64_t seq = state.next_input_sequence.fetch_add(1, std::memory_order_relaxed);
    if (seq == 0)
    {
        seq = state.next_input_sequence.fetch_add(1, std::memory_order_relaxed);
    }
    return seq;
}

void remember_input_timestamp(ClientState& state, uint64_t sequence, uint64_t timestamp_ns) {
    if (sequence == 0 || timestamp_ns == 0)
    {
        return;
    }

    std::lock_guard<std::mutex> lock(state.input_timestamp_mutex);
    state.recent_input_timestamps.push_back({sequence, timestamp_ns});
    while (state.recent_input_timestamps.size() > WD_CLIENT_INPUT_TIMESTAMP_HISTORY_ENTRIES)
    {
        state.recent_input_timestamps.pop_front();
    }
}

bool handle_mtu_probe_start(ClientState& state, const uint8_t* payload, uint32_t payload_size) {
    if (payload_size != sizeof(wd_mtu_probe_start_payload))
    {
        return false;
    }

    wd_mtu_probe_start_payload start{};
    std::memcpy(&start, payload, sizeof(start));

    uint16_t              max_received = 0;
    const uint64_t        start_ns     = wd_now_ns();
    const uint64_t        deadline_ns  = start_ns + WD_NET_MTU_PROBE_CLIENT_DEADLINE_NS;
    std::vector<uint64_t> probe_offsets_ns;
    probe_offsets_ns.reserve(start.probe_count);

    std::vector<uint8_t> recvbuf(WD_UDP_TILE_HEADER_MAX_SIZE + UINT16_MAX);

    while (wd_now_ns() < deadline_ns)
    {
        ssize_t n = ::recv(state.session.transport.udp_fd, recvbuf.data(), recvbuf.size(), 0);

        if (n < 0)
        {
            if (errno == EAGAIN)
            {
                usleep(WD_NET_PROBE_RETRY_SLEEP_MS * WD_USEC_PER_MSEC);
                continue;
            }

            if (errno == EINTR)
            {
                continue;
            }

            break;
        }

        if (static_cast<size_t>(n) < WD_UDP_TILE_HEADER_MIN_SIZE)
        {
            continue;
        }

        wd_udp_tile_packet_decoded h{};
        if (!wd_udp_tile_packet_decode(recvbuf.data(), static_cast<size_t>(n), &h))
        {
            continue;
        }

        if (h.tile_id != WD_UDP_TILE_ID_MTU_PROBE)
        {
            continue;
        }

        if (h.session_id != start.session_id || h.connection_token != start.connection_token || h.tile_pkt_count != start.probe_count ||
            h.tile_pkt_id >= start.probe_count)
        {
            continue;
        }

        if (h.tile_payload_size != h.payload_size)
        {
            continue;
        }

        if (static_cast<size_t>(n) != (size_t)h.header_size + h.payload_size)
        {
            continue;
        }

        const uint64_t rx_ns     = wd_now_ns();
        uint64_t       offset_ns = rx_ns - start_ns;
        if (offset_ns > MTU_PROBE_SERVER_STARTUP_DELAY_NS)
        {
            offset_ns -= MTU_PROBE_SERVER_STARTUP_DELAY_NS;
        }
        probe_offsets_ns.push_back(offset_ns);

        if (h.payload_size > max_received)
        {
            max_received = h.payload_size;
        }
    }

    if (!probe_offsets_ns.empty())
    {
        double mean_ns = 0.0;
        for (uint64_t sample : probe_offsets_ns)
        {
            mean_ns += static_cast<double>(sample);
        }
        mean_ns /= static_cast<double>(probe_offsets_ns.size());

        double variance_ns = 0.0;
        for (uint64_t sample : probe_offsets_ns)
        {
            const double delta = static_cast<double>(sample) - mean_ns;
            variance_ns += delta * delta;
        }
        variance_ns /= static_cast<double>(probe_offsets_ns.size());

        const double stddev_ns = std::sqrt(variance_ns);
        state.retx_inflight_grace_ns =
            clamp_retransmit_grace_ns(static_cast<uint64_t>(mean_ns + WD_CLIENT_RETRANSMIT_JITTER_STDDEV_MULTIPLIER * stddev_ns));
    }
    else
    {
        state.retx_inflight_grace_ns = RETRANSMIT_GRACE_DEFAULT_NS;
    }

    if (max_received == 0)
    {
        max_received = WD_UDP_PAYLOAD_TARGET;
    }

    wd_mtu_probe_result_payload result{};
    result.session_id               = start.session_id;
    result.connection_token         = start.connection_token;
    result.max_udp_payload_received = max_received;

    return wd_send_tcp_message(state.session.transport.control_fd, WD_MSG_MTU_PROBE_RESULT, &result, sizeof(result));
}

bool handle_throughput_probe_start(ClientState& state, const uint8_t* payload, uint32_t payload_size) {
    if (payload_size != sizeof(wd_throughput_probe_start_payload))
    {
        return false;
    }

    wd_throughput_probe_start_payload start{};
    std::memcpy(&start, payload, sizeof(start));

    if (start.probe_count == 0 || start.probe_count > UINT8_MAX || start.payload_size == 0)
    {
        return false;
    }

    const bool duration_limited = start.probe_count == UINT8_MAX;

    uint64_t       bytes_received   = 0;
    uint32_t       packets_received = 0;
    const uint64_t start_ns         = wd_now_ns();
    const uint64_t deadline_ns =
        start_ns + (static_cast<uint64_t>(start.duration_ms) + WD_NET_THROUGHPUT_DEADLINE_PADDING_MS) * WD_NSEC_PER_MSEC;

    std::vector<uint8_t> recvbuf(WD_UDP_TILE_HEADER_MAX_SIZE + UINT16_MAX);

    while (wd_now_ns() < deadline_ns && (duration_limited || packets_received < start.probe_count))
    {
        ssize_t n = ::recv(state.session.transport.udp_fd, recvbuf.data(), recvbuf.size(), 0);

        if (n < 0)
        {
            if (errno == EAGAIN)
            {
                usleep(WD_NET_PROBE_RETRY_SLEEP_MS * WD_USEC_PER_MSEC);
                continue;
            }

            if (errno == EINTR)
            {
                continue;
            }

            break;
        }

        if (static_cast<size_t>(n) < WD_UDP_TILE_HEADER_MIN_SIZE)
        {
            continue;
        }

        wd_udp_tile_packet_decoded h{};
        if (!wd_udp_tile_packet_decode(recvbuf.data(), static_cast<size_t>(n), &h))
        {
            continue;
        }

        if (h.tile_id != WD_UDP_TILE_ID_THROUGHPUT_PROBE)
        {
            continue;
        }

        if (h.session_id != start.session_id || h.connection_token != start.connection_token || h.tile_pkt_count != start.probe_count ||
            h.tile_pkt_id >= start.probe_count)
        {
            continue;
        }

        if (h.payload_size != start.payload_size || h.tile_payload_size != h.payload_size)
        {
            continue;
        }

        if (static_cast<size_t>(n) != (size_t)h.header_size + h.payload_size)
        {
            continue;
        }

        bytes_received += static_cast<uint64_t>(n);
        packets_received++;
    }

    uint16_t duration_ms = start.duration_ms;
    if (duration_ms == 0)
    {
        duration_ms = 1;
    }

    wd_throughput_probe_result_payload result{};
    result.session_id       = start.session_id;
    result.connection_token = start.connection_token;
    result.bytes_received   = bytes_received;
    result.packets_received = packets_received;
    result.duration_ms      = duration_ms;

    return wd_send_tcp_message(state.session.transport.control_fd, WD_MSG_THROUGHPUT_PROBE_RESULT, &result, sizeof(result));
}

bool handle_link_probe_ping(ClientState& state, const uint8_t* payload, uint32_t payload_size) {
    if (!payload || payload_size != sizeof(wd_link_probe_payload))
    {
        return false;
    }

    wd_link_probe_payload pong{};
    std::memcpy(&pong, payload, sizeof(pong));
    return wd_send_tcp_message(state.session.transport.control_fd, WD_MSG_LINK_PROBE_PONG, &pong, sizeof(pong));
}

wd_client_hello_payload build_client_hello(ClientState& state) {
    wd_client_hello_payload hello{};
    hello.tile_transport          = state.stream_config.tile_transport;
    hello.client_udp_port         = state.client_udp_port;
    hello.requested_session_fps   = state.stream_config.requested_session_fps;
    hello.desired_width           = state.desired_width;
    hello.desired_height          = state.desired_height;
    hello.link_cap_kib_per_second = state.stream_config.link_cap_kib_per_second;
    const auto decoder_mode = state.stream_config.video_decoder_mode;
    const auto decoder = wd_client_video_offer_enabled(state.stream_config.video_mode, decoder_mode)
                             ? client_video_decoder_capabilities(state.session.video_decoder, decoder_mode)
                             : wd_video_caps{};
    const uint32_t              requested_video_codecs = state.stream_config.video_codec_mask & WD_VIDEO_CODEC_MASK;
    const wd_client_video_offer video_offer            = wd_client_video_offer_decide(
        state.stream_config.video_mode, decoder_mode, decoder.codecs, requested_video_codecs);
    const bool video_decoder_available = (video_offer.capabilities & WD_CLIENT_CAP_VIDEO_STREAM) != 0;
    const bool audio_available = !state.stream_config.disable_audio && state.session.audio_playback && client_audio_playback_available();
    hello.capabilities                 = video_offer.capabilities | WD_CLIENT_CAP_COMPACT;
    if (audio_available)
    {
        hello.capabilities |= WD_CLIENT_CAP_AUDIO_STREAM;
        if (state.stream_config.force_audio)
            hello.capabilities |= WD_CLIENT_CAP_FORCE_AUDIO;
        hello.audio_codecs            = WD_AUDIO_CODEC_OPUS;
        hello.audio_transport         = WD_AUDIO_TRANSPORT_TCP;
        hello.audio_max_channels      = WD_AUDIO_CHANNELS_MAX;
        hello.audio_target_latency_ms = WD_AUDIO_TARGET_LATENCY_MS_DEFAULT;
    }
    hello.video_codecs                 = video_offer.codecs;
    hello.video_hw_codecs              = static_cast<uint8_t>(video_offer.codecs & decoder.hardware);
    hello.video_decode_cpus            = video_offer.codecs != hello.video_hw_codecs ? decoder.cpus : 0;
    hello.video_transport              = video_offer.transport;
    hello.video_mode                   = state.stream_config.video_mode;
    hello.video_min_dirty_percent      = state.stream_config.video_min_dirty_percent;
    hello.video_enter_seconds          = state.stream_config.video_enter_seconds;
    hello.video_bitrate_kib_per_second = state.stream_config.video_bitrate_kib_per_second;
    hello.video_exit_dirty_percent     = state.stream_config.video_exit_dirty_percent;
    hello.video_exit_seconds           = state.stream_config.video_exit_seconds;

    WD_LOG_INFO(
        "video mode control: mode=%s codec=%s bitrate_kib=%u min_dirty_pct=%u enter_seconds=%u exit_dirty_pct=%u exit_seconds=%u "
        "decoder_backend=%s decoder_available=%s",
        video_mode_name(state.stream_config.video_mode), video_codec_name(requested_video_codecs),
        static_cast<unsigned>(state.stream_config.video_bitrate_kib_per_second),
        static_cast<unsigned>(state.stream_config.video_min_dirty_percent), static_cast<unsigned>(state.stream_config.video_enter_seconds),
        static_cast<unsigned>(state.stream_config.video_exit_dirty_percent), static_cast<unsigned>(state.stream_config.video_exit_seconds),
        video_decoder_mode_name(state.stream_config.video_decoder_mode), video_decoder_available ? "yes" : "no");
    WD_LOG_INFO("audio mode: requested=%s backend=%s codec=%s transport=%s target_latency_ms=%u",
                state.stream_config.disable_audio ? "disabled" : "enabled", client_audio_playback_backend_name(),
                audio_available ? "opus" : "none", audio_available ? "tcp" : "none", WD_AUDIO_TARGET_LATENCY_MS_DEFAULT);

    return hello;
}

bool apply_negotiated_config(ClientState& state, const wd_client_hello_payload& hello) {
    ClientConfigValidationError config_error{};
    if (!client_normalize_and_validate_server_config(state.config, &config_error))
    {
        WD_LOG_ERROR("invalid or unsupported server config: reason=%s display=%ux%u tile=%ux%u grid=%ux%u total=%u udp=%u",
                     client_config_validation_error_name(config_error), state.config.width, state.config.height, state.config.tile_width,
                     state.config.tile_height, state.config.tiles_x, state.config.tiles_y, state.config.total_tiles,
                     state.config.udp_payload_target);
        return false;
    }
    if (!client_server_config_matches_offer(state.config, hello, &config_error))
    {
        WD_LOG_ERROR("server config exceeds client offer: reason=%s capabilities=0x%x video=0x%x/%u audio=%u/%u/%u",
                     client_config_validation_error_name(config_error), state.config.capabilities, state.config.video_codecs,
                     state.config.video_transport, state.config.audio_codec, state.config.audio_transport, state.config.audio_channels);
        return false;
    }

    if (state.config.capabilities & WD_SERVER_CAP_AUDIO_LIMITED)
        wd_log_status("Audio disabled below 1 MB/s. Use --force-audio to request it on slow links.");
    else if (state.stream_config.force_audio && !(state.config.capabilities & WD_SERVER_CAP_AUDIO_STREAM))
        wd_log_status("Forced audio unavailable. Check the audio backend and link budget.");
    state.session.tcp_tiles = state.config.tile_transport == WD_TILE_TCP;
    WD_LOG_INFO("tile transport: selected=%s", state.session.tcp_tiles ? "tcp" : "udp");
    apply_link_timers_from_config(state, state.config);
    state.media_clock_id              = state.config.media_clock_id;
    state.media_clock_local_origin_ns = wd_now_ns();

    state.video_stream_negotiated   = (state.config.capabilities & WD_SERVER_CAP_VIDEO_STREAM) != 0 &&
                                      (state.config.video_codecs & WD_VIDEO_CODEC_MASK) != 0 &&
                                      state.config.video_transport == WD_VIDEO_TRANSPORT_TCP;
    state.video_codecs              = state.video_stream_negotiated ? state.config.video_codecs : 0;
    state.video_transport           = state.video_stream_negotiated ? state.config.video_transport : 0;
    state.video_feedback_negotiated = state.video_stream_negotiated && (state.config.capabilities & WD_SERVER_CAP_VIDEO_FEEDBACK) != 0;
    state.audio_stream_negotiated   = !state.stream_config.disable_audio && (state.config.capabilities & WD_SERVER_CAP_AUDIO_STREAM) != 0 &&
                                      state.config.audio_codec == WD_AUDIO_CODEC_OPUS &&
                                      state.config.audio_transport == WD_AUDIO_TRANSPORT_TCP && state.session.audio_playback != nullptr;
    state.audio_codec               = state.audio_stream_negotiated ? state.config.audio_codec : 0;
    state.audio_transport           = state.audio_stream_negotiated ? state.config.audio_transport : 0;
    state.audio_channels            = state.audio_stream_negotiated ? state.config.audio_channels : 0;
    state.audio_target_latency_ms   = state.audio_stream_negotiated ? state.config.audio_target_latency_ms : 0;

    if (!state.session.tcp_tiles)
        WD_LOG_INFO("UDP payload target: %u", state.config.udp_payload_target);
    WD_LOG_INFO("video stream negotiation: %s codec=%s transport=%s", state.video_stream_negotiated ? "enabled" : "unavailable",
                state.video_stream_negotiated ? video_codec_name(state.video_codecs) : "none",
                state.video_stream_negotiated ? "tcp" : "none");
    WD_LOG_INFO("audio stream negotiation: %s codec=%s transport=%s rate=%u channels=%u target_latency_ms=%u",
                state.audio_stream_negotiated ? "enabled" : (state.stream_config.disable_audio ? "disabled by client" : "unavailable"),
                state.audio_stream_negotiated ? "opus" : "none", state.audio_stream_negotiated ? "tcp" : "none",
                state.audio_stream_negotiated ? state.config.audio_sample_rate : 0, state.audio_channels, state.audio_target_latency_ms);
    WD_LOG_INFO("link timers: rtt=%ums summary_grace=%ums request_interval=%ums inflight=%ums reassembly=%ums summary_delta=%u/%ums",
                state.config.link_rtt_ms, state.config.summary_retransmit_grace_ms, state.config.retransmit_request_interval_ms,
                state.config.retransmit_inflight_grace_ms, state.config.tile_reassembly_timeout_ms, state.config.active_summary_interval_ms,
                state.config.clean_summary_interval_ms);

    return true;
}

bool receive_server_config(ClientState& state) {
    const auto hello = build_client_hello(state);
    if (!wd_send_tcp_message(state.session.transport.control_fd, WD_MSG_CLIENT_HELLO, &hello, sizeof(hello)))
    {
        WD_LOG_ERROR("failed to send CLIENT_HELLO");
        return false;
    }

#if WD_SECURITY_BACKEND_BUILT
    if (state.session.lite)
    {
        const char* error = wd_lite_client_authenticate(state.session.lite, state.session.transport.control_fd, WD_MSG_CLIENT_HELLO,
                                                       &hello, sizeof(hello), wd_now_ns() + WD_TCP_NEGOTIATION_FRAME_MAX_LIFETIME_NS);
        if (error)
        {
            WD_LOG_ERROR("lite authentication failed: %s", error);
            return false;
        }
    }
#endif
    wd_tcp_reader negotiation_reader{};
    wd_tcp_reader_init(&negotiation_reader, wd_protocol_channel_max_payload(WD_PROTOCOL_CHANNEL_CONTROL, WD_PROTOCOL_PHASE_NEGOTIATION,
                                                                            WD_PROTOCOL_SERVER_TO_CLIENT));
    const uint64_t negotiation_deadline_ns = wd_now_ns() + static_cast<uint64_t>(WD_TCP_NEGOTIATION_TIMEOUT_MS) * WD_NSEC_PER_MSEC;

    for (;;)
    {
        wd_tcp_message             message{};
        const wd_tcp_reader_status status = wd_tcp_reader_wait_for_message(
            &negotiation_reader, state.session.transport.control_fd, static_cast<uint64_t>(WD_TCP_HANDSHAKE_TIMEOUT_MS) * WD_NSEC_PER_MSEC,
            WD_TCP_NEGOTIATION_FRAME_MAX_LIFETIME_NS, negotiation_deadline_ns, WD_TCP_NEGOTIATION_POLL_SLICE_MS, nullptr, nullptr,
            &message);
        if (status != WD_TCP_READER_MESSAGE)
        {
            WD_LOG_ERROR("server negotiation receive ended status=%d timeout_ms=%ld", static_cast<int>(status),
                         WD_TCP_NEGOTIATION_TIMEOUT_MS);
            wd_tcp_reader_destroy(&negotiation_reader);
            return false;
        }

        const uint16_t message_type = message.message_type;
        const uint8_t* payload      = message.payload;
        const uint32_t payload_size = message.payload_size;

        if (!wd_protocol_message_allowed(message_type, WD_PROTOCOL_CHANNEL_CONTROL, WD_PROTOCOL_PHASE_NEGOTIATION,
                                         WD_PROTOCOL_SERVER_TO_CLIENT, payload_size))
        {
            WD_LOG_ERROR("rejected negotiation message=%s(%u) size=%u", wd_protocol_message_name(message_type), message_type, payload_size);
            wd_tcp_message_release(&message);
            wd_tcp_reader_destroy(&negotiation_reader);
            return false;
        }

        if (message_type == WD_MSG_MTU_PROBE_START)
        {
            const bool ok = hello.tile_transport != WD_TILE_TCP && handle_mtu_probe_start(state, payload, payload_size);
            wd_tcp_message_release(&message);

            if (!ok)
            {
                WD_LOG_ERROR("failed UDP MTU probe");
                wd_tcp_reader_destroy(&negotiation_reader);
                return false;
            }

            continue;
        }

        if (message_type == WD_MSG_THROUGHPUT_PROBE_START)
        {
            const bool ok = hello.tile_transport != WD_TILE_TCP && handle_throughput_probe_start(state, payload, payload_size);
            wd_tcp_message_release(&message);

            if (!ok)
            {
                WD_LOG_ERROR("failed UDP throughput probe");
                wd_tcp_reader_destroy(&negotiation_reader);
                return false;
            }

            continue;
        }

        if (message_type == WD_MSG_LINK_PROBE_PING)
        {
            const bool ok = handle_link_probe_ping(state, payload, payload_size);
            wd_tcp_message_release(&message);

            if (!ok)
            {
                WD_LOG_ERROR("failed TCP link probe");
                wd_tcp_reader_destroy(&negotiation_reader);
                return false;
            }

            continue;
        }

        if (message_type == WD_MSG_SERVER_CONFIG && payload_size == sizeof(wd_server_config_payload))
        {
            std::memcpy(&state.config, payload, sizeof(state.config));
            wd_tcp_message_release(&message);
            break;
        }

        WD_LOG_ERROR("unexpected TCP message while waiting for SERVER_CONFIG: %u", message_type);
        wd_tcp_message_release(&message);
        wd_tcp_reader_destroy(&negotiation_reader);
        return false;
    }

    wd_tcp_reader_destroy(&negotiation_reader);

    return apply_negotiated_config(state, hello);
}

struct SummaryRepairCandidate {
    uint16_t tile_id;
    uint64_t generation;
    uint64_t pending_since_ns;
};

void ensure_retransmit_tracking_locked(ClientState& state, uint16_t total_tiles) {
    if (state.retx_queued_generation.size() != total_tiles)
    {
        state.retx_queued_generation.assign(total_tiles, 0);
    }
    if (state.retx_retry_shift.size() != total_tiles)
    {
        state.retx_retry_shift.assign(total_tiles, 0);
    }
    if (state.retx_last_requested_generation.size() != total_tiles)
    {
        state.retx_last_requested_generation.assign(total_tiles, 0);
    }
    if (state.retx_last_request_ns.size() != total_tiles)
    {
        state.retx_last_request_ns.assign(total_tiles, 0);
    }
    if (state.retx_inflight_generation.size() != total_tiles)
    {
        state.retx_inflight_generation.assign(total_tiles, 0);
    }
    if (state.retx_inflight_since_ns.size() != total_tiles)
    {
        state.retx_inflight_since_ns.assign(total_tiles, 0);
    }

    if (state.retx_queue.tile_count() != total_tiles)
    {
        state.retx_queue = ClientRepairQueue(total_tiles);
    }
    if (state.retx_summary_pending_generation.size() != total_tiles || state.retx_summary_pending_since_ns.size() != total_tiles ||
        state.retx_summary_due_queue.tile_count() != total_tiles)
    {
        state.retx_summary_pending_generation.assign(total_tiles, 0);
        state.retx_summary_pending_since_ns.assign(total_tiles, 0);
        state.retx_summary_due_queue = ClientRepairQueue(total_tiles);
    }
}

uint64_t repair_retry_ns_locked(const ClientState& state, uint16_t id, uint64_t generation) {
    uint64_t retry_ns = 0;
    if (state.retx_inflight_generation[id] >= generation && state.retx_inflight_since_ns[id] != 0)
    {
        const uint64_t grace = retransmit_inflight_grace_ns_locked(state);
        retry_ns = std::min(state.retx_inflight_since_ns[id], UINT64_MAX - grace) + grace;
    }
    if (state.retx_last_requested_generation[id] >= generation && state.retx_last_request_ns[id] != 0)
    {
        const uint64_t interval = retransmit_request_interval_ns(state);
        retry_ns = std::max(retry_ns, std::min(state.retx_last_request_ns[id], UINT64_MAX - interval) + interval);
    }
    return retry_ns;
}

bool client_repair_pressure_high_locked(const ClientState& state, uint16_t total_tiles, size_t promoting = 0) {
    if (total_tiles == 0)
    {
        return false;
    }

    const uint64_t pressure_tiles =
        std::max<uint64_t>(WD_CLIENT_REPAIR_PRESSURE_MAX_QUEUE_TILES, (uint64_t)total_tiles * WD_CLIENT_REPAIR_PRESSURE_PERCENT / 100ull);
    return state.retx_queue.size() >= pressure_tiles || state.retx_summary_due_queue.size() + promoting >= pressure_tiles;
}

size_t limit_repair_candidates_under_pressure_locked(const ClientState& state, uint16_t total_tiles,
                                                     std::vector<SummaryRepairCandidate>& candidates) {
    if (!client_repair_pressure_high_locked(state, total_tiles) || candidates.size() <= WD_CLIENT_REPAIR_PRESSURE_MAX_QUEUE_TILES)
    {
        return 0;
    }

    /* Generations are per-tile and are not comparable across different tile IDs.
     * Prefer the oldest missing tiles, and leave the remaining candidates in the
     * summary-pending table for the next promotion pass. Clearing them here can
     * strand a static-screen repair until the next full sanity summary. */
    std::sort(candidates.begin(), candidates.end(), [](const SummaryRepairCandidate& a, const SummaryRepairCandidate& b) {
        if (a.pending_since_ns != b.pending_since_ns)
        {
            return a.pending_since_ns < b.pending_since_ns;
        }
        return a.tile_id < b.tile_id;
    });

    const size_t deferred = candidates.size() - WD_CLIENT_REPAIR_PRESSURE_MAX_QUEUE_TILES;
    candidates.resize(WD_CLIENT_REPAIR_PRESSURE_MAX_QUEUE_TILES);
    return deferred;
}

bool queue_retransmit_tile_locked(ClientState& state, uint16_t tile_id, uint64_t generation, uint16_t total_tiles) {
    if (tile_id >= total_tiles || generation == 0)
    {
        return false;
    }

    client_queue_repair_locked(state, tile_id, generation);
    return true;
}

void queue_retransmits_from_summary(ClientState& state, const uint8_t* payload, uint32_t payload_size) {
    if (payload_size < sizeof(wd_tile_summary_payload_header))
    {
        state.stats.udp_ignored_invalid.fetch_add(1, std::memory_order_relaxed);
        return;
    }

    wd_tile_summary_payload_header summary{};
    std::memcpy(&summary, payload, sizeof(summary));

    const uint64_t now_ns = wd_now_ns();

    wd_tile_generation_entry entries[WD_GENERATION_BATCH];
    if (!wd_generation_unpack(entries, payload + sizeof(summary), payload_size - sizeof(summary), summary.tile_count) ||
        (summary.flags & ~WD_TILE_SUMMARY_FLAG_MASK) != 0)
    {
        state.stats.udp_ignored_invalid.fetch_add(1, std::memory_order_relaxed);
        return;
    }

    uint16_t total_tiles = 0;
    {
        std::lock_guard<std::mutex> config_lock(state.config_mutex);
        if (summary.session_id != state.config.session_id || summary.connection_token != state.config.connection_token)
        {
            return;
        }
        total_tiles = state.config.total_tiles;
    }
    if (!wd_tile_summary_count_is_valid(summary.flags, summary.tile_count, total_tiles))
    {
        state.stats.udp_ignored_invalid.fetch_add(1, std::memory_order_relaxed);
        return;
    }

    /* A summary is an atomic statement about one content epoch. Reject the
     * whole message if any entry is outside the negotiated base-tile grid; a
     * malformed summary must never advance global content ownership. */
    for (uint16_t i = 0; i < summary.tile_count; ++i)
    {
        if (entries[i].tile_id >= total_tiles)
        {
            state.stats.udp_ignored_invalid.fetch_add(1, std::memory_order_relaxed);
            return;
        }
    }

    if (client_accept_content_epoch(state, summary.content_epoch, WD_CLIENT_CONTENT_OWNER_TILES) == ClientContentEpochDecision::Stale)
    {
        return;
    }

    {
        std::scoped_lock generation_retx_lock(state.config_mutex, state.generation_mutex, state.retx_mutex);

        if (total_tiles == 0 || state.received_generation.size() != total_tiles || state.retx_content_epoch != summary.content_epoch ||
            state.config.connection_token != summary.connection_token || state.config.session_id != summary.session_id)
        {
            return;
        }

        ensure_retransmit_tracking_locked(state, total_tiles);

        uint64_t                            newly_deferred_from_summary = 0;
        std::vector<SummaryRepairCandidate> candidates;
        uint64_t min_candidate_age_ns = UINT64_MAX;

        for (uint16_t i = 0; i < summary.tile_count; ++i)
        {
            const wd_tile_generation_entry& entry = entries[i];

            if (entry.tile_generation < state.retx_summary_pending_generation[entry.tile_id])
            {
                continue;
            }
            if (entry.tile_generation <= state.received_generation[entry.tile_id]) [[likely]]
            {
                if (state.retx_summary_pending_generation[entry.tile_id] != 0) [[unlikely]]
                {
                    client_clear_summary_hint_locked(state, entry.tile_id);
                }
                continue;
            }

            /*
             * Summaries are sent immediately after tile sends, and TCP can
             * easily beat the corresponding UDP tile packets to the client.
             * Treat the first sighting of a newer generation as an in-flight
             * hint, not proof of loss. Queue repair only after a short local
             * grace period or from a partial-tile timeout.
             */
            if (state.retx_summary_pending_generation[entry.tile_id] < entry.tile_generation)
            {
                client_note_summary_gap_locked(state, entry.tile_id, entry.tile_generation, now_ns, summary_retransmit_grace_ns(state));
                if (state.retx_summary_pending_generation[entry.tile_id] != 0)
                {
                    newly_deferred_from_summary++;
                }
                continue;
            }

            const uint64_t pending_since_ns = state.retx_summary_pending_since_ns[entry.tile_id];
            if ((pending_since_ns != 0 && (now_ns < pending_since_ns || now_ns - pending_since_ns < summary_retransmit_grace_ns(state))) ||
                repair_retry_ns_locked(state, entry.tile_id, entry.tile_generation) > now_ns)
            {
                continue;
            }

            const uint64_t candidate_age_ns = pending_since_ns != 0 && now_ns >= pending_since_ns ? now_ns - pending_since_ns : 0;
            min_candidate_age_ns            = std::min(min_candidate_age_ns, candidate_age_ns);
            candidates.push_back({entry.tile_id, entry.tile_generation, pending_since_ns});
        }

        if (newly_deferred_from_summary != 0)
        {
            state.stats.summary_retx_tiles_deferred.fetch_add(newly_deferred_from_summary, std::memory_order_relaxed);
        }

        if (candidates.empty())
        {
            return;
        }

        const size_t pressure_deferred = limit_repair_candidates_under_pressure_locked(state, total_tiles, candidates);
        if (pressure_deferred != 0)
        {
            state.stats.summary_retx_pressure_dropped.fetch_add(pressure_deferred, std::memory_order_relaxed);
        }

        if (large_summary_repair_batch_locked(state, total_tiles, candidates.size(), min_candidate_age_ns, now_ns, true))
        {
            return;
        }

        uint64_t newly_queued_from_summary     = 0;
        uint64_t summary_to_retx_local_sum_ns  = 0;
        uint64_t summary_to_retx_local_samples = 0;

        for (const SummaryRepairCandidate& candidate : candidates)
        {
            if (queue_retransmit_tile_locked(state, candidate.tile_id, candidate.generation, total_tiles))
            {
                if (candidate.pending_since_ns != 0 && now_ns >= candidate.pending_since_ns)
                {
                    summary_to_retx_local_sum_ns += now_ns - candidate.pending_since_ns;
                    summary_to_retx_local_samples++;
                }
                newly_queued_from_summary++;
            }
        }

        if (newly_queued_from_summary != 0)
        {
            state.stats.summary_retx_tiles_queued.fetch_add(newly_queued_from_summary, std::memory_order_relaxed);
            if (summary_to_retx_local_samples != 0)
            {
                state.stats.summary_to_retx_samples.fetch_add(summary_to_retx_local_samples, std::memory_order_relaxed);
                state.stats.summary_to_retx_sum_ns.fetch_add(summary_to_retx_local_sum_ns, std::memory_order_relaxed);
            }
        }
    }
}

void promote_deferred_summary_retransmits_locked(ClientState& state) {
    std::scoped_lock config_generation_retx_lock(state.config_mutex, state.generation_mutex, state.retx_mutex);

    const uint16_t total_tiles = state.config.total_tiles;
    if (total_tiles == 0 || state.received_generation.size() != total_tiles)
    {
        return;
    }

    ensure_retransmit_tracking_locked(state, total_tiles);
    if (state.retx_summary_due_queue.empty()) [[likely]]
    {
        return;
    }

    state.stats.summary_promote_passes.fetch_add(1, std::memory_order_relaxed);
    const uint64_t                      now_ns = wd_now_ns();
    std::vector<SummaryRepairCandidate> candidates;
    uint64_t                            min_candidate_age_ns = UINT64_MAX;
    uint64_t                            scanned              = 0;

    while (!state.retx_summary_due_queue.empty() && state.retx_summary_due_queue.next_ns() <= now_ns)
    {
        const uint16_t id         = state.retx_summary_due_queue.front();
        const uint64_t generation = state.retx_summary_pending_generation[id];
        state.retx_summary_due_queue.remove(id);
        scanned++;

        const uint64_t since_ns = state.retx_summary_pending_since_ns[id];
        if (since_ns == 0)
        {
            continue;
        }

        if (state.received_generation[id] >= generation)
        {
            client_clear_summary_hint_locked(state, id);
            state.stats.summary_retx_tiles_stale_dropped.fetch_add(1, std::memory_order_relaxed);
            continue;
        }

        const uint64_t retry_due_ns = repair_retry_ns_locked(state, id, generation);
        if (retry_due_ns > now_ns)
        {
            state.retx_summary_due_queue.schedule(id, retry_due_ns);
            continue;
        }

        const uint64_t candidate_age_ns = now_ns >= since_ns ? now_ns - since_ns : 0;
        min_candidate_age_ns            = std::min(min_candidate_age_ns, candidate_age_ns);
        candidates.push_back({id, generation, since_ns});
    }

    state.stats.summary_promote_scanned.fetch_add(scanned, std::memory_order_relaxed);
    if (candidates.empty())
    {
        return;
    }

    state.stats.summary_promote_candidates.fetch_add(candidates.size(), std::memory_order_relaxed);

    if (candidates.size() > WD_CLIENT_REPAIR_PRESSURE_MAX_QUEUE_TILES &&
        client_repair_pressure_high_locked(state, total_tiles, candidates.size()))
    {
        std::sort(candidates.begin(), candidates.end(), [](const SummaryRepairCandidate& a, const SummaryRepairCandidate& b) {
            if (a.pending_since_ns != b.pending_since_ns)
            {
                return a.pending_since_ns < b.pending_since_ns;
            }
            return a.tile_id < b.tile_id;
        });
        const size_t keep = WD_CLIENT_REPAIR_PRESSURE_MAX_QUEUE_TILES;
        for (size_t i = keep; i < candidates.size(); ++i)
        {
            state.retx_summary_due_queue.schedule(candidates[i].tile_id, now_ns + WD_NET_CLIENT_REPAIR_RETRY_MIN_NS);
        }
        state.stats.summary_retx_pressure_dropped.fetch_add(candidates.size() - keep, std::memory_order_relaxed);
        candidates.resize(keep);
    }

    if (large_summary_repair_batch_locked(state, total_tiles, candidates.size(), min_candidate_age_ns, now_ns, true))
    {
        const uint64_t retry_ns = std::max<uint64_t>(now_ns + WD_NET_CLIENT_REPAIR_RETRY_MIN_NS, state.summary_large_repair_not_before_ns);
        for (const SummaryRepairCandidate& candidate : candidates)
        {
            state.retx_summary_due_queue.schedule(candidate.tile_id, retry_ns);
        }
        return;
    }

    uint64_t newly_queued                  = 0;
    uint64_t summary_to_retx_local_sum_ns  = 0;
    uint64_t summary_to_retx_local_samples = 0;

    for (const SummaryRepairCandidate& candidate : candidates)
    {
        if (queue_retransmit_tile_locked(state, candidate.tile_id, candidate.generation, total_tiles))
        {
            if (now_ns >= candidate.pending_since_ns)
            {
                summary_to_retx_local_sum_ns += now_ns - candidate.pending_since_ns;
                summary_to_retx_local_samples++;
            }
            newly_queued++;
        }
    }

    if (newly_queued != 0)
    {
        state.stats.summary_retx_tiles_queued.fetch_add(newly_queued, std::memory_order_relaxed);
        if (summary_to_retx_local_samples != 0)
        {
            state.stats.summary_to_retx_samples.fetch_add(summary_to_retx_local_samples, std::memory_order_relaxed);
            state.stats.summary_to_retx_sum_ns.fetch_add(summary_to_retx_local_sum_ns, std::memory_order_relaxed);
        }
    }
}

bool selection_payload_to_string(const uint8_t* payload, uint32_t payload_size, uint8_t expected_session_id,
                                 uint64_t expected_connection_token, std::string& out) {
    wd_selection_text_view view{};
    if (!wd_selection_payload_decode(payload, payload_size, expected_session_id, expected_connection_token, &view))
    {
        return false;
    }

    out.assign(reinterpret_cast<const char*>(view.data), view.size);
    return true;
}

bool store_selection_text(ClientState& state, const uint8_t* payload, uint32_t payload_size, bool primary) {
    uint8_t  session_id       = 0;
    uint64_t connection_token = 0;
    {
        std::lock_guard<std::mutex> lock(state.config_mutex);
        session_id       = state.config.session_id;
        connection_token = state.config.connection_token;
    }

    std::string text;
    if (!selection_payload_to_string(payload, payload_size, session_id, connection_token, text) ||
        (primary && wd_selection_is_png(text.data(), text.size())))
    {
        return false;
    }

    {
        std::lock_guard<std::mutex> lock(state.selection_mutex);
        if (primary)
        {
            state.pending_primary_text       = std::move(text);
            state.pending_primary_text_valid = true;
        }
        else
        {
            state.pending_clipboard_text       = std::move(text);
            state.pending_clipboard_text_valid = true;
        }
    }
    state.render_wake.signal();
    return true;
}

void store_cursor_shape(ClientState& state, const uint8_t* payload, uint32_t payload_size) {
    if (!payload || payload_size != sizeof(wd_cursor_shape_payload))
    {
        return;
    }

    wd_cursor_shape_payload cursor{};
    std::memcpy(&cursor, payload, sizeof(cursor));

    uint8_t  session_id       = 0;
    uint64_t connection_token = 0;
    {
        std::lock_guard<std::mutex> lock(state.config_mutex);
        session_id       = state.config.session_id;
        connection_token = state.config.connection_token;
    }

    if (cursor.session_id == session_id && cursor.connection_token == connection_token && cursor.shape < WD_CURSOR_SHAPE_COUNT)
    {
        state.pending_cursor_shape.store(cursor.shape, std::memory_order_relaxed);
        state.pending_cursor_shape_dirty.store(true, std::memory_order_release);
        state.render_wake.signal();
    }
}

void discard_pending_video_frame(ClientState& state) {
    bool wake_render = false;
    {
        std::scoped_lock dirty_video_lock(state.dirty_rect_mutex, state.video_frame_mutex);
        wd_client_stream_ownership_end_video_stream(&state.stream_ownership);
        state.video_present_queue.clear();
        state.pending_video_frame_dirty.store(false, std::memory_order_release);
        if (state.pending_dirty_tiles.dirty_tile_count() != 0)
        {
            wake_render = true;
        }
    }
    if (wake_render)
    {
        state.render_wake.signal();
    }
}

void reset_video_decoder(ClientState& state, const char* reason,
                         enum wd_client_video_phase next_phase = WD_CLIENT_VIDEO_PHASE_AWAITING_KEYFRAME) {
    std::lock_guard<std::mutex> lock(state.session.video_decoder_mutex);
    client_video_decoder_reset(state.session.video_decoder);
    state.session.video_decoder_needs_keyframe = next_phase != WD_CLIENT_VIDEO_PHASE_VIDEO;
    state.session.video_phase                  = next_phase;
    state.stats.video_decoder_resets.fetch_add(1, std::memory_order_relaxed);
    if (reason)
    {
        WD_LOG_INFO("video decoder reset: reason=%s", reason);
    }
}

void store_server_config_update(ClientState& state, const uint8_t* payload, uint32_t payload_size) {
    if (!payload || payload_size != sizeof(wd_server_config_payload))
    {
        return;
    }

    wd_server_config_payload config{};
    std::memcpy(&config, payload, sizeof(config));

    ClientConfigValidationError config_error{};
    if (!client_normalize_and_validate_server_config(config, &config_error))
    {
        WD_LOG_ERROR("ignoring invalid server config update: reason=%s display=%ux%u tile=%ux%u grid=%ux%u total=%u udp=%u",
                     client_config_validation_error_name(config_error), config.width, config.height, config.tile_width, config.tile_height,
                     config.tiles_x, config.tiles_y, config.total_tiles, config.udp_payload_target);
        return;
    }

    if ((config.tile_transport == WD_TILE_TCP) != state.session.tcp_tiles)
    {
        WD_LOG_ERROR("ignoring transport change during session");
        return;
    }
    bool reset_video = false;
    {
        std::lock_guard<std::mutex> lock(state.config_mutex);
        const bool                  same_connection =
            state.config.session_id == config.session_id && state.config.connection_token == config.connection_token;
        uint64_t                        newest_config_epoch = same_connection ? state.config.config_epoch : 0;
        const wd_server_config_payload* newest_config       = same_connection ? &state.config : nullptr;
        if (state.pending_config_valid && state.pending_config.session_id == config.session_id &&
            state.pending_config.connection_token == config.connection_token && state.pending_config.config_epoch >= newest_config_epoch)
        {
            newest_config_epoch = state.pending_config.config_epoch;
            newest_config       = &state.pending_config;
        }
        if (config.config_epoch < newest_config_epoch)
        {
            WD_LOG_DEBUG("ignoring stale server config epoch=%llu newest=%llu", static_cast<unsigned long long>(config.config_epoch),
                         static_cast<unsigned long long>(newest_config_epoch));
            return;
        }
        if (config.config_epoch == newest_config_epoch && newest_config && std::memcmp(newest_config, &config, sizeof(config)) != 0)
        {
            WD_LOG_ERROR("rejecting conflicting server config epoch=%llu", static_cast<unsigned long long>(config.config_epoch));
            return;
        }
        if (newest_config &&
            (client_classify_server_config_change(*newest_config, config) & (ClientConfigChangeVideo | ClientConfigChangeAudio)) != 0)
        {
            WD_LOG_ERROR("server attempted unsupported mid-session media renegotiation epoch=%llu",
                         static_cast<unsigned long long>(config.config_epoch));
            state.session.running.store(false, std::memory_order_relaxed);
            return;
        }

        reset_video                = same_connection && (state.config.width != config.width || state.config.height != config.height ||
                                                         state.config.content_epoch != config.content_epoch);
        state.pending_config       = config;
        state.pending_config_valid = true;
    }

    apply_link_timers_from_config(state, config);
    state.render_wake.signal();
    if (reset_video)
    {
        reset_video_decoder(state, "server config update");
    }
}

bool video_payload_to_packet(ClientState& state, wd_buffer* owner, uint32_t payload_size, ClientVideoPacket& packet, bool& control_frame) {
    control_frame          = false;
    const uint8_t* payload = wd_buffer_const_data(owner);
    if (!owner || wd_buffer_size(owner) < payload_size || !payload || payload_size < sizeof(wd_video_frame_payload_header))
    {
        state.stats.video_invalid_frames_rx.fetch_add(1, std::memory_order_relaxed);
        return false;
    }

    std::memcpy(&packet.header, payload, sizeof(packet.header));

    struct wd_client_video_packet_expectation expected{};
    {
        std::lock_guard<std::mutex> lock(state.config_mutex);
        expected.session_id       = state.config.session_id;
        expected.connection_token = state.config.connection_token;
        expected.width            = state.config.width;
        expected.height           = state.config.height;
        expected.codec            = state.config.video_codecs;
    }

    const enum wd_client_video_packet_validation_result validation =
        wd_client_video_packet_validate(&packet.header, payload_size, &expected, &control_frame);
    if (control_frame)
    {
        state.stats.video_control_frames_rx.fetch_add(1, std::memory_order_relaxed);
    }
    if (validation != WD_CLIENT_VIDEO_PACKET_VALID)
    {
        state.stats.video_invalid_frames_rx.fetch_add(1, std::memory_order_relaxed);
        if (state.stream_config.performance_trace)
            wd_log_status("perf-video-reject: validation=%d epoch=%llu frame=%llu", (int)validation,
                          (unsigned long long)packet.header.content_epoch, (unsigned long long)packet.header.frame_id);
        if (validation == WD_CLIENT_VIDEO_PACKET_INVALID_GEOMETRY)
        {
            reset_video_decoder(state, "video frame geometry mismatch");
        }
        return false;
    }

    packet.data  = wd_video_frame_payload_data(payload, payload_size);
    packet.owner = owner;
    return true;
}

bool publish_decoded_video_frame(ClientState& state, ClientVideoDecoder* decoder, const ClientDecodedVideoFrame& frame) {
    if (!decoder || frame.format != ClientVideoPixelFormat::IYUV || frame.width == 0 || frame.height == 0)
    {
        return false;
    }

    uint16_t config_width  = 0;
    uint16_t config_height = 0;
    {
        std::lock_guard<std::mutex> lock(state.config_mutex);
        config_width  = state.config.width;
        config_height = state.config.height;
    }

    if (frame.width != config_width || frame.height != config_height)
    {
        return false;
    }

    {
        std::lock_guard<std::mutex> content_lock(state.remote_content_mutex);
        if (frame.content_epoch != state.remote_content_epoch || state.remote_content_owner != WD_CLIENT_CONTENT_OWNER_VIDEO)
        {
            return false;
        }
        std::scoped_lock dirty_generation_video_lock(state.dirty_rect_mutex, state.generation_mutex, state.video_frame_mutex);

        const struct wd_client_content_ownership_snapshot ownership = wd_client_stream_ownership_snapshot(&state.stream_ownership);
        if (ownership.owner != WD_CLIENT_CONTENT_OWNER_VIDEO)
        {
            return false;
        }

        bool                   dropped_newest = false;
        ClientVideoFrameBuffer decode_buffer  = state.video_present_queue.take_decode_buffer(dropped_newest);
        if (!client_video_decoder_swap_output_frame(decoder, decode_buffer))
        {
            state.video_present_queue.recycle(std::move(decode_buffer));
            return false;
        }
        if (!decode_buffer.valid() || decode_buffer.width != frame.width || decode_buffer.height != frame.height)
        {
            (void)client_video_decoder_swap_output_frame(decoder, decode_buffer);
            state.video_present_queue.recycle(std::move(decode_buffer));
            return false;
        }

        if (!state.video_present_queue.push_decoded(std::move(decode_buffer), frame.width, frame.height, frame.frame_id, frame.pts_usec,
                                                    ownership.epoch))
        {
            return false;
        }
        if (dropped_newest)
        {
            state.stats.video_queue_overflow_drops.fetch_add(1, std::memory_order_relaxed);
        }
        const uint64_t depth    = state.video_present_queue.size();
        uint64_t       observed = state.stats.video_queue_depth_max.load(std::memory_order_relaxed);
        while (depth > observed && !state.stats.video_queue_depth_max.compare_exchange_weak(observed, depth, std::memory_order_relaxed,
                                                                                            std::memory_order_relaxed))
        {
        }

        state.pending_dirty_tiles.clear();
        state.pending_dirty_rect_count.store(0, std::memory_order_release);
        std::fill(state.pending_present_generation.begin(), state.pending_present_generation.end(), 0);
        state.pending_video_frame_dirty.store(true, std::memory_order_release);
    }

    state.render_wake.signal();
    return true;
}

void handle_video_frame(ClientState& state, wd_buffer* owner, uint32_t payload_size) {
    DeferredVideoFeedback feedback{state};
    ClientVideoPacket     packet{};
    bool                  control_frame = false;
    if (!video_payload_to_packet(state, owner, payload_size, packet, control_frame))
    {
        return;
    }

    const enum wd_client_content_owner content_owner =
        (packet.header.flags & WD_VIDEO_FRAME_END_OF_STREAM) != 0 ? WD_CLIENT_CONTENT_OWNER_TILES : WD_CLIENT_CONTENT_OWNER_VIDEO;
    const ClientContentEpochDecision content_decision = client_accept_content_epoch(state, packet.header.content_epoch, content_owner);
    if (content_decision == ClientContentEpochDecision::Stale)
    {
        if (state.stream_config.performance_trace)
            wd_log_status("perf-video-reject: stale_epoch=%llu frame=%llu", (unsigned long long)packet.header.content_epoch,
                          (unsigned long long)packet.header.frame_id);
        state.stats.video_stale_frames_dropped.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    const bool                                 resize        = (packet.header.flags & WD_VIDEO_FRAME_RESIZE) != 0;
    const bool                                 end_of_stream = (packet.header.flags & WD_VIDEO_FRAME_END_OF_STREAM) != 0;
    const bool                                 keyframe      = (packet.header.flags & WD_VIDEO_FRAME_KEYFRAME) != 0;
    struct wd_client_video_transition_decision transition{};
    bool                                       expect_fresh_keyframe = false;
    {
        std::lock_guard<std::mutex> lock(state.session.video_decoder_mutex);
        expect_fresh_keyframe = state.session.video_decoder_needs_keyframe || state.session.video_phase != WD_CLIENT_VIDEO_PHASE_VIDEO;
        transition            = wd_client_video_transition_decide(state.session.video_phase,
                                                                  content_decision == ClientContentEpochDecision::Advanced &&
                                                                      content_owner == WD_CLIENT_CONTENT_OWNER_VIDEO,
                                                                  end_of_stream, resize, keyframe, packet.header.data_size != 0);
        expect_fresh_keyframe = expect_fresh_keyframe || transition.reset_decoder;
        if (transition.reset_decoder)
        {
            client_video_decoder_reset(state.session.video_decoder);
            state.stats.video_decoder_resets.fetch_add(1, std::memory_order_relaxed);
            WD_LOG_INFO("video decoder reset: reason=%s", resize          ? "video resize"
                                                          : end_of_stream ? "video end-of-stream"
                                                                          : "video content epoch advanced");
        }
        state.session.video_phase                  = transition.next_phase;
        state.session.video_decoder_needs_keyframe = state.session.video_phase != WD_CLIENT_VIDEO_PHASE_VIDEO;
    }

    if (end_of_stream)
    {
        state.session.video_unavailable.store(true, std::memory_order_release);
    }
    if (!transition.accept_payload)
    {
        if (packet.header.data_size != 0 && !keyframe)
        {
            state.stats.video_need_keyframe_drops.fetch_add(1, std::memory_order_relaxed);
        }
        return;
    }

    state.stats.video_data_frames_rx.fetch_add(1, std::memory_order_relaxed);

    const uint64_t last_presented = state.stats.video_last_frame_id_presented.load(std::memory_order_relaxed);
    if (last_presented != 0 && packet.header.frame_id <= last_presented)
    {
        /* A new keyframe with an equal OR lower ID may restart the encoder
         * sequence. The server can send two distinct frame-1 keyframes on
         * initial video entry; frame 2 references the second one. */
        if ((packet.header.flags & WD_VIDEO_FRAME_KEYFRAME) != 0 && packet.header.frame_id <= last_presented)
        {
            reset_video_decoder(state, "video frame id restart");
        }
        else
        {
            state.stats.video_stale_frames_dropped.fetch_add(1, std::memory_order_relaxed);
            return;
        }
    }

    state.stats.video_last_frame_id_rx.store(packet.header.frame_id, std::memory_order_relaxed);

    {
        std::lock_guard<std::mutex> lock(state.session.video_decoder_mutex);
        const auto                  reset_decoder_locked = [&state](const char* reason) {
            client_video_decoder_reset(state.session.video_decoder);
            state.stats.video_decoder_resets.fetch_add(1, std::memory_order_relaxed);
            state.session.video_decoder_needs_keyframe = true;
            state.session.video_phase                  = WD_CLIENT_VIDEO_PHASE_AWAITING_KEYFRAME;
            WD_LOG_INFO("video decoder reset: reason=%s", reason);
        };
        if (state.session.video_decoder_needs_keyframe && (packet.header.flags & WD_VIDEO_FRAME_KEYFRAME) == 0)
        {
            state.stats.video_need_keyframe_drops.fetch_add(1, std::memory_order_relaxed);
            return;
        }

        if (expect_fresh_keyframe && keyframe)
        {
            const auto validation = wd_client_video_keyframe_validate(packet.header.codec, packet.data, packet.header.data_size);
            if (validation != WD_CLIENT_VIDEO_KEYFRAME_VALID)
            {
                state.stats.video_invalid_frames_rx.fetch_add(1, std::memory_order_relaxed);
                feedback.flags = WD_VIDEO_FEEDBACK_NEEDS_KEYFRAME;
                WD_LOG_WARN("rejecting video recovery keyframe: frame=%llu codec=%s bytes=%u reason=%s",
                            (unsigned long long)packet.header.frame_id, video_codec_name(packet.header.codec), packet.header.data_size,
                            wd_client_video_keyframe_result_name(validation));
                reset_decoder_locked("invalid video recovery keyframe");
                return;
            }
        }

        ClientVideoDecoderConfig config{};
        config.session_id       = packet.header.session_id;
        config.connection_token = packet.header.connection_token;
        config.content_epoch    = packet.header.content_epoch;
        config.width            = packet.header.width;
        config.height           = packet.header.height;
        config.coded_width      = packet.header.coded_width != 0 ? packet.header.coded_width : packet.header.width;
        config.coded_height     = packet.header.coded_height != 0 ? packet.header.coded_height : packet.header.height;
        config.target_fps       = state.stream_config.requested_session_fps;
        config.codec            = packet.header.codec;
        config.decode_mode      = state.stream_config.video_decoder_mode;
        ClientVideoOutputCapabilities output_capabilities{};
        output_capabilities.drm_prime_import = state.video_gpu_present_supported.load(std::memory_order_acquire);
        config.prefer_gpu_output             = client_video_output_storage(true, output_capabilities) == ClientVideoOutputStorage::DrmPrime;

        const bool configured = client_video_decoder_configure(state.session.video_decoder, config);
        if (!configured)
        {
            state.session.video_decoder_needs_keyframe = true;
            state.session.video_phase                  = WD_CLIENT_VIDEO_PHASE_AWAITING_KEYFRAME;
            state.stats.video_decode_failed.fetch_add(1, std::memory_order_relaxed);
            feedback.flags = WD_VIDEO_FEEDBACK_NEEDS_KEYFRAME | WD_VIDEO_FEEDBACK_DECODE_FAILURE;
            WD_LOG_WARN("video decoder configure failed: frame=%llu action=request-keyframe", (unsigned long long)packet.header.frame_id);
            return;
        }

        ClientDecodedVideoFrame frame{};
        const uint64_t          decode_start_ns   = wd_now_ns();
        bool                    decoded           = client_video_decoder_decode(state.session.video_decoder, packet, &frame);
        const uint64_t          decode_elapsed_ns = wd_now_ns() - decode_start_ns;
        state.stats.video_decode_sum_ns.fetch_add(decode_elapsed_ns, std::memory_order_relaxed);
        state.stats.video_decode_samples.fetch_add(1, std::memory_order_relaxed);

        if (!decoded && client_video_decoder_hwdecode_failed_auto(state.session.video_decoder))
        {
            /* Auto hardware decode is best-effort. If the VAAPI backend fails
             * while decoding the access unit that unlocks the stream, rebuild
             * the decoder immediately as software and retry that same keyframe
             * instead of waiting for a later periodic keyframe. */
            client_video_decoder_reset(state.session.video_decoder);
            if ((packet.header.flags & WD_VIDEO_FRAME_KEYFRAME) != 0 && client_video_decoder_configure(state.session.video_decoder, config))
            {
                frame                           = ClientDecodedVideoFrame{};
                const uint64_t retry_start_ns   = wd_now_ns();
                decoded                         = client_video_decoder_decode(state.session.video_decoder, packet, &frame);
                const uint64_t retry_elapsed_ns = wd_now_ns() - retry_start_ns;
                state.stats.video_decode_sum_ns.fetch_add(retry_elapsed_ns, std::memory_order_relaxed);
                state.stats.video_decode_samples.fetch_add(1, std::memory_order_relaxed);
            }
        }

        if (!decoded)
        {
            state.stats.video_decode_failed.fetch_add(1, std::memory_order_relaxed);
            feedback.flags = WD_VIDEO_FEEDBACK_NEEDS_KEYFRAME | WD_VIDEO_FEEDBACK_DECODE_FAILURE;
            WD_LOG_WARN("video decode failed: frame=%llu keyframe=%s action=reset-and-request-keyframe",
                        (unsigned long long)packet.header.frame_id, keyframe ? "yes" : "no");
            reset_decoder_locked("video decode failed");
            return;
        }
        bool published_frame = false;
        for (;;)
        {
            if (frame.format != ClientVideoPixelFormat::None)
            {
                state.stats.video_frames_decoded.fetch_add(1, std::memory_order_relaxed);
                state.stats.video_last_frame_id_decoded.store(frame.frame_id, std::memory_order_relaxed);
                if (!publish_decoded_video_frame(state, state.session.video_decoder, frame))
                {
                    state.stats.video_publish_failed.fetch_add(1, std::memory_order_relaxed);
                    feedback.flags = WD_VIDEO_FEEDBACK_NEEDS_KEYFRAME | WD_VIDEO_FEEDBACK_PUBLISH_FAILURE;
                    WD_LOG_WARN("decoded video publish failed: frame=%llu action=reset-and-request-keyframe",
                                (unsigned long long)frame.frame_id);
                    reset_decoder_locked("decoded frame publish failed");
                    return;
                }
                published_frame = true;
            }

            frame = ClientDecodedVideoFrame{};
            if (!client_video_decoder_take_frame(state.session.video_decoder, &frame))
            {
                break;
            }
        }

        if (!published_frame)
        {
            return;
        }

        state.session.video_decoder_needs_keyframe = false;
        state.session.video_phase                  = WD_CLIENT_VIDEO_PHASE_VIDEO;
    }

    /* Actual video presentation is recorded by the SDL render thread after
     * SDL_RenderPresent succeeds. Publishing only makes the decoded frame
     * available for upload. */
}

bool process_audio_message(ClientState& state, uint16_t message_type, const uint8_t* payload, uint32_t payload_size,
                           uint64_t queue_age_ns) {
    state.stats.audio_messages_rx.fetch_add(1, std::memory_order_relaxed);
    state.stats.audio_bytes_rx.fetch_add(payload_size, std::memory_order_relaxed);

    bool ok = true;
    if (message_type == WD_MSG_AUDIO_CONFIG && payload_size == sizeof(wd_audio_config_payload))
    {
        wd_audio_config_payload config{};
        std::memcpy(&config, payload, sizeof(config));
        uint8_t  session_id        = 0;
        uint64_t connection_token  = 0;
        uint64_t media_clock_id    = 0;
        uint16_t target_latency_ms = 0;
        {
            std::lock_guard<std::mutex> lock(state.config_mutex);
            session_id        = state.config.session_id;
            connection_token  = state.config.connection_token;
            media_clock_id    = state.media_clock_id;
            target_latency_ms = state.audio_target_latency_ms;
        }
        ok = config.session_id == session_id && config.connection_token == connection_token && config.media_clock_id == media_clock_id &&
             client_audio_playback_configure(state.session.audio_playback, config, target_latency_ms);
    }
    else if (message_type == WD_MSG_AUDIO_PACKET)
    {
        state.stats.audio_packets_rx.fetch_add(1, std::memory_order_relaxed);
        const uint64_t before_discontinuities = client_audio_playback_discontinuities(state.session.audio_playback);
        const uint64_t before_late_drops      = client_audio_playback_late_drops(state.session.audio_playback);
        const uint64_t before_underflows      = client_audio_playback_underflows(state.session.audio_playback);
        ok                                    = client_audio_playback_handle_packet(state.session.audio_playback, payload, payload_size, queue_age_ns);
        const uint64_t after_discontinuities  = client_audio_playback_discontinuities(state.session.audio_playback);
        const uint64_t after_late_drops       = client_audio_playback_late_drops(state.session.audio_playback);
        const uint64_t after_underflows       = client_audio_playback_underflows(state.session.audio_playback);
        if (after_discontinuities > before_discontinuities)
        {
            state.stats.audio_discontinuities.fetch_add(after_discontinuities - before_discontinuities, std::memory_order_relaxed);
        }
        if (after_late_drops > before_late_drops)
        {
            state.stats.audio_late_drops.fetch_add(after_late_drops - before_late_drops, std::memory_order_relaxed);
        }
        if (after_underflows > before_underflows)
        {
            state.stats.audio_underflows.fetch_add(after_underflows - before_underflows, std::memory_order_relaxed);
        }
    }
    else
    {
        ok = false;
    }

    if (!ok)
    {
        state.stats.audio_decode_failed.fetch_add(1, std::memory_order_relaxed);
        WD_LOG_WARN("invalid audio channel message type=%u size=%u", message_type, payload_size);
    }
    return ok;
}

void release_media_packet(ClientMediaPacket& packet) {
    wd_buffer_release(packet.buffer);
    packet = ClientMediaPacket{};
}

void clear_media_queue(std::deque<ClientMediaPacket>& queue) {
    while (!queue.empty())
    {
        ClientMediaPacket packet = queue.front();
        queue.pop_front();
        release_media_packet(packet);
    }
}

uint16_t video_packet_flags(const wd_tcp_message& message) {
    if (message.payload_size < sizeof(wd_video_frame_payload_header))
    {
        return 0;
    }
    wd_video_frame_payload_header header{};
    std::memcpy(&header, message.payload, sizeof(header));
    return header.flags;
}

bool enqueue_video_message(ClientState& state, wd_tcp_message& message) {
    std::lock_guard<std::mutex> lock(state.session.media_queue_mutex);
    if (!state.session.media_workers_running.load(std::memory_order_acquire))
    {
        return false;
    }

    const uint16_t flags    = video_packet_flags(message);
    const bool     keyframe = (flags & WD_VIDEO_FRAME_KEYFRAME) != 0;
    const bool     control  = (flags & (WD_VIDEO_FRAME_END_OF_STREAM | WD_VIDEO_FRAME_RESIZE)) != 0;
    const uint16_t depth    = static_cast<uint16_t>(std::min<size_t>(state.session.video_decode_queue.size(), UINT16_MAX));

    if (state.session.video_decode_wait_keyframe && keyframe && !control)
    {
        /* Do not clear a recovering queue or stop waiting merely because an
         * unusable packet claims to be a keyframe. The decoder is freshly
         * reset and has no VPS/SPS/PPS (or H.264 SPS/PPS) to fall back on. */
        wd_video_frame_payload_header header{};
        auto                          validation = WD_CLIENT_VIDEO_KEYFRAME_INVALID_BITSTREAM;
        if (message.payload && message.payload_size >= sizeof(header))
        {
            std::memcpy(&header, message.payload, sizeof(header));
            if (wd_video_frame_payload_size_is_valid(&header, message.payload_size))
            {
                validation = wd_client_video_keyframe_validate(header.codec, message.payload + sizeof(header), header.data_size);
            }
        }
        if (validation != WD_CLIENT_VIDEO_KEYFRAME_VALID)
        {
            state.stats.video_invalid_frames_rx.fetch_add(1, std::memory_order_relaxed);
            state.stats.video_decode_queue_drops.fetch_add(1, std::memory_order_relaxed);
            WD_LOG_WARN("dropping invalid queued video recovery keyframe: bytes=%u reason=%s", message.payload_size,
                        wd_client_video_keyframe_result_name(validation));
            (void)client_send_video_feedback(state, WD_VIDEO_FEEDBACK_NEEDS_KEYFRAME, depth,
                                             static_cast<uint16_t>(CLIENT_VIDEO_DECODE_QUEUE_CAPACITY));
            return true;
        }
    }
    const struct wd_client_video_decode_queue_plan plan = wd_client_video_decode_queue_plan_compute(
        depth, static_cast<uint32_t>(CLIENT_VIDEO_DECODE_QUEUE_CAPACITY), state.session.video_decode_wait_keyframe, keyframe, control);

    /* Snapshot the oldest packet BEFORE plan.clear_queue releases its buffer.
     * The previous trace examined the already-empty queue and always logged
     * oldest=0/oldest_wait_ms=0, hiding the real backlog. */
    wd_video_frame_payload_header overflow_oldest{};
    double                        overflow_oldest_wait_ms = 0.0;
    if (plan.action == WD_CLIENT_VIDEO_DECODE_QUEUE_RECOVER_OVERFLOW && !state.session.video_decode_queue.empty())
    {
        const ClientMediaPacket& first         = state.session.video_decode_queue.front();
        const uint8_t*           first_payload = wd_buffer_const_data(first.buffer);
        if (first_payload && first.payload_size >= sizeof(overflow_oldest))
        {
            std::memcpy(&overflow_oldest, first_payload, sizeof(overflow_oldest));
        }
        const uint64_t now_ns = wd_now_ns();
        if (first.queued_ns != 0 && now_ns >= first.queued_ns)
        {
            overflow_oldest_wait_ms = (double)(now_ns - first.queued_ns) / 1000000.0;
        }
    }

    if (plan.clear_queue)
    {
        clear_media_queue(state.session.video_decode_queue);
        state.stats.video_decode_queue_depth.store(0, std::memory_order_relaxed);
    }
    state.session.video_decode_wait_keyframe = plan.wait_for_keyframe;

    if (plan.action == WD_CLIENT_VIDEO_DECODE_QUEUE_DROP_UNTIL_KEYFRAME)
    {
        state.stats.video_decode_queue_drops.fetch_add(1, std::memory_order_relaxed);
        return true;
    }
    if (plan.action == WD_CLIENT_VIDEO_DECODE_QUEUE_RECOVER_OVERFLOW)
    {
        state.stats.video_decode_queue_drops.fetch_add(1, std::memory_order_relaxed);
        wd_video_frame_payload_header incoming{};
        if (message.payload && message.payload_size >= sizeof(incoming))
        {
            std::memcpy(&incoming, message.payload, sizeof(incoming));
        }
        WD_LOG_WARN("video decode queue overflow: epoch=%llu incoming=%llu oldest=%llu depth=%u capacity=%u oldest_wait_ms=%.2f "
                    "action=flush-and-request-keyframe",
                    (unsigned long long)incoming.content_epoch, (unsigned long long)incoming.frame_id,
                    (unsigned long long)overflow_oldest.frame_id, depth, static_cast<unsigned>(CLIENT_VIDEO_DECODE_QUEUE_CAPACITY),
                    overflow_oldest_wait_ms);
        (void)client_send_video_feedback(state, WD_VIDEO_FEEDBACK_NEEDS_KEYFRAME | WD_VIDEO_FEEDBACK_DECODE_OVERLOAD, depth,
                                         static_cast<uint16_t>(CLIENT_VIDEO_DECODE_QUEUE_CAPACITY));
        return true;
    }

    const uint32_t payload_size = message.payload_size;
    wd_buffer*     buffer       = wd_tcp_message_take_buffer(&message);
    if (!buffer)
    {
        return false;
    }
    state.session.video_decode_queue.push_back(
        ClientMediaPacket{message.message_type, buffer, payload_size, plan.reset_decoder_before, wd_now_ns()});
    const uint32_t decode_depth = static_cast<uint32_t>(state.session.video_decode_queue.size());
    state.stats.video_decode_queue_depth.store(decode_depth, std::memory_order_relaxed);
    uint32_t decode_max = state.stats.video_decode_queue_depth_max.load(std::memory_order_relaxed);
    while (decode_depth > decode_max && !state.stats.video_decode_queue_depth_max.compare_exchange_weak(
                                            decode_max, decode_depth, std::memory_order_relaxed, std::memory_order_relaxed))
    {
    }
    state.session.video_decode_ready.notify_one();
    return true;
}

bool enqueue_audio_message(ClientState& state, wd_tcp_message& message) {
    const uint64_t queued_ns = wd_now_ns();
    std::lock_guard<std::mutex> lock(state.session.media_queue_mutex);
    if (!state.session.media_workers_running.load(std::memory_order_acquire))
    {
        return false;
    }

    if (message.message_type == WD_MSG_AUDIO_CONFIG)
    {
        clear_media_queue(state.session.audio_decode_queue);
    }
    else if (state.session.audio_decode_queue.size() >= CLIENT_AUDIO_DECODE_QUEUE_CAPACITY)
    {
        state.stats.audio_decode_queue_drops.fetch_add(1, std::memory_order_relaxed);
        return true;
    }

    const uint32_t payload_size = message.payload_size;
    wd_buffer*     buffer       = wd_tcp_message_take_buffer(&message);
    if (!buffer)
    {
        return false;
    }
    state.session.audio_decode_queue.push_back(ClientMediaPacket{message.message_type, buffer, payload_size, false, queued_ns});
    state.session.audio_decode_ready.notify_one();
    return true;
}

bool handle_video_tcp_message(ClientState& state, wd_tcp_message& message) {
    if (message.message_type != WD_MSG_VIDEO_FRAME)
    {
        return false;
    }

    state.stats.video_messages_rx.fetch_add(1, std::memory_order_relaxed);
    state.stats.video_frames_rx.fetch_add(1, std::memory_order_relaxed);
    state.stats.video_bytes_rx.fetch_add(message.payload_size, std::memory_order_relaxed);
    return enqueue_video_message(state, message);
}

bool handle_audio_tcp_message(ClientState& state, wd_tcp_message& message) {
    if (message.message_type != WD_MSG_AUDIO_CONFIG && message.message_type != WD_MSG_AUDIO_PACKET)
    {
        return false;
    }
    return enqueue_audio_message(state, message);
}

bool handle_selection_tcp_message(ClientState& state, wd_tcp_message& message) {
    if (message.message_type == WD_MSG_FILE)
    {
        if (!client_file_step(state, message.payload, message.payload_size))
            WD_LOG_WARN("File transfer paused. Reconnect to resume.");
        return true;
    }
    if (message.message_type != WD_MSG_CLIPBOARD_SET && message.message_type != WD_MSG_PRIMARY_SET)
    {
        return false;
    }

    return store_selection_text(state, message.payload, message.payload_size, message.message_type == WD_MSG_PRIMARY_SET);
}

enum class ClientTcpDrainResult : uint8_t {
    Healthy,
    PeerClosed,
    Failed,
};

const char* client_tcp_drain_result_name(ClientTcpDrainResult result) {
    switch (result)
    {
    case ClientTcpDrainResult::Healthy:
        return "healthy";
    case ClientTcpDrainResult::PeerClosed:
        return "peer-closed";
    case ClientTcpDrainResult::Failed:
        return "failed";
    }
    return "unknown";
}

using ClientTcpMessageHandler = bool (*)(ClientState&, wd_tcp_message&);

void format_tcp_endpoint_for_failure(int fd, bool peer, char* buffer, size_t buffer_size) {
    if (!buffer || buffer_size == 0)
    {
        return;
    }
    std::snprintf(buffer, buffer_size, "unavailable");
    if (fd < 0)
    {
        std::snprintf(buffer, buffer_size, "closed");
        return;
    }

    wd_endpoint address{};
    socklen_t   address_size = sizeof(address);
    const int   rc           = peer ? ::getpeername(fd, reinterpret_cast<sockaddr*>(&address), &address_size)
                                    : ::getsockname(fd, reinterpret_cast<sockaddr*>(&address), &address_size);
    if (rc != 0 || !wd_endpoint_len(&address))
    {
        return;
    }

    char ip[INET6_ADDRSTRLEN]{};
    if (::wd_endpoint_ip(&address, ip, sizeof(ip)))
    {
        std::snprintf(buffer, buffer_size, address.sin_family == AF_INET6 ? "[%s]:%u" : "%s:%u", ip,
                      static_cast<unsigned>(ntohs(address.sin_port)));
    }
}

void log_tcp_reader_failure(const char* channel_name, int fd, wd_tcp_reader_status status, const wd_tcp_reader& reader) {
    wd_tcp_reader_failure failure{};
    wd_tcp_reader_get_failure(&reader, &failure);

    int       socket_error      = 0;
    socklen_t socket_error_size = sizeof(socket_error);
    if (fd < 0 || ::getsockopt(fd, SOL_SOCKET, SO_ERROR, &socket_error, &socket_error_size) != 0)
    {
        socket_error = 0;
    }

    char local[64]{};
    char remote[64]{};
    format_tcp_endpoint_for_failure(fd, false, local, sizeof(local));
    format_tcp_endpoint_for_failure(fd, true, remote, sizeof(remote));

    WD_LOG_WARN("%s TCP receive failed status=%s(%u) stage=%s errno=%d(%s) so_error=%d(%s) fd=%d local=%s remote=%s "
                "header=%zu/%u payload=%u/%u message=%s(%u)",
                channel_name ? channel_name : "unknown", wd_tcp_reader_status_name(status), static_cast<unsigned>(status),
                wd_tcp_reader_failure_stage_name(failure.stage), failure.sys_errno,
                failure.sys_errno ? std::strerror(failure.sys_errno) : "none", socket_error,
                socket_error ? std::strerror(socket_error) : "none", fd, local, remote, failure.header_received,
                static_cast<unsigned>(WD_TCP_HEADER_WIRE_SIZE), failure.payload_received, failure.payload_size,
                failure.header_decoded ? wd_protocol_message_name(failure.message_type) : "undecoded", failure.message_type);
}

const char* protocol_channel_name(wd_protocol_channel channel) {
    switch (channel)
    {
    case WD_PROTOCOL_CHANNEL_CONTROL:
        return "control";
    case WD_PROTOCOL_CHANNEL_INPUT:
        return "input";
    case WD_PROTOCOL_CHANNEL_SELECTION:
        return "selection";
    case WD_PROTOCOL_CHANNEL_VIDEO:
        return "video";
    case WD_PROTOCOL_CHANNEL_AUDIO:
        return "audio";
    default:
        return "unknown";
    }
}

ClientTcpDrainResult drain_tcp_channel(ClientState& state, int fd, wd_tcp_reader& reader, wd_protocol_channel channel,
                                       ClientTcpMessageHandler handler, uint32_t max_messages) {
    for (uint32_t processed = 0; processed < max_messages; ++processed)
    {
        wd_tcp_message             message{};
        const wd_tcp_reader_status status =
            wd_tcp_reader_receive(&reader, fd, wd_now_ns(), WD_TCP_FRAME_IDLE_TIMEOUT_NS, WD_TCP_FRAME_MAX_LIFETIME_NS, &message);
        if (status == WD_TCP_READER_NEED_MORE)
        {
            return ClientTcpDrainResult::Healthy;
        }
        if (status == WD_TCP_READER_PEER_CLOSED)
        {
            log_tcp_reader_failure(protocol_channel_name(channel), fd, status, reader);
            return ClientTcpDrainResult::PeerClosed;
        }
        if (status != WD_TCP_READER_MESSAGE)
        {
            log_tcp_reader_failure(protocol_channel_name(channel), fd, status, reader);
            return ClientTcpDrainResult::Failed;
        }

        const bool allowed = wd_protocol_message_allowed(message.message_type, channel, WD_PROTOCOL_PHASE_ESTABLISHED,
                                                         WD_PROTOCOL_SERVER_TO_CLIENT, message.payload_size);
        const bool handled = allowed && handler(state, message);
        if (!allowed)
        {
            WD_LOG_WARN("rejected channel=%u message=%s(%u) size=%u", static_cast<unsigned>(channel),
                        wd_protocol_message_name(message.message_type), message.message_type, message.payload_size);
        }
        wd_tcp_message_release(&message);
        if (!handled)
        {
            return ClientTcpDrainResult::Failed;
        }
    }
    return ClientTcpDrainResult::Healthy;
}

void clear_video_decode_queue(ClientState& state);
void clear_audio_decode_queue(ClientState& state);

void request_selection_transport_recovery_locked(ClientState& state) {
    if (state.session.secure)
    {
        state.session.selection_tcp_connected.store(false, std::memory_order_release);
        (void)wd_eventfd_signal(state.session.secure_wake_fd);
        return;
    }
    const int fd = state.session.transport.selection_fd;
    if (fd >= 0)
    {
        state.session.selection_tcp_connected.store(false, std::memory_order_release);
        (void)::shutdown(fd, SHUT_RDWR);
    }
}

void retire_selection_transport(ClientState& state, int failed_fd) {
    {
        std::scoped_lock lock(state.session.selection_tcp_mutex, state.session.async_tcp_stats_mutex);
        if (failed_fd < 0 || state.session.transport.selection_fd != failed_fd)
        {
            return;
        }

        state.session.selection_tcp_connected.store(false, std::memory_order_release);
        (void)::shutdown(failed_fd, SHUT_RDWR);
        destroy_client_tcp_sender(state.session.selection_tcp_sender);
        ::close(failed_fd);
        state.session.transport.selection_fd = -1;
        state.session.selection_tcp_seen     = ClientAsyncTcpStatsSeen{};
    }

    /* Selection messages buffered from the retired socket belong to the old
     * transport epoch. Do not apply them after a replacement channel has
     * already started resynchronizing state. */
    std::lock_guard<std::mutex> selection_lock(state.selection_mutex);
    state.pending_clipboard_text.clear();
    state.pending_clipboard_text_valid = false;
    state.pending_primary_text.clear();
    state.pending_primary_text_valid = false;
}

bool reconnect_selection_transport(ClientState& state) {
    int                   replacement_fd     = -1;
    ClientAsyncTcpSender* replacement_sender = nullptr;
    if (!create_selection_tcp_transport(state, &replacement_fd, &replacement_sender))
    {
        return false;
    }

    bool published = false;
    {
        std::scoped_lock lock(state.session.selection_tcp_mutex, state.session.async_tcp_stats_mutex);
        if (state.session.running.load(std::memory_order_acquire) && state.session.transport.selection_fd < 0 &&
            !state.session.selection_tcp_sender)
        {
            state.session.transport.selection_fd = replacement_fd;
            state.session.selection_tcp_sender   = replacement_sender;
            state.session.selection_tcp_seen     = ClientAsyncTcpStatsSeen{};
            state.session.selection_tcp_connected.store(true, std::memory_order_release);
            published = true;
        }
    }

    if (!published)
    {
        destroy_client_tcp_sender(replacement_sender);
        ::close(replacement_fd);
        return false;
    }

    WD_LOG_INFO("selection TCP replacement channel established fd=%d", replacement_fd);
    if (!resynchronize_selection_transport(state))
    {
        WD_LOG_WARN("selection TCP replacement could not complete clipboard resynchronization");
    }
    return true;
}

void close_video_receive_channel(ClientState& state, int fd) {
    clear_video_decode_queue(state);
    reset_video_decoder(state, "video TCP channel closed", WD_CLIENT_VIDEO_PHASE_TILES);
    discard_pending_video_frame(state);
    {
        std::lock_guard<std::mutex> lock(state.session.video_tcp_mutex);
        state.session.video_tcp_connected.store(false, std::memory_order_release);
        state.session.video_unavailable.store(true, std::memory_order_release);
        if (state.session.transport.video_fd == fd)
        {
            state.session.transport.video_fd = -1;
        }
    }
    if (fd >= 0)
    {
        ::close(fd);
    }
    WD_LOG_INFO("video TCP channel closed");
}

void close_audio_receive_channel(ClientState& state, int fd) {
    clear_audio_decode_queue(state);
    client_audio_playback_reset(state.session.audio_playback);
    {
        std::lock_guard<std::mutex> lock(state.session.audio_tcp_mutex);
        state.session.audio_tcp_connected.store(false, std::memory_order_release);
        if (state.session.transport.audio_fd == fd)
        {
            state.session.transport.audio_fd = -1;
        }
    }
    if (fd >= 0)
    {
        ::close(fd);
    }
    WD_LOG_INFO("audio TCP channel closed");
}

void include_reader_deadline(const wd_tcp_reader& reader, uint64_t& deadline_ns) {
    if (!wd_tcp_reader_has_partial_frame(&reader))
    {
        return;
    }
    const uint64_t reader_deadline = wd_tcp_reader_deadline_ns(&reader);
    if (reader_deadline != 0 && reader_deadline < deadline_ns)
    {
        deadline_ns = reader_deadline;
    }
}

int poll_timeout_ms(uint64_t now_ns, uint64_t deadline_ns) {
    if (deadline_ns <= now_ns)
    {
        return 0;
    }
    const uint64_t delta_ns = deadline_ns - now_ns;
    const uint64_t delta_ms = (delta_ns + WD_NSEC_PER_MSEC - 1u) / WD_NSEC_PER_MSEC;
    return delta_ms > static_cast<uint64_t>(INT_MAX) ? INT_MAX : static_cast<int>(delta_ms);
}

bool pop_media_packet(ClientState& state, std::deque<ClientMediaPacket>& queue, std::condition_variable& ready, ClientMediaPacket& out) {
    std::unique_lock<std::mutex> lock(state.session.media_queue_mutex);
    ready.wait(lock, [&state, &queue]() { return !state.session.media_workers_running.load(std::memory_order_acquire) || !queue.empty(); });
    if (!state.session.media_workers_running.load(std::memory_order_acquire))
    {
        return false;
    }
    out = queue.front();
    queue.pop_front();
    if (&queue == &state.session.video_decode_queue)
    {
        state.stats.video_decode_queue_depth.store(static_cast<uint32_t>(queue.size()), std::memory_order_relaxed);
    }
    return true;
}

void client_video_decode_worker_main(ClientState* state) {
    if (!state)
    {
        return;
    }

    ClientMediaPacket packet{};
    while (pop_media_packet(*state, state->session.video_decode_queue, state->session.video_decode_ready, packet))
    {
        if (packet.reset_video_decoder_before)
        {
            reset_video_decoder(*state, "video recovery keyframe");
        }
        handle_video_frame(*state, packet.buffer, packet.payload_size);
        release_media_packet(packet);
    }
}

void client_audio_decode_worker_main(ClientState* state) {
    if (!state)
    {
        return;
    }

    ClientMediaPacket packet{};
    while (pop_media_packet(*state, state->session.audio_decode_queue, state->session.audio_decode_ready, packet))
    {
        const uint64_t queue_age_ns = wd_media_delta_ns(wd_now_ns(), packet.queued_ns);
        const bool ok = process_audio_message(*state, packet.message_type, wd_buffer_const_data(packet.buffer), packet.payload_size,
                                              queue_age_ns);
        release_media_packet(packet);
        if (!ok)
        {
            std::lock_guard<std::mutex> lock(state->session.audio_tcp_mutex);
            if (state->session.secure)
            {
                state->session.audio_tcp_connected.store(false, std::memory_order_release);
                (void)wd_eventfd_signal(state->session.secure_wake_fd);
            }
            else if (state->session.transport.audio_fd >= 0)
            {
                (void)::shutdown(state->session.transport.audio_fd, SHUT_RDWR);
            }
        }
    }
}

void request_client_media_workers_stop(ClientState& state) {
    {
        std::lock_guard<std::mutex> lock(state.session.media_queue_mutex);
        state.session.media_workers_running.store(false, std::memory_order_release);
        clear_media_queue(state.session.video_decode_queue);
        state.session.video_decode_wait_keyframe = false;
        clear_media_queue(state.session.audio_decode_queue);
    }
    state.session.video_decode_ready.notify_all();
    state.session.audio_decode_ready.notify_all();
}

void stop_client_media_workers(ClientState& state) {
    request_client_media_workers_stop(state);
    if (state.session.video_decode_thread.joinable())
    {
        state.session.video_decode_thread.join();
    }
    if (state.session.audio_decode_thread.joinable())
    {
        state.session.audio_decode_thread.join();
    }
}

bool start_client_media_workers(ClientState& state) {
    if (state.session.media_workers_running.exchange(true, std::memory_order_acq_rel))
    {
        return false;
    }

    try
    {
        if (state.session.video_tcp_connected.load(std::memory_order_acquire))
        {
            state.session.video_decode_thread = std::thread(client_video_decode_worker_main, &state);
        }
        if (state.session.audio_tcp_connected.load(std::memory_order_acquire))
        {
            state.session.audio_decode_thread = std::thread(client_audio_decode_worker_main, &state);
        }
    }
    catch (...)
    {
        stop_client_media_workers(state);
        return false;
    }
    return true;
}

void clear_video_decode_queue(ClientState& state) {
    std::lock_guard<std::mutex> lock(state.session.media_queue_mutex);
    clear_media_queue(state.session.video_decode_queue);
    state.stats.video_decode_queue_depth.store(0, std::memory_order_relaxed);
    state.session.video_decode_wait_keyframe = false;
}

void clear_audio_decode_queue(ClientState& state) {
    std::lock_guard<std::mutex> lock(state.session.media_queue_mutex);
    clear_media_queue(state.session.audio_decode_queue);
}

void client_network_reader_main(ClientState* state) {
    if (!state)
    {
        return;
    }

    int control_fd   = state->session.transport.control_fd;
    int selection_fd = -1;
    {
        std::lock_guard<std::mutex> lock(state->session.selection_tcp_mutex);
        selection_fd = state->session.transport.selection_fd;
    }
    int video_fd = -1;
    int audio_fd = -1;
    {
        std::scoped_lock lock(state->session.video_tcp_mutex, state->session.audio_tcp_mutex);
        video_fd = state->session.transport.video_fd;
        audio_fd = state->session.transport.audio_fd;
        state->session.video_tcp_connected.store(video_fd >= 0, std::memory_order_release);
        state->session.audio_tcp_connected.store(audio_fd >= 0, std::memory_order_release);
    }

    wd_tcp_reader control_reader{};
    wd_tcp_reader selection_reader{};
    wd_tcp_reader video_reader{};
    wd_tcp_reader audio_reader{};
    wd_tcp_reader_init(&control_reader, wd_protocol_channel_max_payload(WD_PROTOCOL_CHANNEL_CONTROL, WD_PROTOCOL_PHASE_ESTABLISHED,
                                                                        WD_PROTOCOL_SERVER_TO_CLIENT));
    wd_tcp_reader_init(&selection_reader, wd_protocol_channel_max_payload(WD_PROTOCOL_CHANNEL_SELECTION, WD_PROTOCOL_PHASE_ESTABLISHED,
                                                                          WD_PROTOCOL_SERVER_TO_CLIENT));
    wd_tcp_reader_init(&video_reader, wd_protocol_channel_max_payload(WD_PROTOCOL_CHANNEL_VIDEO, WD_PROTOCOL_PHASE_ESTABLISHED,
                                                                      WD_PROTOCOL_SERVER_TO_CLIENT));
    wd_tcp_reader_init(&audio_reader, wd_protocol_channel_max_payload(WD_PROTOCOL_CHANNEL_AUDIO, WD_PROTOCOL_PHASE_ESTABLISHED,
                                                                      WD_PROTOCOL_SERVER_TO_CLIENT));

    const char*         session_exit_reason         = "session-stopped";
    uint64_t            next_selection_reconnect_ns = 0;
    ClientReceiveState* udp_state                   = client_receive_state_create(*state);
    if (!udp_state)
    {
        WD_LOG_ERROR("failed to create client receive state");
        state->session.running.store(false, std::memory_order_release);
    }

    while (udp_state && state->session.running.load(std::memory_order_acquire))
    {
        const uint64_t now_ns = wd_now_ns();
        if (selection_fd < 0 && (next_selection_reconnect_ns == 0 || now_ns >= next_selection_reconnect_ns))
        {
            if (reconnect_selection_transport(*state))
            {
                std::lock_guard<std::mutex> lock(state->session.selection_tcp_mutex);
                selection_fd = state->session.transport.selection_fd;
                wd_tcp_reader_reset(&selection_reader);
                next_selection_reconnect_ns = 0;
            }
            else
            {
                next_selection_reconnect_ns = wd_now_ns() + CLIENT_SELECTION_RECONNECT_INTERVAL_NS;
            }
        }

        uint64_t deadline_ns = client_receive_udp_deadline_ns(*state, *udp_state, now_ns);
        include_reader_deadline(control_reader, deadline_ns);
        if (selection_fd >= 0)
        {
            include_reader_deadline(selection_reader, deadline_ns);
        }
        else if (next_selection_reconnect_ns != 0 && next_selection_reconnect_ns < deadline_ns)
        {
            deadline_ns = next_selection_reconnect_ns;
        }
        include_reader_deadline(video_reader, deadline_ns);
        include_reader_deadline(audio_reader, deadline_ns);

        std::array<pollfd, 5> pfds{};
        nfds_t                nfds = 0;
        pfds[nfds++]               = pollfd{control_fd, POLLIN, 0};
        if (selection_fd >= 0)
        {
            pfds[nfds++] = pollfd{selection_fd, POLLIN, 0};
        }
        if (video_fd >= 0)
        {
            pfds[nfds++] = pollfd{video_fd, POLLIN, 0};
        }
        if (audio_fd >= 0)
        {
            pfds[nfds++] = pollfd{audio_fd, POLLIN, 0};
        }
        if (!client_receive_udp_paused(*state))
        {
            std::lock_guard<std::mutex> lock(state->udp_processing_mutex);
            const int                   udp_poll_fd = client_async_udp_receiver_poll_fd(state->session.udp_receiver);
            if (udp_poll_fd >= 0)
            {
                pfds[nfds++] = pollfd{udp_poll_fd, POLLIN, 0};
            }
        }

        const int rc = ::poll(pfds.data(), nfds, poll_timeout_ms(now_ns, deadline_ns));
        if (rc < 0 && errno == EINTR)
        {
            continue;
        }
        if (rc < 0)
        {
            WD_LOG_ERROR("client network poll failed: %s", std::strerror(errno));
            session_exit_reason = "poll-failed";
            break;
        }

        const ClientTcpDrainResult control_result = drain_tcp_channel(
            *state, control_fd, control_reader, WD_PROTOCOL_CHANNEL_CONTROL,
            [](ClientState& client, wd_tcp_message& message) { return client_dispatch_established_control(client, message); },
            WD_CLIENT_TCP_DRAIN_BATCH);
        if (control_result != ClientTcpDrainResult::Healthy)
        {
            WD_LOG_WARN("control TCP channel %s; reconnecting", client_tcp_drain_result_name(control_result));
            session_exit_reason = "control-channel-failed";
            break;
        }

        if (selection_fd >= 0)
        {
            const ClientTcpDrainResult selection_result =
                drain_tcp_channel(*state, selection_fd, selection_reader, WD_PROTOCOL_CHANNEL_SELECTION, handle_selection_tcp_message,
                                  WD_CLIENT_TCP_DRAIN_BATCH);
            if (selection_result != ClientTcpDrainResult::Healthy)
            {
                WD_LOG_WARN("selection TCP channel %s; recovering without reconnecting the display session",
                            client_tcp_drain_result_name(selection_result));
                wd_tcp_reader_reset(&selection_reader);
                retire_selection_transport(*state, selection_fd);
                selection_fd                = -1;
                next_selection_reconnect_ns = wd_now_ns() + CLIENT_SELECTION_RECONNECT_INTERVAL_NS;
            }
        }

        if (!client_receive_udp_service(*state, *udp_state))
        {
            WD_LOG_ERROR("client UDP receive service failed");
            session_exit_reason = "udp-receive-failed";
            break;
        }

        if (video_fd >= 0)
        {
            const ClientTcpDrainResult video_result =
                drain_tcp_channel(*state, video_fd, video_reader, WD_PROTOCOL_CHANNEL_VIDEO, handle_video_tcp_message, 1);
            if (video_result != ClientTcpDrainResult::Healthy)
            {
                wd_tcp_reader_reset(&video_reader);
                close_video_receive_channel(*state, video_fd);
                video_fd = -1;
            }
        }

        if (audio_fd >= 0)
        {
            const ClientTcpDrainResult audio_result = drain_tcp_channel(*state, audio_fd, audio_reader, WD_PROTOCOL_CHANNEL_AUDIO,
                                                                        handle_audio_tcp_message, WD_CLIENT_TCP_DRAIN_BATCH);
            if (audio_result != ClientTcpDrainResult::Healthy)
            {
                wd_tcp_reader_reset(&audio_reader);
                close_audio_receive_channel(*state, audio_fd);
                audio_fd = -1;
            }
        }
    }

    WD_LOG_INFO("client network reader exiting: reason=%s", session_exit_reason);
    state->session.tile_receiver = nullptr;
    client_receive_state_destroy(udp_state);
    wd_tcp_reader_destroy(&control_reader);
    wd_tcp_reader_destroy(&selection_reader);
    wd_tcp_reader_destroy(&video_reader);
    wd_tcp_reader_destroy(&audio_reader);
    if (video_fd >= 0)
    {
        close_video_receive_channel(*state, video_fd);
    }
    if (audio_fd >= 0)
    {
        close_audio_receive_channel(*state, audio_fd);
    }
    request_client_media_workers_stop(*state);
    state->session.running.store(false, std::memory_order_release);
}

} // namespace

wd_client_hello_payload client_build_control_hello(ClientState& state) {
    return build_client_hello(state);
}

bool client_apply_negotiated_config(ClientState& state, const wd_client_hello_payload& hello) {
    return apply_negotiated_config(state, hello);
}

bool client_dispatch_established_control(ClientState& state, const wd_tcp_message& message) {
    if (message.message_type == WD_MSG_TCP_TILE)
        return client_receive_tcp_tile(state, message.payload, message.payload_size);
    if (message.message_type == WD_MSG_TILE_GENERATION_SUMMARY)
    {
        queue_retransmits_from_summary(state, message.payload, message.payload_size);
        state.stats.tcp_summaries_rx.fetch_add(1, std::memory_order_relaxed);
    }
    else if (message.message_type == WD_MSG_SERVER_CONFIG)
    {
        store_server_config_update(state, message.payload, message.payload_size);
    }
    else if (message.message_type == WD_MSG_CURSOR_SHAPE)
    {
        store_cursor_shape(state, message.payload, message.payload_size);
    }
    else
    {
        return false;
    }
    return true;
}

void client_promote_deferred_summary_retransmits(ClientState& state) {
    promote_deferred_summary_retransmits_locked(state);
}

#if WD_SECURITY_BACKEND_BUILT
namespace {

constexpr wd_security_channel_class auxiliary_channels[] = {
    WD_SECURITY_CHANNEL_INPUT,
    WD_SECURITY_CHANNEL_SELECTION,
    WD_SECURITY_CHANNEL_VIDEO,
    WD_SECURITY_CHANNEL_AUDIO,
};

wd_security_control* secure_control(ClientSecureSession& secure) {
    return wd_security_session_control(secure.registry, secure.control);
}
wd_security_path* secure_path(ClientSecureSession& secure, size_t index) {
    return wd_security_session_path(secure.registry, secure.paths[index]);
}

int client_password(void* context, unsigned char* out, size_t capacity, size_t* length) {
    const int fd = *static_cast<const int*>(context);
    if (fd >= 0)
        return wd_secure_password_fd(context, out, capacity, length);
    constexpr size_t bytes    = WD_SECURITY_PASSWORD_MAX_BYTES + 1u;
    auto*            password = static_cast<unsigned char*>(wd_security_secret_alloc(bytes));
    if (!password)
        return -ENOMEM;
    int rc = wd_password_login(password, length) < 0 ? -errno : 0;
    if (!rc && *length > capacity)
        rc = -EINVAL;
    if (!rc)
        std::memcpy(out, password, *length);
    wd_security_secret_free(password, bytes);
    return rc;
}

bool secure_aux_start(ClientState& state, size_t index, int fd) {
    auto&                  s       = *state.session.secure;
    auto*                  control = secure_control(s);
    auto*                  keys    = wd_security_control_keys(control);
    const auto             channel = auxiliary_channels[index];
    wd_security_auxiliary* owner   = nullptr;
    int                    rc      = wd_security_keys_allow(keys, channel, 1);
    if (!rc)
        rc = wd_security_auxiliary_connect(&owner, fd, channel, wd_security_runtime_client_pin(s.runtime), keys, state.config.session_id,
                                           state.config.connection_token, wd_now_ns());
    if (!owner)
    {
        close(fd);
        return false;
    }
    if (channel == WD_SECURITY_CHANNEL_VIDEO)
        rc = wd_security_auxiliary_set_video_codec(owner, state.config.video_codecs);
    if (channel == WD_SECURITY_CHANNEL_AUDIO)
        rc = wd_security_auxiliary_set_audio_config(owner, &state.config);
    if (!rc)
        rc = wd_security_session_track_auxiliary(s.registry, s.control, owner, &s.auxiliary[index]);
    if (rc)
        wd_security_auxiliary_destroy(owner);
    return !rc;
}

bool start_secure_auxiliaries(ClientState& state) {
    auto&                  s = *state.session.secure;
    wd_tcp_connect_request requests[4]{};
    size_t                 indices[4]{};
    size_t                 count = 0;
    for (size_t i = 0; i < 4; ++i)
    {
        if ((i == 2 && !state.video_stream_negotiated) || (i == 3 && !state.audio_stream_negotiated))
            continue;
        indices[count]    = i;
        requests[count++] = {.label        = "authenticated auxiliary",
                             .message_type = 0,
                             .payload      = nullptr,
                             .payload_size = 0,
                             .required     = i < 2,
                             .fd           = -1,
                             .error        = 0};
    }
    if (!wd_tcp_connect_batch(&s.peer, requests, count, wd_tcp_aux_connect_timeout_ns(state.config.link_rtt_ms),
                              wd_security_control_fd(secure_control(s)), nullptr))
        return false;
    bool required = true;
    for (size_t i = 0; i < count; ++i)
    {
        const bool opened = requests[i].fd >= 0 && secure_aux_start(state, indices[i], requests[i].fd);
        if (!opened && indices[i] < 2)
            required = false;
    }
    return required;
}

int receive_secure_config(void* context, wd_security_handle generation, const wd_tcp_message* message) {
    auto& state = *static_cast<ClientState*>(context);
    auto& s     = *state.session.secure;
    if (generation != s.control)
        return -ESTALE;
    int rc = wd_secure_control_negotiation_receive(&s.negotiation, generation, message, wd_now_ns(), nullptr);
    if (rc)
        return rc < 0 ? rc : 0;
    switch (message->message_type)
    {
    case WD_MSG_MTU_PROBE_START:
        s.probes[1] = true;
        return 0;
    case WD_MSG_THROUGHPUT_PROBE_START:
        s.probes[0] = true;
        return 0;
    case WD_MSG_SERVER_CONFIG:
        if (s.config_received || message->payload_size != sizeof(state.config))
            return -EPROTO;
        std::memcpy(&state.config, message->payload, sizeof(state.config));
        s.config_received = true;
        return 0;
    default:
        return -EPROTO;
    }
}

bool secure_client_probes(ClientState& state, uint64_t now) {
    auto& s       = *state.session.secure;
    auto* control = secure_control(s);
    for (size_t i = 0; i < 2; ++i)
    {
        const auto domain = i == 0 ? WD_SECURITY_UDP_DOMAIN_MAIN : WD_SECURITY_UDP_DOMAIN_MTU;
        if (!s.paths[i] && !s.finished_path[i])
        {
            wd_security_path* path = nullptr;
            int               rc   = wd_security_path_create(&path, control, domain, state.session.transport.udp_fd, now);
            if (rc == -EAGAIN || (rc == -EACCES && !s.probes[i]))
                continue;
            if (rc == -ETIMEDOUT && i == 1)
            {
                s.finished_path[i] = true;
                continue;
            }
            if (rc)
                return false;
            rc = wd_security_session_track_path(s.registry, s.control, path, &s.paths[i]);
            if (rc)
            {
                wd_security_path_destroy(path);
                return false;
            }
        }
    }
    const int fd = state.session.transport.udp_fd;
    for (unsigned i = 0; i < WD_CLIENT_UDP_DRAIN_BATCH; ++i)
    {
        wd_endpoint source{};
        iovec       iov{s.probe_buffer.data(), s.probe_buffer.size()};
        msghdr      msg{};
        msg.msg_name    = &source;
        msg.msg_namelen = sizeof(source);
        msg.msg_iov     = &iov;
        msg.msg_iovlen  = 1;
        const ssize_t n = recvmsg(fd, &msg, MSG_DONTWAIT);
        if (n < 0)
        {
            if (errno == EAGAIN)
                break;
            if (errno == EINTR)
                continue;
            return false;
        }
        if (!n || !wd_endpoint_valid(&source, msg.msg_namelen) || (msg.msg_flags & MSG_TRUNC))
            continue;
        for (size_t path_index = 0; path_index < 2; ++path_index)
        {
            auto* path = secure_path(s, path_index);
            if (!path)
                continue;
            if (!wd_security_path_ready(path))
            {
                uint8_t reply[WD_SECURITY_UDP_OVERHEAD_BYTES + WD_SECURITY_PATH_TOKEN_BYTES]{};
                size_t  bytes = 0;
                if (!wd_security_path_receive(path, fd, &source, s.probe_buffer.data(), n, reply, sizeof(reply), &bytes,
                                              now / WD_NSEC_PER_MSEC) &&
                    bytes)
                {
                    (void)sendto(fd, reply, bytes, MSG_DONTWAIT, reinterpret_cast<sockaddr*>(&source), wd_endpoint_len(&source));
                    break;
                }
            }
            else if (s.probes[path_index] && !wd_security_probe_receive(path, fd, &source, s.probe_buffer.data(), n, now))
            {
                break;
            }
        }
    }
    for (size_t i = 0; i < 2; ++i)
    {
        if (!s.probes[i])
            continue;
        auto* path = secure_path(s, i);
        if (!path)
            return false;
        if (!s.report[i])
        {
            const int rc = wd_security_probe_report(path, now, &s.report[i]);
            if (rc == -EAGAIN)
                continue;
            if (rc)
                return false;
        }
        const int rc = wd_security_control_queue(control, s.report[i], now);
        if (rc == -EAGAIN)
            continue;
        if (rc)
            return false;
        wd_buffer_release(s.report[i]);
        s.report[i] = nullptr;
        s.probes[i] = false;
    }
    return true;
}

bool finish_secure_activation(ClientState& state, uint64_t now) {
    auto& s = *state.session.secure;
    if (wd_security_session_mark_active(s.registry, s.control, now))
        return false;
    if (s.paths[1])
    {
        (void)wd_security_session_retire(s.registry, s.paths[1]);
        s.paths[1] = 0;
    }
    state.session.control_tcp_sender   = client_async_tcp_sender_create_secure(s.control, WD_CLIENT_TCP_TX_PENDING_BYTES);
    state.session.input_tcp_sender     = client_async_tcp_sender_create_secure(s.auxiliary[0], WD_CLIENT_TCP_TX_PENDING_BYTES);
    state.session.selection_tcp_sender = client_async_tcp_sender_create_secure(s.auxiliary[1], WD_CLIENT_TCP_TX_PENDING_BYTES);
    if (!state.session.control_tcp_sender || !state.session.input_tcp_sender || !state.session.selection_tcp_sender)
        return false;
    state.session.selection_tcp_connected.store(true, std::memory_order_release);
    state.session.video_tcp_connected.store(s.auxiliary[2] != 0, std::memory_order_release);
    state.session.audio_tcp_connected.store(s.auxiliary[3] != 0, std::memory_order_release);
    return true;
}

bool client_connect_secure(ClientState& state) {
    state.session.secure = new (std::nothrow) ClientSecureSession;
    if (!state.session.secure)
        return false;
    auto& s           = *state.session.secure;
    s.peer.sin_family = AF_INET;
    s.peer.sin_port   = htons(state.tcp_port);
    if (!wd_endpoint_parse(&s.peer, state.server_host.c_str()))
        return false;
    const auto endpoint =
        (s.peer.sin_family == AF_INET6 ? "[" + state.server_host + "]" : state.server_host) + ":" + std::to_string(state.tcp_port);
    int        rc       = wd_security_runtime_client_create(&s.runtime, endpoint.c_str());
    if (rc)
    {
        WD_LOG_ERROR("could not load the pin for %s: %s", endpoint.c_str(), std::strerror(-rc));
        return false;
    }
    rc = wd_security_session_registry_create(&s.registry, nullptr, nullptr);
    if (rc)
    {
        WD_LOG_ERROR("could not initialize the secure client session registry: %s", std::strerror(-rc));
        return false;
    }
    state.session.secure_wake_fd = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
    if (state.session.secure_wake_fd < 0)
    {
        WD_LOG_ERROR("could not create the secure client wake eventfd: %s", std::strerror(errno));
        return false;
    }
    wd_secure_connect* attempt = nullptr;
    rc = wd_secure_connect_start(&attempt, s.runtime, s.registry, &s.peer, client_password, &state.stream_config.security_password_fd);
    if (!rc)
    {
        short wake = 0;
        do
        {
            rc = wd_secure_connect_turn(attempt, -1, -1, rc, &wake);
        } while (rc >= 0 && rc != 1);
        s.control = wd_secure_connect_handle(attempt);
        wd_secure_connect_destroy(attempt);
    }
    if (rc != 1 || !s.control)
    {
        WD_LOG_ERROR("authenticated control connection failed (%d)", rc);
        return false;
    }
    auto        hello = build_client_hello(state);
    wd_endpoint local{};
    socklen_t   length = sizeof(local);
    if (hello.tile_transport != WD_TILE_TCP)
    {
        if (getsockname(state.session.transport.udp_fd, reinterpret_cast<sockaddr*>(&local), &length))
            return false;
        hello.client_udp_port = ntohs(local.sin_port);
    }
    if (wd_secure_control_negotiation_init(&s.negotiation, s.registry, s.control) ||
        wd_secure_control_negotiation_hello(&s.negotiation, &hello))
        return false;

    bool           started_aux = false;
    const uint64_t deadline    = wd_security_control_deadline_ns(secure_control(s));
    while (wd_now_ns() < deadline)
    {
        const uint64_t now = wd_now_ns();
        rc                 = wd_secure_control_service(&s.negotiation, now, receive_secure_config, &state, nullptr, nullptr);
        if (rc < 0)
            return false;
        auto* control = secure_control(s);
        if (!control)
            return false;
        if (!s.config_received && hello.tile_transport != WD_TILE_TCP && !secure_client_probes(state, now))
            return false;
        if (s.config_received && !started_aux)
        {
            wd_security_control_pause_negotiation_read(control);
            if (auto* mtu = secure_path(s, 1); mtu && !wd_security_path_ready(mtu))
            {
                (void)wd_security_session_retire(s.registry, s.paths[1]);
                s.paths[1] = 0;
            }
            if (!apply_negotiated_config(state, hello) || !start_secure_auxiliaries(state))
                return false;
            started_aux = true;
        }

        pollfd pfds[6] = {wd_secure_control_dispatch_pollfd(&s.negotiation.dispatch),
                          {.fd = state.session.transport.udp_fd, .events = static_cast<short>(started_aux ? 0 : POLLIN), .revents = 0}};
        nfds_t count   = 2;
        bool   ready   = started_aux;
        for (size_t i = 0; i < 4; ++i)
        {
            const auto handle = s.auxiliary[i];
            if (!handle)
            {
                if (i < 2)
                    ready = false;
                continue;
            }
            wd_tcp_message message{};
            const int      progress = wd_security_session_step(s.registry, handle, now, &message);
            wd_tcp_message_release(&message);
            auto* owner = wd_security_session_auxiliary(s.registry, handle);
            if (progress < 0 || !owner)
            {
                s.auxiliary[i] = 0;
                if (i < 2)
                    return false;
                continue;
            }
            if (wd_security_auxiliary_state(owner) == WD_SECURITY_AUX_CANDIDATE && wd_security_session_commit(s.registry, handle, now))
                return false;
            if (!wd_security_auxiliary_bound(owner) || wd_security_auxiliary_pending_ciphertext(owner))
                ready = false;
            pfds[count++] = {.fd = wd_security_auxiliary_fd(owner), .events = wd_security_auxiliary_events(owner), .revents = 0};
            if (progress > 0)
                rc = 2;
        }
        if (ready && (state.session.tcp_tiles || wd_security_path_ready(secure_path(s, 0))))
            return finish_secure_activation(state, now);
        if (poll(pfds, count, rc == 2 ? 0 : WD_SECURITY_RUNTIME_POLL_MS) < 0 && errno != EINTR)
            return false;
    }
    return false;
}

} // namespace
#endif

// Resolve once so every auxiliary channel and the pin check use the same address.
static std::string resolve_host(std::string name) {
    if (name.empty())
        return {};
    if (name.front() == '[' && name.back() == ']')
        name = name.substr(1, name.size() - 2);
    addrinfo hints{}, *addresses = nullptr;
    hints.ai_family   = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    int rc            = getaddrinfo(name.c_str(), nullptr, &hints, &addresses);
    if (rc)
    {
        WD_LOG_ERROR("resolve %s failed: %s", name.c_str(), gai_strerror(rc));
        return {};
    }
    std::string result;
    // Preserve IPv4 preference for dual-stack names with the default IPv4 listener.
    for (auto* ai = addresses; ai; ai = ai->ai_next)
    {
        wd_endpoint peer{};
        if (ai->ai_addrlen > sizeof(peer))
            continue;
        std::memcpy(&peer, ai->ai_addr, ai->ai_addrlen);
        char ip[INET6_ADDRSTRLEN];
        if (!wd_endpoint_valid(&peer, ai->ai_addrlen) || peer.scope || (peer.sin_family == AF_INET6 && IN6_IS_ADDR_V4MAPPED(&peer.ip6)) ||
            !wd_endpoint_ip(&peer, ip, sizeof(ip)))
            continue;
        if (result.empty() || peer.sin_family == AF_INET)
            result = ip;
        if (peer.sin_family == AF_INET)
            break;
    }
    freeaddrinfo(addresses);
    return result;
}

bool client_connect(ClientState& state, const char* server_host, uint16_t tcp_port, uint16_t client_udp_port,
                    const ClientStreamConfig& stream_config, uint16_t desired_width, uint16_t desired_height) {
    if (const char* error = wd_security_policy_startup_error(stream_config.security_policy))
    {
        WD_LOG_ERROR("%s", error);
        return false;
    }
    const auto resolved = resolve_host(server_host ? server_host : "");
    if (resolved.empty())
        return false;
    if (!wd_client_session_begin_connect(&state.session.transport))
    {
        WD_LOG_ERROR("client session is already active or still owns transport descriptors");
        return false;
    }

    {
        std::lock_guard<std::mutex> lock(state.session.async_tcp_stats_mutex);
        state.session.control_tcp_seen   = ClientAsyncTcpStatsSeen{};
        state.session.input_tcp_seen     = ClientAsyncTcpStatsSeen{};
        state.session.selection_tcp_seen = ClientAsyncTcpStatsSeen{};
    }
    {
        std::lock_guard<std::mutex> lock(state.session.async_udp_stats_mutex);
        state.session.udp_seen = ClientAsyncUdpStatsSeen{};
    }

    client_selection_sync_reset(state.selection_sync);
    {
        std::lock_guard<std::mutex> lock(state.selection_tx_mutex);
        state.deferred_clipboard_tx.clear();
        state.deferred_clipboard_tx_valid = false;
        state.deferred_primary_tx.clear();
        state.deferred_primary_tx_valid = false;
    }
    {
        std::lock_guard<std::mutex> lock(state.selection_mutex);
        state.pending_clipboard_text.clear();
        state.pending_clipboard_text_valid = false;
        state.pending_primary_text.clear();
        state.pending_primary_text_valid = false;
    }

    state.server_host     = resolved;
    state.tcp_port        = tcp_port;
    state.client_udp_port = client_udp_port;
    state.stream_config   = stream_config;
    state.desired_width   = desired_width;
    state.desired_height  = desired_height;

    state.pending_cursor_shape.store(WD_CURSOR_SHAPE_DEFAULT, std::memory_order_relaxed);
    state.pending_cursor_shape_dirty.store(true, std::memory_order_release);

    if (wd_client_video_offer_enabled(stream_config.video_mode, stream_config.video_decoder_mode) &&
        !client_video_decoder_create(&state.session.video_decoder))
    {
        WD_LOG_WARN("failed to create video decoder skeleton");
    }

    if (!state.stream_config.disable_audio && client_audio_playback_available())
    {
        if (!client_audio_playback_create(&state.session.audio_playback, state.stream_config.performance_trace))
        {
            WD_LOG_WARN("failed to create audio playback state");
        }
    }
    WD_LOG_INFO("audio playback: requested=%s backend=%s available=%s", state.stream_config.disable_audio ? "no" : "yes",
                client_audio_playback_backend_name(), state.session.audio_playback ? "yes" : "no");

    state.session.tcp_tiles = false;
    if (stream_config.tile_transport != WD_TILE_TCP && !open_udp_socket(state, !stream_config.client_udp_port_explicit))
    {
        if (stream_config.tile_transport == WD_TILE_UDP)
        {
            client_disconnect(state);
            return false;
        }
        WD_LOG_WARN("UDP socket unavailable, requesting TCP tiles");
        state.stream_config.tile_transport = WD_TILE_TCP;
    }

    if (stream_config.security_policy == WD_SECURITY_POLICY_REQUIRED)
    {
#if WD_SECURITY_BACKEND_BUILT
        if (!client_connect_secure(state))
        {
            WD_LOG_ERROR("authenticated transport negotiation failed");
            client_disconnect(state);
            return false;
        }
#else
        client_disconnect(state);
        return false;
#endif
    }
    else
    {
#if WD_SECURITY_BACKEND_BUILT
        if (stream_config.security_policy == WD_SECURITY_POLICY_LITE)
        {
            state.session.lite = wd_lite_client_create(client_password, &state.stream_config.security_password_fd);
            if (!state.session.lite)
            {
                WD_LOG_ERROR("could not read the lite password");
                client_disconnect(state);
                return false;
            }
        }
#endif
        if (!open_tcp_socket(state))
        {
            client_disconnect(state);
            return false;
        }

        if (!receive_server_config(state))
        {
            client_disconnect(state);
            return false;
        }
        if (!state.session.tcp_tiles && !connect_udp_socket_to_server(state, state.config))
        {
            client_disconnect(state);
            return false;
        }

        state.session.control_tcp_sender = create_client_tcp_sender("control");
        if (!state.session.control_tcp_sender)
        {
            client_disconnect(state);
            return false;
        }

        if (!open_auxiliary_tcp_sockets(state))
        {
            WD_LOG_ERROR("failed to establish required input and selection TCP channels");
            client_disconnect(state);
            return false;
        }
        WD_LOG_INFO("required input and selection TCP channels enabled");

        if (state.session.transport.video_fd >= 0)
        {
            WD_LOG_INFO("video TCP channel: enabled");
        }
        else if (state.video_stream_negotiated)
        {
            WD_LOG_INFO("video TCP channel: unavailable");
        }

        if (state.session.transport.audio_fd >= 0)
        {
            WD_LOG_INFO("audio TCP channel: enabled");
        }
        else if (state.audio_stream_negotiated)
        {
            WD_LOG_INFO("audio TCP channel: unavailable");
        }
    }

    state.framebuffer.assign(state.framebuffer_pixels(), WD_CLIENT_FRAMEBUFFER_CLEAR_XRGB);
    state.received_generation.assign(state.tile_count(), 0);
    state.presented_generation.assign(state.tile_count(), 0);
    state.pending_present_generation.assign(state.tile_count(), 0);
    state.pending_tile_telemetry.assign(state.tile_count(), ClientPendingTileTelemetry{});
    if (!configure_client_dirty_tile_grid(state.pending_dirty_tiles, state.config.width, state.config.height, state.config.tile_width,
                                          state.config.tile_height))
    {
        WD_LOG_ERROR("failed to configure client dirty tile grid during connection");
        client_disconnect(state);
        return false;
    }
    state.stats.video_last_frame_id_rx.store(0, std::memory_order_relaxed);
    state.stats.video_last_frame_id_decoded.store(0, std::memory_order_relaxed);
    state.stats.video_last_frame_id_presented.store(0, std::memory_order_relaxed);
    client_reset_content_epoch(state, state.config.content_epoch, WD_CLIENT_CONTENT_OWNER_TILES);

    {
        std::lock_guard<std::mutex> retx_lock(state.retx_mutex);
        state.retx_queue = ClientRepairQueue(state.config.total_tiles);
        state.retx_queued_generation.assign(state.tile_count(), 0);
        state.retx_retry_shift.assign(state.tile_count(), 0);
        state.retx_last_requested_generation.assign(state.tile_count(), 0);
        state.retx_last_request_ns.assign(state.tile_count(), 0);
        state.retx_inflight_generation.assign(state.tile_count(), 0);
        state.retx_inflight_since_ns.assign(state.tile_count(), 0);
        state.retx_summary_pending_generation.assign(state.tile_count(), 0);
        state.retx_summary_pending_since_ns.assign(state.tile_count(), 0);
        state.retx_summary_due_queue             = ClientRepairQueue(state.config.total_tiles);
        state.next_summary_promote_ns            = 0;
        state.summary_large_repair_not_before_ns = 0;
        state.summary_repair_loss_signal_until_ns.store(0, std::memory_order_relaxed);
    }

    if (!state.session.tcp_tiles)
    {
        state.udp_recv_buffer.assign(WD_UDP_TILE_HEADER_MAX_SIZE + state.config.udp_payload_target + WD_CLIENT_UDP_RECV_SLACK_BYTES, 0);
        if (state.session.secure)
            state.session.udp_receiver =
                client_async_udp_receiver_create_from(state.session.transport.udp_fd, WD_CLIENT_UDP_RX_RING_ENTRIES,
                                                      client_async_udp_packet_bytes(state.config) + WD_SECURITY_UDP_OVERHEAD_BYTES);
        else
            state.session.udp_receiver = create_client_udp_receiver(state, state.config);
        if (!state.session.udp_receiver || !client_async_udp_receiver_ready(state.session.udp_receiver))
        {
            client_disconnect(state);
            return false;
        }
    }

    wd_client_session_mark_connected(&state.session.transport);
    state.session.running.store(true, std::memory_order_release);

    WD_LOG_INFO("connected: session=%u display=%ux%u tiles=%ux%u total=%u", state.config.session_id, state.config.width,
                state.config.height, state.config.tiles_x, state.config.tiles_y, state.config.total_tiles);

    return true;
}

static std::string& deferred_selection_text(ClientState& state, bool primary) {
    return primary ? state.deferred_primary_tx : state.deferred_clipboard_tx;
}

static bool& deferred_selection_valid(ClientState& state, bool primary) {
    return primary ? state.deferred_primary_tx_valid : state.deferred_clipboard_tx_valid;
}

static ClientAsyncTcpSendResult flush_deferred_selection_locked(ClientState& state, bool primary) {
    bool& valid = deferred_selection_valid(state, primary);
    if (!valid)
    {
        return ClientAsyncTcpSendResult::Queued;
    }

    if (!client_tcp_channel_available(state, ClientTcpChannel::Selection))
    {
        return ClientAsyncTcpSendResult::Backpressure;
    }

    uint8_t session_id;
    uint64_t connection_token;
    {
        std::lock_guard<std::mutex> lock(state.config_mutex);
        session_id       = state.config.session_id;
        connection_token = state.config.connection_token;
    }

    const std::string&   text = deferred_selection_text(state, primary);
    std::vector<uint8_t> payload(sizeof(wd_selection_payload_header) + text.size());
    uint32_t             payload_size = 0;
    if (!wd_selection_payload_encode(session_id, connection_token,
                                     wd_selection_is_png(text.data(), text.size()) ? WD_SELECTION_MIME_PNG : WD_SELECTION_MIME_TEXT_UTF8,
                                     reinterpret_cast<const uint8_t*>(text.data()), static_cast<uint32_t>(text.size()), payload.data(),
                                     payload.size(), &payload_size))
    {
        return ClientAsyncTcpSendResult::Failed;
    }

    const uint16_t                 message_type = primary ? WD_MSG_PRIMARY_SET : WD_MSG_CLIPBOARD_SET;
    const ClientAsyncTcpSendResult result =
        client_try_send_tcp_message_queued(state, ClientTcpChannel::Selection, message_type, payload.data(), payload_size);
    if (result == ClientAsyncTcpSendResult::Queued)
    {
        state.stats.tcp_selection_channel_tx.fetch_add(1, std::memory_order_relaxed);
        deferred_selection_text(state, primary).clear();
        valid = false;
    }
    else if (result == ClientAsyncTcpSendResult::Failed)
    {
        request_selection_transport_recovery_locked(state);
        return ClientAsyncTcpSendResult::Backpressure;
    }
    return result;
}

static bool flush_deferred_selection_texts(ClientState& state) {
    std::scoped_lock lock(state.selection_tx_mutex, state.session.selection_tcp_mutex);
    for (const bool primary : {false, true})
    {
        const ClientAsyncTcpSendResult result = flush_deferred_selection_locked(state, primary);
        if (result == ClientAsyncTcpSendResult::Failed)
        {
            return false;
        }
        if (result == ClientAsyncTcpSendResult::Backpressure)
        {
            return true;
        }
    }
    return true;
}

static ClientAsyncTcpSendResult queue_selection_request_locked(ClientState& state, uint16_t message_type) {
    if (!client_tcp_channel_available(state, ClientTcpChannel::Selection))
    {
        return ClientAsyncTcpSendResult::Backpressure;
    }

    const ClientAsyncTcpSendResult result =
        client_try_send_tcp_message_queued(state, ClientTcpChannel::Selection, message_type, nullptr, 0);
    if (result == ClientAsyncTcpSendResult::Failed)
    {
        request_selection_transport_recovery_locked(state);
    }
    return result;
}

static bool resynchronize_selection_transport(ClientState& state) {
    std::scoped_lock lock(state.selection_tx_mutex, state.session.selection_tcp_mutex);

    const bool                        replay_clipboard = state.deferred_clipboard_tx_valid;
    const bool                        replay_primary   = state.deferred_primary_tx_valid;
    const ClientSelectionRecoveryPlan plan             = client_selection_recovery_plan(replay_clipboard, replay_primary);

    const ClientAsyncTcpSendResult clipboard_replay = flush_deferred_selection_locked(state, false);
    if (clipboard_replay != ClientAsyncTcpSendResult::Queued)
    {
        return false;
    }
    const ClientAsyncTcpSendResult primary_replay = flush_deferred_selection_locked(state, true);
    if (primary_replay != ClientAsyncTcpSendResult::Queued)
    {
        return false;
    }

    if (plan.request_clipboard && queue_selection_request_locked(state, WD_MSG_CLIPBOARD_REQUEST) != ClientAsyncTcpSendResult::Queued)
    {
        return false;
    }
    if (plan.request_primary && queue_selection_request_locked(state, WD_MSG_PRIMARY_REQUEST) != ClientAsyncTcpSendResult::Queued)
    {
        return false;
    }

    WD_LOG_INFO("selection TCP resync: clipboard=%s primary=%s", replay_clipboard ? "replayed-local" : "requested-server",
                replay_primary ? "replayed-local" : "requested-server");
    return true;
}

void client_disconnect(ClientState& state) {
    state.session.running.store(false, std::memory_order_release);
    if (state.session.secure)
        (void)wd_eventfd_signal(state.session.secure_wake_fd);
    (void)wd_client_session_begin_shutdown(&state.session.transport);

    {
        std::scoped_lock lock(state.session.selection_tcp_mutex, state.session.video_tcp_mutex, state.session.audio_tcp_mutex);
        if (!state.session.secure)
            wd_client_session_shutdown_open_fds(&state.session.transport);
        state.session.selection_tcp_connected.store(false, std::memory_order_release);
        state.session.video_tcp_connected.store(false, std::memory_order_release);
        state.session.audio_tcp_connected.store(false, std::memory_order_release);
    }

    if (state.session.network_thread.joinable())
    {
        state.session.network_thread.join();
    }
    stop_client_media_workers(state);

    client_reap_async_sends(state);
    destroy_client_tcp_sender(state.session.input_tcp_sender);
    destroy_client_tcp_sender(state.session.selection_tcp_sender);
    destroy_client_tcp_sender(state.session.control_tcp_sender);
    destroy_client_udp_receiver(state);
    {
        std::lock_guard<std::mutex> lock(state.session.video_decoder_mutex);
        client_video_decoder_reset(state.session.video_decoder);
        client_video_decoder_destroy(state.session.video_decoder);
        state.session.video_decoder                = nullptr;
        state.session.video_decoder_needs_keyframe = true;
    }
    client_audio_playback_destroy(state.session.audio_playback);
    state.session.audio_playback = nullptr;

#if WD_SECURITY_BACKEND_BUILT
    wd_lite_destroy(state.session.lite);
    state.session.lite = nullptr;
    delete state.session.secure;
    state.session.secure = nullptr;
    if (state.session.secure_wake_fd >= 0)
    {
        close(state.session.secure_wake_fd);
        state.session.secure_wake_fd = -1;
    }
#endif
    wd_client_session_close_open_fds(&state.session.transport);
}

void client_reap_async_sends(ClientState& state) {
    bool control_healthy = true;
    bool input_healthy   = true;
    {
        std::lock_guard<std::mutex> lock(state.session.async_tcp_stats_mutex);
        control_healthy = update_async_seen(state, state.session.control_tcp_sender, state.session.control_tcp_seen);
        input_healthy   = update_async_seen(state, state.session.input_tcp_sender, state.session.input_tcp_seen);
    }

    bool selection_healthy = true;
    {
        std::scoped_lock lock(state.session.selection_tcp_mutex, state.session.async_tcp_stats_mutex);
        selection_healthy = update_async_seen(state, state.session.selection_tcp_sender, state.session.selection_tcp_seen);
        if (!selection_healthy && state.session.running.load(std::memory_order_acquire) &&
            state.session.selection_tcp_connected.exchange(false, std::memory_order_acq_rel))
        {
            WD_LOG_WARN("selection TCP async sender failed; recovering the selection channel without reconnecting the display session");
            request_selection_transport_recovery_locked(state);
        }
    }

    if (!control_healthy || !input_healthy)
    {
        /* client_disconnect() deliberately shuts the sockets down before it
         * reaps/destroys the io_uring senders. Do not report those expected
         * cancellation completions as the cause of a reconnect. */
        const bool was_running = state.session.running.exchange(false, std::memory_order_acq_rel);
        if (was_running)
        {
            WD_LOG_ERROR("client io_uring TCP sender failed: control=%s input=%s; reconnecting the session",
                         control_healthy ? "ok" : "failed", input_healthy ? "ok" : "failed");
        }
        return;
    }

    if (state.session.running.load(std::memory_order_acquire))
    {
        (void)flush_deferred_selection_texts(state);
    }
}

void client_reap_async_udp_receives(ClientState& state) {
    update_async_udp_seen(state);
}

bool client_reconfigure_udp_transport_locked(ClientState& state, const wd_server_config_payload& config) {
    if (state.session.tcp_tiles || config.tile_transport == WD_TILE_TCP)
        return state.session.tcp_tiles && config.tile_transport == WD_TILE_TCP;
    if (state.session.secure)
    {
        // The authenticated path owns the same UDP endpoint through resize.
        return state.session.udp_receiver && config.server_udp_port == state.config.server_udp_port &&
               config.udp_payload_target <= state.config.udp_payload_target;
    }
    destroy_client_udp_receiver(state);

    if (state.session.transport.udp_fd >= 0)
    {
        ::close(state.session.transport.udp_fd);
        state.session.transport.udp_fd = -1;
    }
    {
        std::lock_guard<std::mutex> stats_lock(state.session.async_udp_stats_mutex);
        state.session.udp_seen = ClientAsyncUdpStatsSeen{};
    }

    if (!open_udp_socket(state) || !connect_udp_socket_to_server(state, config))
    {
        if (state.session.transport.udp_fd >= 0)
        {
            ::close(state.session.transport.udp_fd);
            state.session.transport.udp_fd = -1;
        }
        return false;
    }

    state.udp_recv_buffer.assign(WD_UDP_TILE_HEADER_MAX_SIZE + config.udp_payload_target + WD_CLIENT_UDP_RECV_SLACK_BYTES, 0);
    state.session.udp_receiver = create_client_udp_receiver(state, config);
    if (!state.session.udp_receiver || !client_async_udp_receiver_ready(state.session.udp_receiver))
    {
        WD_LOG_ERROR("replacement UDP io_uring receiver initialization failed");
        return false;
    }
    return true;
}

#if WD_SECURITY_BACKEND_BUILT
namespace {

struct ClientAuxSink {
    ClientSecureSession& session;
    wd_security_handle   handle;
};

int client_aux_sink(void* context, uint64_t generation, wd_buffer* frame, uint64_t now) {
    auto& sink = *static_cast<ClientAuxSink*>(context);
    if (generation != sink.handle || !wd_security_session_dispatchable(sink.session.registry, generation))
        return -ESTALE;
    return wd_security_auxiliary_queue(wd_security_session_auxiliary(sink.session.registry, generation), frame, now);
}

int client_control_sink(void* context, uint64_t generation, wd_buffer* frame, uint64_t now) {
    auto&     s  = *static_cast<ClientSecureSession*>(context);
    const int rc = wd_secure_control_dispatch_sink(&s.negotiation.dispatch, generation, frame, now);
    // A resize can supersede an already queued repair before TLS submits it.
    if (rc == -ESTALE && generation == wd_security_session_current(s.registry))
    {
        wd_tcp_header header{};
        if (wd_buffer_size(frame) >= WD_TCP_HEADER_WIRE_SIZE && wd_tcp_header_decode(wd_buffer_const_data(frame), &header) &&
            header.message_type == WD_MSG_TILE_REPAIR_REQUEST)
            return 0;
    }
    return rc;
}

int receive_secure_established(void* context, wd_security_handle generation, const wd_tcp_message* message) {
    auto& state = *static_cast<ClientState*>(context);
    return generation == state.session.secure->control && client_dispatch_established_control(state, *message) ? 0 : -EPROTO;
}

void drop_secure_selection(ClientState& state) {
    std::scoped_lock lock(state.session.selection_tcp_mutex, state.session.async_tcp_stats_mutex);
    state.session.selection_tcp_connected.store(false, std::memory_order_release);
    destroy_client_tcp_sender(state.session.selection_tcp_sender);
    state.session.selection_tcp_seen = {};
}

int start_secure_selection_connect(const wd_endpoint& peer) {
    const int fd = socket(peer.sin_family, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (fd < 0)
        return -1;
    if (connect(fd, reinterpret_cast<const sockaddr*>(&peer), wd_endpoint_len(&peer)) == 0 || errno == EINPROGRESS)
        return fd;
    close(fd);
    return -1;
}

void client_secure_network_reader(ClientState* state) {
    auto&    app                        = *state;
    auto&    s                          = *app.session.secure;
    auto*    udp                        = client_receive_state_create(app);
    uint64_t selection_retry            = 0;
    uint64_t selection_connect_deadline = 0;
    int      selection_connect_fd       = -1;
    bool     progress                   = true;
    while (udp && app.session.running.load(std::memory_order_acquire))
    {
        const uint64_t now     = wd_now_ns();
        pollfd         pfds[8] = {wd_secure_control_dispatch_pollfd(&s.negotiation.dispatch),
                                  {.fd = app.session.secure_wake_fd, .events = POLLIN, .revents = 0},
                                  {.fd = client_receive_udp_paused(app) ? -1 : client_async_udp_receiver_poll_fd(app.session.udp_receiver),
                                   .events  = POLLIN,
                                   .revents = 0}};
        const nfds_t   selection_poll = 3;
        pfds[selection_poll]          = {.fd = selection_connect_fd, .events = POLLOUT, .revents = 0};
        nfds_t   n                    = selection_poll + 1;
        uint64_t deadline             = client_receive_udp_deadline_ns(app, *udp, now);
        if (!s.auxiliary[1])
        {
            const uint64_t next = selection_connect_fd >= 0 ? selection_connect_deadline : selection_retry;
            if (next < deadline)
                deadline = next;
        }
        for (auto h : s.auxiliary)
        {
            auto* a = wd_security_session_auxiliary(s.registry, h);
            if (!a)
                continue;
            pfds[n++]               = {.fd = wd_security_auxiliary_fd(a), .events = wd_security_auxiliary_events(a), .revents = 0};
            const auto aux_deadline = wd_security_auxiliary_deadline_ns(a);
            if (aux_deadline && aux_deadline < deadline)
                deadline = aux_deadline;
        }
        const int timeout = wd_secure_control_timeout(&s.negotiation.dispatch, now, poll_timeout_ms(now, deadline), progress);
        if (poll(pfds, n, timeout) < 0 && errno != EINTR)
            break;
        if ((pfds[1].revents & POLLIN) && !wd_eventfd_clear(app.session.secure_wake_fd))
        {
            WD_LOG_ERROR("secure client wake eventfd read failed: %s", std::strerror(errno));
            break;
        }
        if (!app.session.running.load(std::memory_order_acquire))
            break;
        const auto service_now = wd_now_ns();
        int        rc          = wd_secure_control_dispatch_step(&s.negotiation.dispatch, service_now, receive_secure_established, &app);
        if (rc < 0)
            break;
        progress = rc == 2;
        {
            uint64_t                    epoch;
            std::lock_guard<std::mutex> lock(app.remote_content_mutex);
            epoch = app.remote_content_epoch;
            if (epoch > wd_security_control_tile_content_epoch(secure_control(s)))
                (void)wd_security_control_advance_tile_content(secure_control(s), epoch);
        }
        rc = client_async_tcp_sender_drain_secure(app.session.control_tcp_sender, s.control, client_control_sink, &s, service_now);
        if (rc < 0)
            break;
        progress |= rc > 0;
        bool input_live = true;
        for (size_t i = 0; i < 4; ++i)
        {
            const auto h = s.auxiliary[i];
            if (!h)
                continue;
            wd_tcp_message message{};
            rc      = i == 3 && !app.session.audio_tcp_connected.load(std::memory_order_acquire)
                          ? -EPIPE
                          : wd_security_session_step(s.registry, h, service_now, &message);
            auto* a = wd_security_session_auxiliary(s.registry, h);
            if (rc == 1)
            {
                const bool ok = i == 1   ? handle_selection_tcp_message(app, message)
                                : i == 2 ? handle_video_tcp_message(app, message)
                                         : i == 3 && handle_audio_tcp_message(app, message);
                if (!ok)
                    rc = -EPROTO;
            }
            wd_tcp_message_release(&message);
            if (rc >= 0 && a && wd_security_auxiliary_state(a) == WD_SECURITY_AUX_CANDIDATE)
                rc = wd_security_session_commit(s.registry, h, service_now) ? -EPROTO : 2;
            if (rc >= 0 && a && wd_security_session_dispatchable(s.registry, h))
            {
                ClientAuxSink sink{s, h};
                if (i == 0)
                {
                    const int drain =
                        client_async_tcp_sender_drain_secure(app.session.input_tcp_sender, h, client_aux_sink, &sink, service_now);
                    if (drain < 0)
                        rc = drain;
                    else
                        progress |= drain > 0;
                }
                else if (i == 1)
                {
                    bool restored = false;
                    {
                        std::lock_guard<std::mutex> lock(app.session.selection_tcp_mutex);
                        if (!app.session.selection_tcp_sender)
                        {
                            app.session.selection_tcp_sender = client_async_tcp_sender_create_secure(h, WD_CLIENT_TCP_TX_PENDING_BYTES);
                            restored                         = app.session.selection_tcp_sender != nullptr;
                            app.session.selection_tcp_connected.store(restored, std::memory_order_release);
                        }
                        const int drain = app.session.selection_tcp_sender && app.session.selection_tcp_connected.load()
                                              ? client_async_tcp_sender_drain_secure(app.session.selection_tcp_sender, h, client_aux_sink,
                                                                                     &sink, service_now)
                                              : -EPIPE;
                        if (drain < 0)
                            rc = drain;
                        else
                            progress |= drain > 0;
                    }
                    if (restored && !resynchronize_selection_transport(app))
                        rc = -EPIPE;
                }
            }
            if (rc < 0 || !a)
            {
                (void)wd_security_session_retire(s.registry, h);
                s.auxiliary[i] = 0;
                if (i == 0)
                {
                    input_live = false;
                    break;
                }
                if (i == 1)
                {
                    drop_secure_selection(app);
                    selection_retry = service_now + CLIENT_SELECTION_RECONNECT_INTERVAL_NS;
                }
                else if (i == 2)
                {
                    app.session.video_tcp_connected.store(false, std::memory_order_release);
                    app.session.video_unavailable.store(true, std::memory_order_release);
                    clear_video_decode_queue(app);
                    reset_video_decoder(app, "authenticated video channel closed");
                }
                else
                {
                    app.session.audio_tcp_connected.store(false, std::memory_order_release);
                    clear_audio_decode_queue(app);
                    client_audio_playback_reset(app.session.audio_playback);
                }
            }
            else
                progress |= rc > 0;
        }
        if (!input_live || !wd_security_session_current(s.registry))
            break;
        if (selection_connect_fd >= 0 && (pfds[selection_poll].revents || service_now >= selection_connect_deadline))
        {
            int       error      = 0;
            socklen_t length     = sizeof(error);
            const int fd         = selection_connect_fd;
            selection_connect_fd = -1;
            if ((pfds[selection_poll].revents & POLLOUT) && getsockopt(fd, SOL_SOCKET, SO_ERROR, &error, &length) == 0 && error == 0)
            {
                progress |= secure_aux_start(app, 1, fd);
            }
            else
            {
                close(fd);
            }
            selection_retry = service_now + CLIENT_SELECTION_RECONNECT_INTERVAL_NS;
        }
        if (!s.auxiliary[1] && selection_connect_fd < 0 && service_now >= selection_retry)
        {
            selection_connect_fd       = start_secure_selection_connect(s.peer);
            selection_connect_deadline = service_now + wd_tcp_aux_connect_timeout_ns(app.config.link_rtt_ms);
            selection_retry            = service_now + CLIENT_SELECTION_RECONNECT_INTERVAL_NS;
        }
        wd_security_session_reap(s.registry);
        if (!wd_security_session_current(s.registry) || !client_receive_udp_service(app, *udp))
            break;
    }
    if (selection_connect_fd >= 0)
        close(selection_connect_fd);
    app.session.tile_receiver = nullptr;
    client_receive_state_destroy(udp);
    request_client_media_workers_stop(app);
    app.session.running.store(false, std::memory_order_release);
    app.render_wake.signal();
}
} // namespace
#endif

bool client_start_network_worker(ClientState& state) {
    if (state.session.transport.phase != WD_CLIENT_SESSION_CONNECTED || !client_tcp_channel_available(state, ClientTcpChannel::Control) ||
        (!state.session.tcp_tiles && !state.session.udp_receiver) || state.session.network_thread.joinable())
    {
        return false;
    }

    if (!start_client_media_workers(state))
    {
        WD_LOG_ERROR("failed to start client media decode workers");
        return false;
    }

    try
    {
#if WD_SECURITY_BACKEND_BUILT
        if (state.session.secure)
            state.session.network_thread = std::thread(client_secure_network_reader, &state);
        else
#endif
            state.session.network_thread = std::thread(client_network_reader_main, &state);
    }
    catch (...)
    {
        stop_client_media_workers(state);
        return false;
    }
    return true;
}

bool client_send_keyboard_key(ClientState& state, uint16_t evdev_key_code, bool pressed) {
    if (!client_tcp_channel_available(state, ClientTcpChannel::Input) || evdev_key_code == 0) [[unlikely]]
    {
        return false;
    }

    wd_keyboard_event_payload event{};
    event.session_id          = state.config.session_id;
    event.connection_token    = state.config.connection_token;
    event.client_timestamp_ns = wd_now_ns();
    event.input_sequence      = next_input_sequence(state);
    event.evdev_key_code      = evdev_key_code;
    event.pressed             = pressed ? 1 : 0;

    const bool ok = client_send_tcp_message_queued(state, ClientTcpChannel::Input, WD_MSG_KEYBOARD_KEY, &event, sizeof(event));

    if (state.stream_config.performance_trace)
        wd_log_status("perf-input: sequence=%llu offered_ns=%llu queued=%d", static_cast<unsigned long long>(event.input_sequence),
                      static_cast<unsigned long long>(event.client_timestamp_ns), ok ? 1 : 0);
    if (ok) [[likely]]
    {
        state.stats.tcp_keyboard_tx.fetch_add(1, std::memory_order_relaxed);
        state.stats.tcp_input_events_tx.fetch_add(1, std::memory_order_relaxed);
        state.stats.tcp_input_channel_tx.fetch_add(1, std::memory_order_relaxed);
        remember_input_timestamp(state, event.input_sequence, event.client_timestamp_ns);
        state.stats.latest_input_event_timestamp_ns.store(event.client_timestamp_ns, std::memory_order_relaxed);
    }
    else
    {
        state.session.running.store(false, std::memory_order_release);
    }
    return ok;
}

bool client_send_pointer_event(ClientState& state, const wd_pointer_event_payload& event) {
    wd_pointer_event_payload outbound = event;
    if (outbound.client_timestamp_ns == 0)
    {
        outbound.client_timestamp_ns = wd_now_ns();
    }
    outbound.input_sequence = next_input_sequence(state);

    if (!client_tcp_channel_available(state, ClientTcpChannel::Input)) [[unlikely]]
    {
        return false;
    }

    const bool ok = client_send_tcp_message_queued(state, ClientTcpChannel::Input, WD_MSG_POINTER_EVENT, &outbound, sizeof(outbound));

    if (state.stream_config.performance_trace)
        wd_log_status("perf-input: sequence=%llu offered_ns=%llu queued=%d", static_cast<unsigned long long>(outbound.input_sequence),
                      static_cast<unsigned long long>(outbound.client_timestamp_ns), ok ? 1 : 0);
    if (ok) [[likely]]
    {
        state.stats.tcp_pointer_tx.fetch_add(1, std::memory_order_relaxed);
        state.stats.tcp_input_events_tx.fetch_add(1, std::memory_order_relaxed);
        state.stats.tcp_input_channel_tx.fetch_add(1, std::memory_order_relaxed);

        remember_input_timestamp(state, outbound.input_sequence, outbound.client_timestamp_ns);
        if (outbound.client_timestamp_ns != 0)
        {
            state.stats.latest_input_event_timestamp_ns.store(outbound.client_timestamp_ns, std::memory_order_relaxed);
        }
    }
    else
    {
        state.session.running.store(false, std::memory_order_release);
    }
    return ok;
}

bool client_send_selection_text(ClientState& state, uint16_t message_type, const char* text, size_t binary_size = 0) {
    const bool primary = message_type == WD_MSG_PRIMARY_SET;
    if ((message_type != WD_MSG_CLIPBOARD_SET && !primary) || !text)
    {
        return false;
    }

    const size_t text_len = binary_size ? binary_size : std::strlen(text);
    if (text_len > WD_SELECTION_MAX_TEXT_BYTES)
    {
        WD_LOG_ERROR("selection text too large: %zu bytes, max %u", text_len, WD_SELECTION_MAX_TEXT_BYTES);
        return false;
    }
    if (binary_size ? (primary || !wd_selection_is_png(text, text_len))
                    : !wd_selection_text_is_valid(reinterpret_cast<const uint8_t*>(text), static_cast<uint32_t>(text_len)))
    {
        WD_LOG_ERROR("selection text is not valid UTF-8");
        return false;
    }

    std::scoped_lock lock(state.selection_tx_mutex, state.session.selection_tcp_mutex);
    std::string&     deferred = deferred_selection_text(state, primary);
    deferred.assign(text, text_len);
    deferred_selection_valid(state, primary) = true;

    const ClientAsyncTcpSendResult result = flush_deferred_selection_locked(state, primary);
    if (result == ClientAsyncTcpSendResult::Failed)
    {
        return false;
    }
    if (result == ClientAsyncTcpSendResult::Backpressure)
    {
        WD_LOG_DEBUG("selection TCP queue pressure: deferred latest %s state bytes=%zu", primary ? "primary" : "clipboard", text_len);
    }
    return true;
}

static bool client_send_selection_request(ClientState& state, uint16_t message_type) {
    std::scoped_lock lock(state.selection_tx_mutex, state.session.selection_tcp_mutex);
    return queue_selection_request_locked(state, message_type) == ClientAsyncTcpSendResult::Queued;
}

static bool client_send_selection_action(ClientState& state, uint16_t message_type, const void* payload, uint32_t payload_size) {
    std::scoped_lock lock(state.selection_tx_mutex, state.session.selection_tcp_mutex);
    if (!client_tcp_channel_available(state, ClientTcpChannel::Selection))
    {
        return false;
    }

    if (message_type == WD_MSG_CLIPBOARD_PASTE || message_type == WD_MSG_PRIMARY_PASTE)
    {
        const bool                     primary      = message_type == WD_MSG_PRIMARY_PASTE;
        const ClientAsyncTcpSendResult flush_result = flush_deferred_selection_locked(state, primary);
        if (flush_result != ClientAsyncTcpSendResult::Queued)
        {
            return false;
        }
    }

    const ClientAsyncTcpSendResult result =
        client_try_send_tcp_message_queued(state, ClientTcpChannel::Selection, message_type, payload, payload_size);
    if (result == ClientAsyncTcpSendResult::Queued)
    {
        state.stats.tcp_selection_channel_tx.fetch_add(1, std::memory_order_relaxed);
        return true;
    }
    if (result == ClientAsyncTcpSendResult::Failed)
    {
        request_selection_transport_recovery_locked(state);
    }
    return false;
}

bool client_file_step(ClientState& state, const void* data, uint32_t size) {
    uint8_t  response[sizeof(wd_file_header) + WD_FILE_CHUNK];
    uint8_t  id;
    uint64_t token;
    {
        std::lock_guard<std::mutex> lock(state.config_mutex);
        id    = state.config.session_id;
        token = state.config.connection_token;
    }
    const uint32_t n = wd_file_step(state.file_transfer, id, token, data, size, response);
    return !n || client_send_selection_action(state, WD_MSG_FILE, response, n);
}

bool client_send_clipboard_png(ClientState& state, const char* data, size_t size) {
    return size && client_send_selection_text(state, WD_MSG_CLIPBOARD_SET, data, size);
}

bool client_send_clipboard_text(ClientState& state, const char* text) {
    return client_send_selection_text(state, WD_MSG_CLIPBOARD_SET, text);
}

bool client_send_primary_text(ClientState& state, const char* text) {
    return client_send_selection_text(state, WD_MSG_PRIMARY_SET, text);
}

bool client_send_clipboard_paste(ClientState& state) {
    return client_send_selection_action(state, WD_MSG_CLIPBOARD_PASTE, nullptr, 0);
}

bool client_send_primary_paste(ClientState& state, const wd_pointer_event_payload& pointer) {
    if (!wd_pointer_event_payload_is_valid(&pointer, sizeof(pointer)) || pointer.event_type != WD_POINTER_EVENT_BUTTON ||
        pointer.button != WD_INPUT_BUTTON_MIDDLE || pointer.button_state != WD_POINTER_BUTTON_PRESSED ||
        pointer.session_id != state.config.session_id || pointer.connection_token != state.config.connection_token)
    {
        return false;
    }
    return client_send_selection_action(state, WD_MSG_PRIMARY_PASTE, &pointer, sizeof(pointer));
}

bool client_request_server_selections(ClientState& state) {
    const bool clipboard_ok = client_send_selection_request(state, WD_MSG_CLIPBOARD_REQUEST);
    const bool primary_ok   = client_send_selection_request(state, WD_MSG_PRIMARY_REQUEST);
    return clipboard_ok && primary_ok;
}

bool client_send_launch_command(ClientState& state, const char* command) {
    if (!command || !client_tcp_channel_available(state, ClientTcpChannel::Control))
    {
        return false;
    }
    wd_launch_command_payload launch{};
    launch.session_id       = state.config.session_id;
    launch.connection_token = state.config.connection_token;
    if (std::strlen(command) >= sizeof(launch.command))
    {
        return false;
    }
    std::memcpy(launch.command, command, std::strlen(command) + 1);
    if (!wd_launch_command_payload_valid(&launch))
    {
        return false;
    }
    return client_send_tcp_message_queued(state, ClientTcpChannel::Control, WD_MSG_LAUNCH_COMMAND, &launch, sizeof(launch));
}

bool client_send_display_resize(ClientState& state, uint16_t width, uint16_t height) {
    if (!client_tcp_channel_available(state, ClientTcpChannel::Control) || width == 0 || height == 0)
    {
        return false;
    }

    wd_display_resize_payload resize{};
    resize.session_id       = state.config.session_id;
    resize.connection_token = state.config.connection_token;
    resize.width            = width;
    resize.height           = height;

    return client_send_tcp_message_queued(state, ClientTcpChannel::Control, WD_MSG_DISPLAY_RESIZE, &resize, sizeof(resize));
}

bool client_send_config_applied(ClientState& state, uint8_t session_id, uint64_t config_epoch) {
    if (!client_tcp_channel_available(state, ClientTcpChannel::Control) || session_id == 0 || config_epoch == 0)
    {
        return false;
    }

    wd_config_applied_payload applied{};
    applied.session_id = session_id;
    {
        std::lock_guard<std::mutex> lock(state.config_mutex);
        applied.connection_token = state.config.connection_token;
    }
    applied.config_epoch = config_epoch;
    return client_send_tcp_message_queued(state, ClientTcpChannel::Control, WD_MSG_CONFIG_APPLIED, &applied, sizeof(applied));
}

bool client_send_video_feedback(ClientState& state, uint32_t flags, uint16_t decode_queue_depth, uint16_t decode_queue_capacity) {
    if (!state.video_feedback_negotiated || flags == 0 || (flags & ~WD_VIDEO_FEEDBACK_FLAG_MASK) != 0)
    {
        return false;
    }
    wd_video_feedback_payload feedback{};
    {
        std::lock_guard<std::mutex> lock(state.config_mutex);
        feedback.session_id       = state.config.session_id;
        feedback.connection_token = state.config.connection_token;
    }
    {
        std::lock_guard<std::mutex> lock(state.remote_content_mutex);
        feedback.content_epoch = state.remote_content_epoch;
    }
    feedback.sequence = state.video_feedback_sequence.fetch_add(1, std::memory_order_relaxed) + 1;
    feedback.flags    = flags;
    {
        std::lock_guard<std::mutex> lock(state.session.video_decoder_mutex);
        feedback.decoder_phase = static_cast<uint8_t>(state.session.video_phase);
    }
    feedback.last_frame_id_rx        = state.stats.video_last_frame_id_rx.load(std::memory_order_relaxed);
    feedback.last_frame_id_decoded   = state.stats.video_last_frame_id_decoded.load(std::memory_order_relaxed);
    feedback.last_frame_id_presented = state.stats.video_last_frame_id_presented.load(std::memory_order_relaxed);
    feedback.decode_queue_depth      = decode_queue_depth;
    feedback.decode_queue_capacity   = decode_queue_capacity;
    {
        std::lock_guard<std::mutex> lock(state.video_frame_mutex);
        feedback.present_queue_depth    = static_cast<uint16_t>(std::min<size_t>(state.video_present_queue.size(), UINT16_MAX));
        feedback.present_queue_capacity = static_cast<uint16_t>(state.video_present_queue.capacity());
    }
    feedback.audio_sync_hold_ms = state.stats.audio_video_sync_hold_current_ms.load(std::memory_order_relaxed);
    return client_send_tcp_message_queued(state, ClientTcpChannel::Control, WD_MSG_VIDEO_FEEDBACK, &feedback, sizeof(feedback));
}

bool client_send_stats(ClientState& state, const wd_client_stats_payload& stats) {
    if (!client_tcp_channel_available(state, ClientTcpChannel::Control))
    {
        return false;
    }

    return client_send_tcp_message_queued(state, ClientTcpChannel::Control, WD_MSG_CLIENT_STATS, &stats, sizeof(stats));
}

bool client_flush_retransmit_requests(ClientState& state) {
    if (!client_tcp_channel_available(state, ClientTcpChannel::Control))
    {
        return false;
    }

    std::vector<wd_tile_repair_entry>     entries;
    wd_tile_repair_request_payload_header header{};
    {
        std::scoped_lock config_generation_retx_lock(state.config_mutex, state.generation_mutex, state.retx_mutex);
        if (state.retx_queue.empty()) [[likely]]
        {
            return true;
        }
        const uint64_t now_ns = wd_now_ns();
        if (state.retx_queue.next_ns() > now_ns)
        {
            return true;
        }
        header.session_id       = state.config.session_id;
        header.connection_token = state.config.connection_token;
        header.content_epoch    = state.retx_content_epoch;
        ensure_retransmit_tracking_locked(state, state.config.total_tiles);
        entries.reserve(std::min(state.retx_queue.size(), MAX_RETRANSMIT_ENTRIES_PER_MESSAGE));
        while (!state.retx_queue.empty() && state.retx_queue.next_ns() <= now_ns && entries.size() < MAX_RETRANSMIT_ENTRIES_PER_MESSAGE)
        {
            const uint16_t tile_id           = state.retx_queue.front();
            const uint64_t target_generation = state.retx_queued_generation[tile_id];
            if (target_generation == 0) [[unlikely]]
            {
                state.retx_queue.remove(tile_id);
                continue;
            }
            if (state.received_generation[tile_id] >= target_generation)
            {
                // Already queued for display. Keep tracking until SDL commits
                // the generation, without sending duplicates during a stall.
                state.retx_queue.schedule(tile_id, client_repair_deadline(now_ns, retransmit_request_interval_ns(state)));
                continue;
            }

            const uint64_t retry_ns = repair_retry_ns_locked(state, tile_id, target_generation);
            if (retry_ns > now_ns)
            {
                state.retx_queue.schedule(tile_id, retry_ns);
                continue;
            }

            // Keep the deadline independent of future summaries. A failed
            // control send terminates this session and resets its repair state.
            client_arm_repair_retry_locked(state, tile_id, now_ns, retransmit_request_interval_ns(state));
            state.retx_last_requested_generation[tile_id] = target_generation;
            state.retx_last_request_ns[tile_id]           = now_ns;

            wd_tile_repair_entry request{};
            request.tile_id              = tile_id;
            request.requested_generation = target_generation;
            entries.push_back(request);
        }
    }

    if (entries.empty())
    {
        return true;
    }

    header.request_count = static_cast<uint16_t>(entries.size());

    const size_t payload_size = sizeof(header) + entries.size() * sizeof(wd_tile_repair_entry);

    std::vector<uint8_t> payload(payload_size);

    std::memcpy(payload.data(), &header, sizeof(header));
    payload.resize(sizeof(header) + wd_generation_pack(payload.data() + sizeof(header), entries.data(), entries.size()));

    const bool ok = client_send_tcp_message_queued(state, ClientTcpChannel::Control, WD_MSG_TILE_REPAIR_REQUEST, payload.data(),
                                                   static_cast<uint32_t>(payload.size()));

    if (!ok)
    {
        return false;
    }

    state.stats.tcp_retx_requests_tx.fetch_add(1, std::memory_order_relaxed);
    return true;
}

#if WD_SECURITY_BACKEND_BUILT
bool client_open_secure_tile(ClientState& state, int fd, const wd_endpoint& source, uint8_t* wire, size_t bytes, const uint8_t*& plaintext,
                             size_t& plaintext_size) {
    auto&                   s = *state.session.secure;
    wd_security_tile_packet packet{};
    if (wd_security_tile_open(secure_path(s, 0), fd, &source, wire, bytes, &packet, wd_now_ns() / WD_NSEC_PER_MSEC))
        return false;
    plaintext      = packet.plaintext;
    plaintext_size = packet.size;
    return true;
}
#endif

} // namespace waydisplay
