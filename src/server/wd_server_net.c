#define _GNU_SOURCE
#include "waydisplay/wd_file.h"
#include "waydisplay/wd_endpoint.h"
#include "waydisplay/wd_generation.h"

#include "waydisplay/wd_lock_trace.h"
#include "waydisplay/wd_branch.h"
#include "waydisplay/wd_eventfd.h"
#include "waydisplay/wd_input.h"
#include "waydisplay/wd_media_clock.h"
#include "waydisplay/wd_net.h"
#include "waydisplay/wd_protocol_dispatch.h"
#include "waydisplay/wd_tcp_connect.h"
#include "waydisplay/wd_time.h"
#include "video_codec_policy.h"
#include "wd_async_tcp.h"
#include "wd_async_udp.h"
#include "wd_audio_stream.h"
#include "wd_channel_binding.h"
#include "wd_connection_admission.h"
#include "wd_connection_identity.h"
#include "wd_dirty_region_scheduler.h"
#include "wd_server_internal.h"
#include "wd_video_encoder.h"
#if WD_SECURITY_BACKEND_BUILT
#include "../security/wd_security_probe.h"
#include "wd_secure_admission.h"

#include <sys/eventfd.h>
#endif

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <limits.h>
#include <netinet/ip.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>
#include <xf86drm.h>

static const char* wd_video_mode_name(uint8_t mode) {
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

static const char* wd_video_codec_name(uint32_t codec) {
    switch (codec)
    {
    case WD_VIDEO_CODEC_H264:
        return "h264";
    case WD_VIDEO_CODEC_H265:
        return "h265";
    case WD_VIDEO_CODEC_AV1:
        return "av1";
    default:
        return "none";
    }
}

static void wd_format_sockaddr_in(const struct wd_endpoint* addr, char* buf, size_t buf_size) {
    char ip[INET6_ADDRSTRLEN];

    if (!addr || !buf || buf_size == 0)
    {
        return;
    }

    if (!wd_endpoint_ip(addr, ip, sizeof(ip)))
    {
        snprintf(buf, buf_size, "<invalid>:%u", (unsigned)ntohs(addr->sin_port));
        return;
    }

    snprintf(buf, buf_size, addr->sin_family == AF_INET6 ? "[%s]:%u" : "%s:%u", ip, (unsigned)ntohs(addr->sin_port));
}

static void wd_format_socket_endpoint(int fd, bool peer, char* buf, size_t buf_size) {
    struct wd_endpoint addr;
    socklen_t          addr_len = sizeof(addr);

    if (!buf || buf_size == 0)
    {
        return;
    }

    snprintf(buf, buf_size, "unavailable");

    if (fd < 0)
    {
        snprintf(buf, buf_size, "closed");
        return;
    }

    memset(&addr, 0, sizeof(addr));
    if ((peer ? getpeername(fd, (struct sockaddr*)&addr, &addr_len) : getsockname(fd, (struct sockaddr*)&addr, &addr_len)) != 0)
    {
        snprintf(buf, buf_size, "unavailable:%s", strerror(errno));
        return;
    }

    if (!wd_endpoint_len(&addr))
    {
        snprintf(buf, buf_size, "non-ipv4");
        return;
    }

    wd_format_sockaddr_in(&addr, buf, buf_size);
}

static void wd_log_tcp_channel_endpoint(const char* channel, int fd) {
    char local[64];
    char remote[64];

    wd_format_socket_endpoint(fd, false, local, sizeof(local));
    wd_format_socket_endpoint(fd, true, remote, sizeof(remote));
    WD_LOG_INFO("%s TCP channel connected local=%s remote=%s", channel, local, remote);
}

static void wd_log_tcp_reader_failure(const char* channel, int fd, enum wd_tcp_reader_status status, const struct wd_tcp_reader* reader) {
    struct wd_tcp_reader_failure failure;
    int                          socket_error      = 0;
    socklen_t                    socket_error_size = sizeof(socket_error);
    char                         local[64];
    char                         remote[64];

    wd_tcp_reader_get_failure(reader, &failure);
    if (fd < 0 || getsockopt(fd, SOL_SOCKET, SO_ERROR, &socket_error, &socket_error_size) != 0)
    {
        socket_error = 0;
    }
    wd_format_socket_endpoint(fd, false, local, sizeof(local));
    wd_format_socket_endpoint(fd, true, remote, sizeof(remote));

    WD_LOG_WARN("%s TCP receive failed status=%s(%u) stage=%s errno=%d(%s) so_error=%d(%s) fd=%d local=%s remote=%s "
                "header=%zu/%u payload=%u/%u message=%s(%u)",
                channel ? channel : "unknown", wd_tcp_reader_status_name(status), (unsigned)status,
                wd_tcp_reader_failure_stage_name(failure.stage), failure.sys_errno,
                failure.sys_errno ? strerror(failure.sys_errno) : "none", socket_error, socket_error ? strerror(socket_error) : "none", fd,
                local, remote, failure.header_received, (unsigned)WD_TCP_HEADER_WIRE_SIZE, failure.payload_received, failure.payload_size,
                failure.header_decoded ? wd_protocol_message_name(failure.message_type) : "undecoded", failure.message_type);
}

static bool wd_server_negotiation_should_continue(void* user_data) {
    struct wd_server* server = user_data;
    return server && wd_net_run_state_is_running(&server->net.run_state);
}

static bool wd_server_negotiation_active(struct wd_server* server, uint64_t absolute_deadline_ns) {
    return wd_server_negotiation_should_continue(server) && (absolute_deadline_ns == 0 || wd_now_ns() < absolute_deadline_ns);
}

static enum wd_tcp_reader_status wd_wait_server_negotiation_message(struct wd_server* server, int tcp_fd, struct wd_tcp_reader* reader,
                                                                    uint64_t absolute_deadline_ns, struct wd_tcp_message* message) {
    return wd_tcp_reader_wait_for_message(reader, tcp_fd, (uint64_t)WD_TCP_HANDSHAKE_TIMEOUT_MS * WD_NSEC_PER_MSEC,
                                          WD_TCP_NEGOTIATION_FRAME_MAX_LIFETIME_NS, absolute_deadline_ns, WD_TCP_NEGOTIATION_POLL_SLICE_MS,
                                          wd_server_negotiation_should_continue, server, message);
}

struct wd_initial_admission {
    int                            fd;
    struct wd_endpoint             peer;
    struct wd_client_hello_payload hello;
};

static bool wd_admit_client_hello(void* context, int fd, const struct wd_endpoint* peer, const struct wd_tcp_message* message) {
    struct wd_initial_admission* initial = context;
    if (initial->fd >= 0 || message->message_type != WD_MSG_CLIENT_HELLO || message->payload_size != sizeof(initial->hello) ||
        !wd_protocol_message_allowed(message->message_type, WD_PROTOCOL_CHANNEL_CONTROL, WD_PROTOCOL_PHASE_NEGOTIATION,
                                     WD_PROTOCOL_CLIENT_TO_SERVER, message->payload_size))
    {
        return false;
    }
    struct wd_client_hello_payload hello;
    memcpy(&hello, message->payload, sizeof(hello));
    if (!wd_client_hello_payload_is_valid(&hello, sizeof(hello)) || hello.client_udp_port == 0)
    {
        return false;
    }
    initial->fd    = fd;
    initial->peer  = *peer;
    initial->hello = hello;
    return true;
}

static bool wd_receive_client_negotiation_message(struct wd_server* server, int tcp_fd, struct wd_tcp_reader* reader,
                                                  uint64_t absolute_deadline_ns, struct wd_tcp_message* message) {
    if (!message)
    {
        return false;
    }
    memset(message, 0, sizeof(*message));
    const enum wd_tcp_reader_status status = wd_wait_server_negotiation_message(server, tcp_fd, reader, absolute_deadline_ns, message);
    if (status != WD_TCP_READER_MESSAGE)
    {
        WD_LOG_WARN("control negotiation receive ended status=%d", (int)status);
        return false;
    }
    if (!wd_protocol_message_allowed(message->message_type, WD_PROTOCOL_CHANNEL_CONTROL, WD_PROTOCOL_PHASE_NEGOTIATION,
                                     WD_PROTOCOL_CLIENT_TO_SERVER, message->payload_size))
    {
        WD_LOG_WARN("rejected client negotiation message=%s(%u) size=%u", wd_protocol_message_name(message->message_type),
                    message->message_type, message->payload_size);
        wd_tcp_message_release(message);
        return false;
    }
    return true;
}

static uint64_t wd_clamp_u64(uint64_t value, uint64_t min_value, uint64_t max_value) {
    if (value < min_value)
    {
        return min_value;
    }
    if (value > max_value)
    {
        return max_value;
    }
    return value;
}

static uint16_t wd_ns_to_ms_ceil_u16(uint64_t ns) {
    uint64_t ms = (ns + 999999ull) / 1000000ull;
    if (ms > UINT16_MAX)
    {
        return UINT16_MAX;
    }
    return (uint16_t)ms;
}

static void wd_net_set_link_profile_defaults(struct wd_net_state* net) {
    if (!net)
    {
        return;
    }

    net->link_rtt_ns                    = WD_LINK_RTT_DEFAULT_NS;
    net->link_jitter_ns                 = 0;
    net->summary_retransmit_grace_ns    = WD_LINK_SUMMARY_GRACE_DEFAULT_NS;
    net->retransmit_request_interval_ns = WD_LINK_RETRANSMIT_REQUEST_INTERVAL_DEFAULT_NS;
    net->retransmit_inflight_grace_ns   = WD_LINK_RETRANSMIT_INFLIGHT_DEFAULT_NS;
    net->tile_reassembly_timeout_ns     = WD_LINK_TILE_REASSEMBLY_DEFAULT_NS;
    net->active_summary_interval_ns     = WD_LINK_ACTIVE_SUMMARY_INTERVAL_DEFAULT_NS;
    net->clean_summary_interval_ns      = WD_LINK_CLEAN_SUMMARY_INTERVAL_DEFAULT_NS;
}

struct wd_negotiation_snapshot {
    uint32_t width;
    uint32_t height;
    uint16_t refresh_hz;
};

static void wd_server_rollback_failed_negotiation(struct wd_server* server, const struct wd_negotiation_snapshot* snapshot) {
    if (!server || !snapshot)
    {
        return;
    }

    struct wd_net_state* net = &server->net;
    pthread_mutex_lock(&net->lock);
    net->video_stream_negotiated   = false;
    net->video_feedback_negotiated = false;
    net->video_codecs              = 0;
    net->video_transport           = 0;
    net->audio_stream_negotiated   = false;
    net->audio_codec               = 0;
    net->audio_transport           = 0;
    net->audio_channels            = 0;
    net->audio_target_latency_ms   = 0;
    net->audio_bitrate             = 0;
    net->udp_payload_target        = WD_UDP_PAYLOAD_TARGET;
    wd_net_set_link_profile_defaults(net);
    wd_stream_policy_set_defaults(&net->stream_policy);
    pthread_mutex_unlock(&net->lock);

    if (wd_net_run_state_is_running(&net->run_state) &&
        !wd_server_request_display_mode(server, snapshot->width, snapshot->height, snapshot->refresh_hz))
    {
        WD_LOG_WARN("failed to restore display mode %ux%u@%uHz after negotiation failure", snapshot->width, snapshot->height,
                    snapshot->refresh_hz);
    }
}

static uint64_t wd_net_estimate_summary_frame_bytes(const struct wd_server* server) {
    if (!server || server->total_tiles == 0)
    {
        return WD_TCP_HEADER_WIRE_SIZE + sizeof(struct wd_tile_summary_payload_header);
    }

    return (uint64_t)WD_TCP_HEADER_WIRE_SIZE + (uint64_t)sizeof(struct wd_tile_summary_payload_header) +
           (uint64_t)server->total_tiles * (uint64_t)sizeof(struct wd_tile_generation_entry);
}

static uint64_t wd_net_summary_budget_interval_ns(const struct wd_server* server, uint64_t base_interval_ns) {
    if (!server)
    {
        return base_interval_ns;
    }

    const struct wd_net_state* net  = &server->net;
    uint64_t                   rate = net->stream_policy.control_bytes_per_second;
    if (rate == 0)
    {
        return base_interval_ns;
    }

    uint64_t summary_budget_bytes_per_second = (rate * (uint64_t)WD_LINK_SUMMARY_BUDGET_PERCENT) / 100ull;
    if (summary_budget_bytes_per_second == 0)
    {
        return WD_LINK_ACTIVE_SUMMARY_INTERVAL_MAX_NS;
    }

    uint64_t summary_frame_bytes = wd_net_estimate_summary_frame_bytes(server);
    uint64_t interval_ns =
        (summary_frame_bytes * WD_NSEC_PER_SEC + summary_budget_bytes_per_second - 1ull) / summary_budget_bytes_per_second;

    if (interval_ns < base_interval_ns)
    {
        interval_ns = base_interval_ns;
    }

    return wd_clamp_u64(interval_ns, WD_LINK_ACTIVE_SUMMARY_INTERVAL_MIN_NS, WD_LINK_ACTIVE_SUMMARY_INTERVAL_MAX_NS);
}

static void wd_net_update_summary_cadence_for_budget(struct wd_server* server) {
    if (!server)
    {
        return;
    }

    struct wd_net_state* net         = &server->net;
    uint64_t             base_active = wd_clamp_u64(net->link_rtt_ns / WD_LINK_PROFILE_ACTIVE_SUMMARY_RTT_DIVISOR,
                                                    WD_LINK_ACTIVE_SUMMARY_INTERVAL_MIN_NS, WD_LINK_ACTIVE_SUMMARY_INTERVAL_MAX_NS);
    uint64_t             active      = wd_net_summary_budget_interval_ns(server, base_active);
    uint64_t base_clean = wd_clamp_u64(net->link_rtt_ns / WD_LINK_PROFILE_CLEAN_SUMMARY_RTT_DIVISOR, WD_LINK_CLEAN_SUMMARY_INTERVAL_MIN_NS,
                                       WD_LINK_CLEAN_SUMMARY_INTERVAL_MAX_NS);
    uint64_t clean      = base_clean;
    if (active > clean / WD_LINK_PROFILE_CLEAN_TO_ACTIVE_MULTIPLIER)
    {
        clean = active * WD_LINK_PROFILE_CLEAN_TO_ACTIVE_MULTIPLIER;
    }

    net->active_summary_interval_ns = wd_clamp_u64(active, WD_LINK_ACTIVE_SUMMARY_INTERVAL_MIN_NS, WD_LINK_ACTIVE_SUMMARY_INTERVAL_MAX_NS);
    net->clean_summary_interval_ns  = wd_clamp_u64(clean, WD_LINK_CLEAN_SUMMARY_INTERVAL_MIN_NS, WD_LINK_CLEAN_SUMMARY_INTERVAL_MAX_NS);
}

static void wd_net_derive_link_profile(struct wd_net_state* net, uint64_t measured_rtt_ns, uint64_t measured_jitter_ns) {
    if (!net)
    {
        return;
    }

    const uint64_t rtt_ns =
        wd_clamp_u64(measured_rtt_ns ? measured_rtt_ns : WD_LINK_RTT_DEFAULT_NS, WD_LINK_RTT_MIN_NS, WD_LINK_RTT_MAX_NS);
    const uint64_t jitter_ns = wd_clamp_u64(measured_jitter_ns, 0, WD_LINK_RTT_MAX_NS / WD_LINK_JITTER_MAX_RTT_DIVISOR);

    net->link_rtt_ns    = rtt_ns;
    net->link_jitter_ns = jitter_ns;

    net->summary_retransmit_grace_ns =
        wd_clamp_u64(rtt_ns + WD_LINK_PROFILE_JITTER_MULTIPLIER * jitter_ns + WD_LINK_PROFILE_SUMMARY_MARGIN_NS,
                     WD_LINK_SUMMARY_GRACE_MIN_NS, WD_LINK_SUMMARY_GRACE_MAX_NS);
    net->retransmit_request_interval_ns =
        wd_clamp_u64(rtt_ns + WD_LINK_PROFILE_JITTER_MULTIPLIER * jitter_ns + WD_LINK_PROFILE_RETRANSMIT_MARGIN_NS,
                     WD_LINK_RETRANSMIT_REQUEST_INTERVAL_MIN_NS, WD_LINK_RETRANSMIT_REQUEST_INTERVAL_MAX_NS);
    net->retransmit_inflight_grace_ns =
        wd_clamp_u64(rtt_ns + WD_LINK_PROFILE_JITTER_MULTIPLIER * jitter_ns + WD_LINK_PROFILE_RETRANSMIT_MARGIN_NS,
                     WD_LINK_RETRANSMIT_INFLIGHT_MIN_NS, WD_LINK_RETRANSMIT_INFLIGHT_MAX_NS);
    net->tile_reassembly_timeout_ns = wd_clamp_u64(rtt_ns / WD_LINK_PROFILE_REASSEMBLY_RTT_DIVISOR +
                                                       WD_LINK_PROFILE_JITTER_MULTIPLIER * jitter_ns + WD_LINK_PROFILE_REASSEMBLY_MARGIN_NS,
                                                   WD_LINK_TILE_REASSEMBLY_DEFAULT_NS, WD_LINK_TILE_REASSEMBLY_MAX_NS);
    net->active_summary_interval_ns = wd_clamp_u64(rtt_ns / WD_LINK_PROFILE_ACTIVE_SUMMARY_RTT_DIVISOR,
                                                   WD_LINK_ACTIVE_SUMMARY_INTERVAL_MIN_NS, WD_LINK_ACTIVE_SUMMARY_INTERVAL_MAX_NS);
    net->clean_summary_interval_ns = wd_clamp_u64(rtt_ns / WD_LINK_PROFILE_CLEAN_SUMMARY_RTT_DIVISOR, WD_LINK_CLEAN_SUMMARY_INTERVAL_MIN_NS,
                                                  WD_LINK_CLEAN_SUMMARY_INTERVAL_MAX_NS);
}

static void wd_close_fd(int* fd) {
    if (fd && *fd >= 0)
    {
        close(*fd);
        *fd = -1;
    }
}

static void wd_set_socket_timeout_ms(int fd, int optname, long timeout_ms) {
    struct timeval tv;

    memset(&tv, 0, sizeof(tv));

    if (timeout_ms > 0)
    {
        tv.tv_sec  = timeout_ms / 1000L;
        tv.tv_usec = (timeout_ms % 1000L) * 1000L;
    }

    (void)setsockopt(fd, SOL_SOCKET, optname, &tv, sizeof(tv));
}

static void wd_configure_accepted_tcp_socket(int tcp_fd) {
    int yes = 1;

    (void)setsockopt(tcp_fd, SOL_SOCKET, SO_KEEPALIVE, &yes, sizeof(yes));

    wd_set_socket_timeout_ms(tcp_fd, SO_RCVTIMEO, WD_TCP_HANDSHAKE_TIMEOUT_MS);
    wd_set_socket_timeout_ms(tcp_fd, SO_SNDTIMEO, WD_TCP_CONNECTED_SEND_TIMEOUT_MS);
}

static void wd_clear_tcp_receive_timeout(int tcp_fd) {
    wd_set_socket_timeout_ms(tcp_fd, SO_RCVTIMEO, 0);
}

static void wd_net_publish_startup_result(struct wd_net_state* net, enum wd_net_startup_state state,
                                          enum wd_net_listener_stage failed_stage, int error_code) {
    pthread_mutex_lock(&net->lock);
    net->startup_state        = state;
    net->startup_failed_stage = failed_stage;
    net->startup_error        = error_code;
    if (state == WD_NET_STARTUP_FAILED)
    {
        wd_net_run_state_set(&net->run_state, false);
        pthread_cond_broadcast(&net->display_resize_cond);
    }
    pthread_cond_broadcast(&net->startup_cond);
    pthread_mutex_unlock(&net->lock);
}

bool wd_net_wait_until_ready(struct wd_server* server) {
    if (!server)
    {
        return false;
    }

    struct wd_net_state* net = &server->net;
    pthread_mutex_lock(&net->lock);
    while (net->startup_state == WD_NET_STARTUP_PENDING)
    {
        pthread_cond_wait(&net->startup_cond, &net->lock);
    }
    const bool ready = net->startup_state == WD_NET_STARTUP_READY;
    if (!ready)
    {
        WD_LOG_ERROR("network startup failed during %s: %s", wd_net_listener_stage_name(net->startup_failed_stage),
                     strerror(net->startup_error));
    }
    pthread_mutex_unlock(&net->lock);
    return ready;
}

static bool wd_server_create_session_tcp_senders(struct wd_async_tcp_sender** out_control_tx, struct wd_async_tcp_sender** out_selection_tx,
                                                 struct wd_async_tcp_sender** out_video_tx) {
    struct wd_async_tcp_sender* control_tx   = NULL;
    struct wd_async_tcp_sender* selection_tx = NULL;
    struct wd_async_tcp_sender* video_tx     = NULL;

    if (!out_control_tx || !out_selection_tx || !out_video_tx)
    {
        return false;
    }
    *out_control_tx   = NULL;
    *out_selection_tx = NULL;
    *out_video_tx     = NULL;

    if (!wd_async_tcp_sender_create(&control_tx, WD_SERVER_CONTROL_TX_RING_ENTRIES) ||
        !wd_async_tcp_sender_create(&selection_tx, WD_SERVER_CONTROL_TX_RING_ENTRIES) ||
        !wd_async_tcp_sender_create(&video_tx, WD_SERVER_VIDEO_TX_RING_ENTRIES))
    {
        wd_async_tcp_sender_destroy(control_tx);
        wd_async_tcp_sender_destroy(selection_tx);
        wd_async_tcp_sender_destroy(video_tx);
        return false;
    }

    wd_async_tcp_sender_set_max_pending_bytes(control_tx, WD_SERVER_CONTROL_TX_PENDING_BYTES);
    wd_async_tcp_sender_set_max_pending_bytes(selection_tx, WD_SERVER_CONTROL_TX_PENDING_BYTES);
    wd_async_tcp_sender_set_max_pending_bytes(video_tx, WD_SERVER_VIDEO_TX_PENDING_BYTES);
    *out_control_tx   = control_tx;
    *out_selection_tx = selection_tx;
    *out_video_tx     = video_tx;
    return true;
}

static bool wd_server_rotate_session_tcp_senders(struct wd_server* server) {
    struct wd_async_tcp_sender* replacement_control_tx   = NULL;
    struct wd_async_tcp_sender* replacement_selection_tx = NULL;
    struct wd_async_tcp_sender* replacement_video_tx     = NULL;
    if (!server || !wd_server_create_session_tcp_senders(&replacement_control_tx, &replacement_selection_tx, &replacement_video_tx))
    {
        return false;
    }

    struct wd_net_state* net = &server->net;
    pthread_mutex_lock(&net->lock);
    struct wd_async_tcp_sender* retired_control_tx   = net->control_tx;
    struct wd_async_tcp_sender* retired_selection_tx = net->selection_tx;
    struct wd_async_tcp_sender* retired_video_tx     = net->video_tx;
    net->control_tx                                  = replacement_control_tx;
    net->selection_tx                                = replacement_selection_tx;
    net->video_tx                                    = replacement_video_tx;

    /* Sender counters are local to the io_uring instance. A fresh session
     * must never compare a new sender against counters sampled from the
     * retired connection. */
    net->control_tx_transport_failed_seen   = 0;
    net->control_tx_queued_seen             = 0;
    net->control_tx_completed_seen          = 0;
    net->control_tx_partial_seen            = 0;
    net->control_tx_overflow_seen           = 0;
    net->selection_tx_transport_failed_seen = 0;
    net->selection_tx_queued_seen           = 0;
    net->selection_tx_completed_seen        = 0;
    net->selection_tx_partial_seen          = 0;
    net->selection_tx_overflow_seen         = 0;
    net->video_tx_transport_failed_seen     = 0;

    /* Sender completion callbacks run under net->lock during normal reaping.
     * Preserve that contract while retiring the old session: callbacks may
     * update summary accounting even though their connection epoch is stale.
     * The old descriptors are still open here, so cancellation/shutdown also
     * completes before those descriptor numbers can be reused. */
    wd_async_tcp_sender_destroy(retired_control_tx);
    wd_async_tcp_sender_destroy(retired_selection_tx);
    wd_async_tcp_sender_destroy(retired_video_tx);
    pthread_mutex_unlock(&net->lock);
    return true;
}

static bool wd_server_rotate_selection_tcp_sender(struct wd_server* server) {
    if (!server)
    {
        return false;
    }

    struct wd_async_tcp_sender* replacement_selection_tx = NULL;
    if (!wd_async_tcp_sender_create(&replacement_selection_tx, WD_SERVER_CONTROL_TX_RING_ENTRIES))
    {
        return false;
    }
    wd_async_tcp_sender_set_max_pending_bytes(replacement_selection_tx, WD_SERVER_CONTROL_TX_PENDING_BYTES);

    struct wd_net_state* net = &server->net;
    pthread_mutex_lock(&net->lock);
    struct wd_async_tcp_sender* retired_selection_tx = net->selection_tx;
    net->selection_tx                                = replacement_selection_tx;

    /* Selection-channel recovery creates a new transport lifetime inside the
     * same display session. The sender's counters and socket pin are tied to
     * the retired transport, so reset the sampled baselines together with the
     * sender before a replacement fd can be published. */
    net->selection_tx_transport_failed_seen = 0;
    net->selection_tx_queued_seen           = 0;
    net->selection_tx_completed_seen        = 0;
    net->selection_tx_partial_seen          = 0;
    net->selection_tx_overflow_seen         = 0;

    /* Keep destruction under net->lock for the same reason as full-session
     * sender rotation: completion callbacks are normally reaped under this
     * lock and the retired socket pin must be gone before an fd number can be
     * rebound to the replacement channel. */
    wd_async_tcp_sender_destroy(retired_selection_tx);
    pthread_mutex_unlock(&net->lock);
    return true;
}

static bool wd_net_init_transport(struct wd_net_state* net, enum wd_security_policy policy) {
#if WD_SECURITY_BACKEND_BUILT
    if (policy == WD_SECURITY_POLICY_LITE)
    {
        net->lite = wd_lite_server_create();
        if (!net->lite)
        {
            WD_LOG_ERROR("could not load lite password verifier. Run waydisplay-security set-password");
            return false;
        }
    }
#endif
    if (policy == WD_SECURITY_POLICY_OFF || net->lite)
    {
        return wd_server_create_session_tcp_senders(&net->control_tx, &net->selection_tx, &net->video_tx) &&
               wd_async_udp_sender_create(&net->udp_tx, WD_SERVER_UDP_TX_RING_ENTRIES);
    }
#if WD_SECURITY_BACKEND_BUILT
    if (policy == WD_SECURITY_POLICY_REQUIRED)
    {
        int rc = wd_security_runtime_server_create(&net->security);
        if (rc)
        {
            WD_LOG_ERROR("could not load the server identity and password verifier: %s", strerror(-rc));
            return false;
        }
        rc = wd_security_session_registry_create(&net->secure_registry, NULL, NULL);
        if (rc)
        {
            WD_LOG_ERROR("could not initialize the secure server session registry: %s", strerror(-rc));
            return false;
        }
        net->secure_wake_fd = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
        if (net->secure_wake_fd < 0)
        {
            WD_LOG_ERROR("could not create the secure server wake eventfd: %s", strerror(errno));
            return false;
        }
        return wd_async_udp_sender_create(&net->udp_tx, WD_SERVER_UDP_TX_RING_ENTRIES);
    }
#endif
    return false;
}
static void wd_net_destroy_security(struct wd_net_state* net) {
#if WD_SECURITY_BACKEND_BUILT
    wd_lite_destroy(net->lite);
    net->lite = NULL;
    wd_security_session_registry_destroy(net->secure_registry);
    wd_security_runtime_destroy(net->security);
    wd_close_fd(&net->secure_wake_fd);
#else
    (void)net;
#endif
}

bool wd_net_init(struct wd_server* server, uint16_t tcp_port, uint16_t udp_port, struct wd_endpoint listen_address,
                 enum wd_security_policy security_policy) {
    struct wd_net_state* net = &server->net;

    memset(net, 0, sizeof(*net));
    atomic_init(&net->launch_command_pending, false);
    atomic_init(&net->display_resize_pending, false);
    net->secure_wake_fd = -1;

    if (pthread_mutex_init(&net->lock, NULL) != 0)
    {
        return false;
    }
    wd_trace_register(WD_LOCK_NETWORK, &net->lock);

    if (pthread_cond_init(&net->display_resize_cond, NULL) != 0)
    {
        pthread_mutex_destroy(&net->lock);
        return false;
    }

    if (pthread_cond_init(&net->startup_cond, NULL) != 0)
    {
        pthread_cond_destroy(&net->display_resize_cond);
        pthread_mutex_destroy(&net->lock);
        return false;
    }

    if (pthread_cond_init(&net->encoder_idle_cond, NULL) != 0)
    {
        pthread_cond_destroy(&net->startup_cond);
        pthread_cond_destroy(&net->display_resize_cond);
        pthread_mutex_destroy(&net->lock);
        return false;
    }

    if (pthread_mutex_init(&net->video_encoder_lock, NULL) != 0)
    {
        pthread_cond_destroy(&net->encoder_idle_cond);
        pthread_cond_destroy(&net->startup_cond);
        pthread_cond_destroy(&net->display_resize_cond);
        pthread_mutex_destroy(&net->lock);
        return false;
    }
    wd_trace_register(WD_LOCK_VIDEO_ENCODER, &net->video_encoder_lock);

    wd_net_run_state_init(&net->run_state, true);
    net->startup_state                   = WD_NET_STARTUP_PENDING;
    net->startup_failed_stage            = WD_NET_LISTENER_STAGE_NONE;
    net->startup_error                   = 0;
    net->listen_address                  = listen_address;
    net->tcp_port                        = tcp_port;
    net->tcp_fd                          = -1;
    net->input_tcp_fd                    = -1;
    net->selection_tcp_fd                = -1;
    net->video_tcp_fd                    = -1;
    net->audio_tcp_fd                    = -1;
    net->listen_fd                       = -1;
    net->control_tx                      = NULL;
    net->selection_tx                    = NULL;
    net->video_tx                        = NULL;
    net->udp_tx                          = NULL;
    net->video_encoder                   = NULL;
    net->audio_stream                    = NULL;
    net->udp_fd                          = -1;
    net->session_id                      = 0;
    net->connection_token                = 0;
    net->udp_port                        = udp_port;
    net->dirty_region_cursor             = 0;
    net->dirty_regions                   = calloc(server->total_tiles, sizeof(*net->dirty_regions));
    net->dirty_region_queued             = calloc(server->total_tiles, sizeof(*net->dirty_region_queued));
    net->dirty_region_enqueued_ns        = calloc(server->total_tiles, sizeof(*net->dirty_region_enqueued_ns));
    net->dirty_region_count              = 0;
    net->dirty_epochs                    = calloc(server->total_tiles, sizeof(*net->dirty_epochs));
    net->dirty_queue                     = calloc(server->total_tiles, sizeof(*net->dirty_queue));
    net->dirty_queued                    = calloc(server->total_tiles, sizeof(*net->dirty_queued));
    net->dirty_queue_enqueued_ns         = calloc(server->total_tiles, sizeof(*net->dirty_queue_enqueued_ns));
    net->retransmit_queue                = calloc(server->total_tiles, sizeof(*net->retransmit_queue));
    net->retransmit_queued               = calloc(server->total_tiles, sizeof(*net->retransmit_queued));
    net->retransmit_queue_enqueued_ns    = calloc(server->total_tiles, sizeof(*net->retransmit_queue_enqueued_ns));
    net->retransmit_requested_generation = calloc(server->total_tiles, sizeof(*net->retransmit_requested_generation));
    net->summary_dirty_tiles             = calloc(server->total_tiles, sizeof(*net->summary_dirty_tiles));
    net->summary_dirty_queue             = calloc(server->total_tiles, sizeof(*net->summary_dirty_queue));
    const bool async_transport_ready     = wd_net_init_transport(net, security_policy);
    if (!wd_video_encoder_create(&net->video_encoder, server->video_encoder_backend))
    {
        net->video_encoder = NULL;
    }
    else
    {
        const int renderer_fd = wlr_renderer_get_drm_fd(server->renderer);
        char* render_node = renderer_fd >= 0 ? drmGetRenderDeviceNameFromFd(renderer_fd) : NULL;
        if (render_node)
        {
            wd_video_encoder_set_render_node(net->video_encoder, render_node);
            WD_LOG_DEBUG("video encoder renderer render node: %s", render_node);
            free(render_node);
        }
    }
    if (!wd_audio_stream_create(&net->audio_stream))
    {
        net->audio_stream = NULL;
    }
    if (!net->dirty_regions || !net->dirty_region_queued || !net->dirty_region_enqueued_ns || !net->dirty_epochs || !net->dirty_queue ||
        !net->dirty_queued || !net->dirty_queue_enqueued_ns || !net->retransmit_queue || !net->retransmit_queued ||
        !net->retransmit_queue_enqueued_ns || !net->retransmit_requested_generation || !net->summary_dirty_tiles ||
        !net->summary_dirty_queue || !async_transport_ready)
    {
        free(net->dirty_regions);
        free(net->dirty_region_queued);
        free(net->dirty_region_enqueued_ns);
        free(net->dirty_epochs);
        free(net->dirty_queue);
        free(net->dirty_queued);
        free(net->dirty_queue_enqueued_ns);
        free(net->retransmit_queue);
        free(net->retransmit_queued);
        free(net->retransmit_queue_enqueued_ns);
        free(net->retransmit_requested_generation);
        free(net->summary_dirty_tiles);
        free(net->summary_dirty_queue);
        wd_async_tcp_sender_destroy(net->control_tx);
        wd_async_tcp_sender_destroy(net->selection_tx);
        wd_async_tcp_sender_destroy(net->video_tx);
        wd_async_udp_sender_destroy(net->udp_tx);
        wd_net_destroy_security(net);
        wd_video_encoder_destroy(net->video_encoder);
        wd_audio_stream_destroy(net->audio_stream);
        pthread_mutex_destroy(&net->video_encoder_lock);
        net->control_tx                      = NULL;
        net->selection_tx                    = NULL;
        net->video_tx                        = NULL;
        net->udp_tx                          = NULL;
        net->video_encoder                   = NULL;
        net->audio_stream                    = NULL;
        net->dirty_regions                   = NULL;
        net->dirty_region_queued             = NULL;
        net->dirty_region_enqueued_ns        = NULL;
        net->dirty_region_count              = 0;
        net->dirty_epochs                    = NULL;
        net->dirty_queue                     = NULL;
        net->dirty_queued                    = NULL;
        net->dirty_queue_enqueued_ns         = NULL;
        net->retransmit_queue                = NULL;
        net->retransmit_queued               = NULL;
        net->retransmit_queue_enqueued_ns    = NULL;
        net->retransmit_requested_generation = NULL;
        net->summary_dirty_tiles             = NULL;
        net->summary_dirty_queue             = NULL;
        pthread_cond_destroy(&net->encoder_idle_cond);
        pthread_cond_destroy(&net->startup_cond);
        pthread_cond_destroy(&net->display_resize_cond);
        pthread_mutex_destroy(&net->lock);
        return false;
    }
    net->dirty_region_count     = 0;
    net->dirty_queue_read       = 0;
    net->dirty_queue_write      = 0;
    net->dirty_queue_count      = 0;
    net->retransmit_queue_count = 0;
    net->summary_dirty_count    = 0;
    net->udp_payload_target     = WD_UDP_PAYLOAD_TARGET;
    wd_net_set_link_profile_defaults(net);

    wd_stream_policy_set_defaults(&net->stream_policy);
    net->initialized = true;

    return true;
}

void wd_net_destroy(struct wd_server* server) {
    if (!server || !server->net.initialized)
    {
        return;
    }

    struct wd_net_state* net = &server->net;

    wd_net_run_state_set(&net->run_state, false);

    /* Stop encoder and tile workers before destroying their senders, codec,
     * mutexes, or frame storage. */
    wd_stream_destroy(server);

    if (net->listen_fd >= 0)
    {
        close(net->listen_fd);
        net->listen_fd = -1;
    }

    if (net->tcp_fd >= 0)
    {
        close(net->tcp_fd);
        net->tcp_fd = -1;
    }
    if (net->input_tcp_fd >= 0)
    {
        close(net->input_tcp_fd);
        net->input_tcp_fd = -1;
    }
    if (net->selection_tcp_fd >= 0)
    {
        close(net->selection_tcp_fd);
        net->selection_tcp_fd = -1;
    }
    wd_audio_stream_stop(net->audio_stream);
    if (net->video_tcp_fd >= 0)
    {
        close(net->video_tcp_fd);
        net->video_tcp_fd = -1;
    }
    if (net->audio_tcp_fd >= 0)
    {
        close(net->audio_tcp_fd);
        net->audio_tcp_fd = -1;
    }

    if (net->udp_fd >= 0)
    {
        close(net->udp_fd);
        net->udp_fd = -1;
    }

    wd_async_tcp_sender_destroy(net->control_tx);
    wd_async_tcp_sender_destroy(net->selection_tx);
    wd_async_tcp_sender_destroy(net->video_tx);
    wd_async_udp_sender_destroy(net->udp_tx);
    wd_net_destroy_security(net);
    wd_video_encoder_destroy(net->video_encoder);
    wd_audio_stream_destroy(net->audio_stream);
    pthread_mutex_destroy(&net->video_encoder_lock);
    net->control_tx    = NULL;
    net->selection_tx  = NULL;
    net->video_tx      = NULL;
    net->udp_tx        = NULL;
    net->video_encoder = NULL;
    net->audio_stream  = NULL;

    wd_dirty_region_scheduler_destroy(net->dirty_region_scheduler);
    net->dirty_region_scheduler = NULL;

    free(net->dirty_regions);
    net->dirty_regions = NULL;
    free(net->dirty_region_queued);
    net->dirty_region_queued = NULL;
    free(net->dirty_region_enqueued_ns);
    net->dirty_region_enqueued_ns = NULL;
    free(net->dirty_epochs);
    net->dirty_epochs       = NULL;
    net->dirty_region_count = 0;
    free(net->dirty_queue);
    net->dirty_queue = NULL;

    free(net->dirty_queued);
    net->dirty_queued = NULL;

    free(net->dirty_queue_enqueued_ns);
    net->dirty_queue_enqueued_ns = NULL;

    free(net->retransmit_queue);
    net->retransmit_queue = NULL;

    free(net->retransmit_queued);
    net->retransmit_queued = NULL;

    free(net->retransmit_queue_enqueued_ns);
    net->retransmit_queue_enqueued_ns = NULL;

    free(net->retransmit_requested_generation);
    net->retransmit_requested_generation = NULL;

    free(net->summary_dirty_tiles);
    net->summary_dirty_tiles = NULL;

    free(net->summary_dirty_queue);
    net->summary_dirty_queue = NULL;

    net->summary_dirty_count = 0;

    free(net->clipboard_text);
    net->clipboard_text          = NULL;
    net->clipboard_text_size     = 0;
    net->clipboard_text_pending  = false;
    net->clipboard_paste_pending = false;

    free(net->primary_text);
    net->primary_text              = NULL;
    net->primary_text_size         = 0;
    net->primary_text_pending      = false;
    net->clipboard_request_pending = false;
    net->primary_request_pending   = false;

    pthread_cond_destroy(&net->encoder_idle_cond);
    pthread_cond_destroy(&net->startup_cond);
    pthread_cond_destroy(&net->display_resize_cond);
    pthread_mutex_destroy(&net->lock);
    net->initialized = false;
}

static bool wd_udp_socket_set_pmtu_mode(int udp_fd, int mode) {
#if defined(IP_MTU_DISCOVER)
    int       family = 0;
    socklen_t length = sizeof(family);
    if (!getsockopt(udp_fd, SOL_SOCKET, SO_DOMAIN, &family, &length) && family == AF_INET6)
        return setsockopt(udp_fd, IPPROTO_IPV6, IPV6_MTU_DISCOVER, &mode, sizeof(mode)) == 0;
    return setsockopt(udp_fd, IPPROTO_IP, IP_MTU_DISCOVER, &mode, sizeof(mode)) == 0;
#else
    (void)udp_fd;
    (void)mode;
    return false;
#endif
}

static void wd_udp_socket_disable_df_best_effort(int udp_fd) {
#if defined(IP_MTU_DISCOVER) && defined(IP_PMTUDISC_DONT)
    /*
     * The MTU probe deliberately forces DF, but the data stream should not
     * inherit that policy. The payload target is still selected to fit a
     * normal Ethernet/Wi-Fi MTU, but explicitly allowing fragmentation here
     * avoids black-holing steady-state tile packets if probe state or host
     * defaults leave PMTU discovery in a strict DF mode.
     */
    (void)wd_udp_socket_set_pmtu_mode(udp_fd, IP_PMTUDISC_DONT);
#else
    (void)udp_fd;
#endif
}

static int wd_create_udp_mtu_probe_socket(int family) {
    int fd = socket(family, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (fd < 0)
    {
        return -1;
    }

#if defined(IP_MTU_DISCOVER)
#if defined(IP_PMTUDISC_PROBE)
    const int mode = IP_PMTUDISC_PROBE;
#elif defined(IP_PMTUDISC_DO)
    const int mode = IP_PMTUDISC_DO;
#else
    const int mode = -1;
#endif

    if (mode < 0 || !wd_udp_socket_set_pmtu_mode(fd, mode))
    {
        close(fd);
        return -1;
    }
#else
    close(fd);
    return -1;
#endif

    return fd;
}

static uint16_t run_udp_mtu_probe(struct wd_server* server, int tcp_fd, const struct wd_endpoint* client_udp_addr,
                                  struct wd_tcp_reader* negotiation_reader, uint64_t negotiation_deadline_ns) {
    struct wd_net_state* net       = &server->net;
    uint8_t              tile_size = 0;
    if (!wd_tile_size_code_for_dimensions(server->tile_width, server->tile_height, &tile_size))
    {
        WD_LOG_ERROR("cannot probe UDP with unsupported tile geometry %ux%u", server->tile_width, server->tile_height);
        return WD_UDP_PAYLOAD_TARGET;
    }

    /*
     * Payload size excluding wd_udp_tile_packet_header.
     *
     * Probe sizes are tile payload bytes, excluding
     * struct wd_udp_tile_packet_header. Include exact payload budgets for
     * common IPv4 MTUs so the selected value is the real maximum usable
     * tile payload for that path instead of the next lower coarse bucket.
     */
    static const uint16_t probe_sizes[] = {
        WD_UDP_TILE_PAYLOAD_MAX,
        WD_IPV4_MTU_TO_TILE_PAYLOAD(WD_NET_MTU_PROBE_JUMBO_BYTES),
        WD_IPV4_MTU_TO_TILE_PAYLOAD(WD_NET_MTU_PROBE_LARGE_BYTES),
        WD_IPV4_MTU_TO_TILE_PAYLOAD(WD_NET_MTU_PROBE_MEDIUM_BYTES),
        WD_IPV4_MTU_TO_TILE_PAYLOAD(WD_NET_MTU_PROBE_ETHERNET_BYTES),
        WD_IPV4_MTU_TO_TILE_PAYLOAD(WD_NET_MTU_PROBE_PPPOE_BYTES),
        WD_IPV4_MTU_TO_TILE_PAYLOAD(WD_NET_MTU_PROBE_TUNNEL_BYTES),
        WD_NET_MTU_PROBE_PAYLOAD_HIGH,
        WD_NET_MTU_PROBE_PAYLOAD_MEDIUM,
        WD_NET_MTU_PROBE_PAYLOAD_LOW,
        WD_NET_MTU_PROBE_PAYLOAD_FLOOR,
    };

    const uint16_t probe_count = (uint16_t)(sizeof(probe_sizes) / sizeof(probe_sizes[0]));

    struct wd_mtu_probe_start_payload start;
    memset(&start, 0, sizeof(start));
    start.session_id       = net->session_id;
    start.connection_token = net->connection_token;
    start.probe_count      = probe_count;

    if (!wd_send_tcp_message(tcp_fd, WD_MSG_MTU_PROBE_START, &start, sizeof(start)))
    {
        return WD_UDP_PAYLOAD_TARGET;
    }

    int probe_udp_fd = wd_create_udp_mtu_probe_socket(net->listen_address.sin_family);
    if (probe_udp_fd < 0)
    {
        WD_LOG_INFO("UDP MTU probe could not force DF; using default UDP payload target: %u", WD_UDP_PAYLOAD_TARGET);
        wd_udp_socket_disable_df_best_effort(net->udp_fd);
        return WD_UDP_PAYLOAD_TARGET;
    }

    /*
     * Give the client a moment to enter its UDP-probe receive loop.
     * Probe packets are sent with IPv4 DF set so successful receipt means
     * the datagram fit the path MTU instead of being IP-fragmented and
     * reassembled.
     */
    wd_sleep_ms(WD_NET_PROBE_STARTUP_DELAY_MS);

    uint8_t packet[WD_UDP_TILE_HEADER_MAX_SIZE + WD_UDP_TILE_PAYLOAD_MAX];

    for (uint16_t i = 0; i < probe_count && wd_server_negotiation_active(server, negotiation_deadline_ns); ++i)
    {
        uint16_t payload_size = probe_sizes[i];
        // The six exact MTU candidates above assume a 20-byte IPv4 header.
        if (client_udp_addr->sin_family == AF_INET6 && i >= 1 && i <= 6)
            payload_size -= 20;
        const size_t packet_size  = WD_UDP_TILE_HEADER_MIN_SIZE + payload_size;

        memset(packet, 0, sizeof(packet));
        struct wd_udp_tile_packet_decoded h;
        memset(&h, 0, sizeof(h));
        h.session_id        = net->session_id;
        h.connection_token  = net->connection_token;
        h.content_epoch     = net->content_epoch;
        h.flags             = WD_UDP_TILE_FLAG_COMPRESSED;
        h.tile_size         = tile_size;
        h.tile_id           = WD_UDP_TILE_ID_MTU_PROBE;
        h.tile_pkt_count    = probe_count > UINT8_MAX ? UINT8_MAX : (uint8_t)probe_count;
        h.tile_pkt_id       = i > UINT8_MAX ? UINT8_MAX : (uint8_t)i;
        h.payload_size      = payload_size;
        h.tile_payload_size = payload_size;
        h.tile_generation   = net->session_id;
        if (!wd_udp_tile_packet_encode_header(packet, sizeof(packet), &h))
        {
            continue;
        }

        memset(packet + WD_UDP_TILE_HEADER_MIN_SIZE, 0xa5, payload_size);

        ssize_t sent =
            sendto(probe_udp_fd, packet, packet_size, 0, (const struct sockaddr*)client_udp_addr, wd_endpoint_len(client_udp_addr));

        if (sent < 0 || (size_t)sent != packet_size)
        {
            /*
             * EMSGSIZE is expected for probes above the path/interface MTU
             * when DF is set. Keep trying smaller probes.
             */
            continue;
        }
    }

    close(probe_udp_fd);
    probe_udp_fd = -1;
    wd_udp_socket_disable_df_best_effort(net->udp_fd);

    struct wd_tcp_message message;
    if (!wd_receive_client_negotiation_message(server, tcp_fd, negotiation_reader, negotiation_deadline_ns, &message))
    {
        return WD_UDP_PAYLOAD_TARGET;
    }

    uint16_t result = WD_UDP_PAYLOAD_TARGET;

    if (message.message_type == WD_MSG_MTU_PROBE_RESULT && message.payload_size == sizeof(struct wd_mtu_probe_result_payload))
    {
        struct wd_mtu_probe_result_payload probe_result;
        memcpy(&probe_result, message.payload, sizeof(probe_result));

        if (probe_result.session_id == net->session_id && probe_result.connection_token == net->connection_token &&
            probe_result.max_udp_payload_received >= WD_MIN_PROBED_UDP_PAYLOAD)
        {
            result = probe_result.max_udp_payload_received;
        }
    }

    wd_tcp_message_release(&message);

    if (result > WD_UDP_TILE_PAYLOAD_MAX)
    {
        result = WD_UDP_TILE_PAYLOAD_MAX;
    }

    if (result < WD_MIN_PROBED_UDP_PAYLOAD)
    {
        result = WD_UDP_PAYLOAD_TARGET;
    }

    WD_LOG_INFO("UDP payload target selected by probe: %u", result);

    return result;
}

static uint64_t run_udp_throughput_probe(struct wd_server* server, int tcp_fd, const struct wd_endpoint* client_udp_addr,
                                         uint16_t udp_payload_target, struct wd_tcp_reader* negotiation_reader,
                                         uint64_t negotiation_deadline_ns, bool* udp_received) {
    struct wd_net_state* net       = &server->net;
    uint8_t              tile_size = 0;
    if (!wd_tile_size_code_for_dimensions(server->tile_width, server->tile_height, &tile_size))
    {
        WD_LOG_ERROR("cannot probe throughput with unsupported tile geometry %ux%u", server->tile_width, server->tile_height);
        return WD_UDP_RATE_DEFAULT_BYTES_PER_SECOND;
    }

    if (udp_payload_target == 0 || udp_payload_target > WD_UDP_TILE_PAYLOAD_MAX)
    {
        udp_payload_target = WD_UDP_PAYLOAD_TARGET;
    }

    if (udp_payload_target < WD_MIN_PROBED_UDP_PAYLOAD)
    {
        udp_payload_target = WD_UDP_PAYLOAD_TARGET;
    }

    size_t packet_size = WD_UDP_TILE_HEADER_MIN_SIZE + udp_payload_target;

    struct wd_throughput_probe_start_payload start;
    memset(&start, 0, sizeof(start));
    start.session_id       = net->session_id;
    start.connection_token = net->connection_token;
    /*
     * UINT8_MAX means the probe is duration-limited. Earlier code sent a
     * fixed byte-count budget paced across the probe window, which capped
     * the best possible result independently of the actual link. Keep the UDP
     * tile probe header in
     * its normal uint8_t packet-count shape, but repeat packet ids and let the
     * client count every received probe datagram until the deadline.
     */
    start.probe_count  = UINT8_MAX;
    start.payload_size = udp_payload_target;
    start.duration_ms  = WD_THROUGHPUT_PROBE_DURATION_MS;

    if (!wd_send_tcp_message(tcp_fd, WD_MSG_THROUGHPUT_PROBE_START, &start, sizeof(start)))
    {
        return WD_UDP_RATE_DEFAULT_BYTES_PER_SECOND;
    }

    wd_udp_socket_disable_df_best_effort(net->udp_fd);

    /* Give the client a moment to switch from MTU probing to throughput probing. */
    wd_sleep_ms(WD_NET_PROBE_STARTUP_DELAY_MS);

    uint8_t* packet = malloc(packet_size);
    if (!packet)
    {
        return WD_UDP_RATE_DEFAULT_BYTES_PER_SECOND;
    }

    memset(packet, 0, packet_size);
    struct wd_udp_tile_packet_decoded h;
    memset(&h, 0, sizeof(h));
    h.session_id        = net->session_id;
    h.connection_token  = net->connection_token;
    h.content_epoch     = net->content_epoch;
    h.flags             = WD_UDP_TILE_FLAG_COMPRESSED;
    h.tile_size         = tile_size;
    h.tile_id           = WD_UDP_TILE_ID_THROUGHPUT_PROBE;
    h.tile_pkt_count    = (uint8_t)start.probe_count;
    h.payload_size      = udp_payload_target;
    h.tile_payload_size = udp_payload_target;
    h.tile_generation   = net->session_id;
    memset(packet + WD_UDP_TILE_HEADER_MIN_SIZE, 0x5a, udp_payload_target);

    const uint64_t start_ns    = wd_now_ns();
    const uint64_t duration_ns = (uint64_t)WD_THROUGHPUT_PROBE_DURATION_MS * WD_NSEC_PER_MSEC;
    const uint64_t deadline_ns = start_ns + duration_ns;

    uint32_t packets_sent = 0;
    while (wd_now_ns() < deadline_ns && wd_server_negotiation_active(server, negotiation_deadline_ns))
    {
        h.tile_pkt_id = (uint8_t)(packets_sent % UINT8_MAX);
        if (!wd_udp_tile_packet_encode_header(packet, packet_size, &h))
        {
            break;
        }

        ssize_t sent =
            sendto(net->udp_fd, packet, packet_size, 0, (const struct sockaddr*)client_udp_addr, wd_endpoint_len(client_udp_addr));
        if (sent == (ssize_t)packet_size)
        {
            packets_sent++;
            continue;
        }

        if (sent < 0 && (errno == EAGAIN || errno == ENOBUFS))
        {
            wd_sleep_ms(WD_NET_PROBE_RETRY_SLEEP_MS);
            continue;
        }

        if (sent < 0 && errno == EINTR)
        {
            continue;
        }

        /* Other errors are unexpected during the throughput probe; stop
         * sending and use whatever the client received. */
        break;
    }

    free(packet);

    struct wd_tcp_message message;
    if (!wd_receive_client_negotiation_message(server, tcp_fd, negotiation_reader, negotiation_deadline_ns, &message))
    {
        return WD_UDP_RATE_DEFAULT_BYTES_PER_SECOND;
    }

    uint64_t safe_link_rate   = WD_UDP_RATE_DEFAULT_BYTES_PER_SECOND;
    uint32_t packets_received = 0;

    if (message.message_type == WD_MSG_THROUGHPUT_PROBE_RESULT && message.payload_size == sizeof(struct wd_throughput_probe_result_payload))
    {
        struct wd_throughput_probe_result_payload result;
        memcpy(&result, message.payload, sizeof(result));
        packets_received = result.packets_received;

        if (result.session_id == net->session_id && result.connection_token == net->connection_token && result.bytes_received > 0 &&
            result.duration_ms > 0)
        {
            *udp_received = result.packets_received > 0;
            uint64_t bytes_per_second = ((uint64_t)result.bytes_received * 1000ull) / result.duration_ms;
            bytes_per_second          = (bytes_per_second * WD_UDP_THROUGHPUT_SAFETY_PERCENT) / 100ull;

            if (bytes_per_second < WD_UDP_RATE_MIN_BYTES_PER_SECOND)
            {
                bytes_per_second = WD_UDP_RATE_MIN_BYTES_PER_SECOND;
            }
            if (bytes_per_second > WD_UDP_RATE_MAX_BYTES_PER_SECOND)
            {
                bytes_per_second = WD_UDP_RATE_MAX_BYTES_PER_SECOND;
            }

            safe_link_rate = bytes_per_second;
        }
    }

    wd_tcp_message_release(&message);

    WD_LOG_INFO("safe link budget selected by throughput probe: %llu KiB/s sent=%u recv=%u safety=%u%%",
                (unsigned long long)(safe_link_rate / 1024ull), packets_sent, packets_received, WD_UDP_THROUGHPUT_SAFETY_PERCENT);

    return safe_link_rate;
}

static void run_tcp_link_probe(struct wd_server* server, int tcp_fd, struct wd_tcp_reader* negotiation_reader,
                               uint64_t negotiation_deadline_ns) {
    struct wd_net_state* net = &server->net;
    enum { WD_LINK_PROBE_COUNT = WD_NET_LINK_PROBE_COUNT };

    uint64_t samples[WD_LINK_PROBE_COUNT];
    uint32_t sample_count = 0;

    for (uint32_t i = 0; i < WD_LINK_PROBE_COUNT && wd_server_negotiation_active(server, negotiation_deadline_ns); ++i)
    {
        struct wd_link_probe_payload ping;
        memset(&ping, 0, sizeof(ping));
        ping.session_id       = net->session_id;
        ping.connection_token = net->connection_token;
        ping.sequence         = i + 1u;
        ping.timestamp_ns     = wd_now_ns();

        if (!wd_send_tcp_message(tcp_fd, WD_MSG_LINK_PROBE_PING, &ping, sizeof(ping)))
        {
            break;
        }

        struct wd_tcp_message message;
        if (!wd_receive_client_negotiation_message(server, tcp_fd, negotiation_reader, negotiation_deadline_ns, &message))
        {
            break;
        }

        if (message.message_type == WD_MSG_LINK_PROBE_PONG && message.payload_size == sizeof(struct wd_link_probe_payload))
        {
            struct wd_link_probe_payload pong;
            memcpy(&pong, message.payload, sizeof(pong));
            if (pong.session_id == net->session_id && pong.connection_token == net->connection_token && pong.sequence == ping.sequence)
            {
                uint64_t now_ns = wd_now_ns();
                if (now_ns >= ping.timestamp_ns)
                {
                    samples[sample_count++] = now_ns - ping.timestamp_ns;
                }
            }
        }

        wd_tcp_message_release(&message);

        if (sample_count == 0 && i >= 1)
        {
            break;
        }
    }

    if (sample_count == 0)
    {
        uint64_t active_summary_interval_ns = 0;
        uint64_t clean_summary_interval_ns  = 0;
        pthread_mutex_lock(&net->lock);
        wd_net_derive_link_profile(net, WD_LINK_RTT_DEFAULT_NS, 0);
        wd_net_update_summary_cadence_for_budget(server);
        active_summary_interval_ns = net->active_summary_interval_ns;
        clean_summary_interval_ns  = net->clean_summary_interval_ns;
        pthread_mutex_unlock(&net->lock);
        WD_LOG_INFO("TCP link RTT probe unavailable; using conservative defaults rtt=%u ms summary_delta=%llu/%llu ms",
                    (unsigned)(WD_LINK_RTT_DEFAULT_NS / 1000000ull), (unsigned long long)(active_summary_interval_ns / 1000000ull),
                    (unsigned long long)(clean_summary_interval_ns / 1000000ull));
        return;
    }

    uint64_t sum_ns = 0;
    uint64_t max_ns = 0;
    uint64_t min_ns = UINT64_MAX;
    for (uint32_t i = 0; i < sample_count; ++i)
    {
        sum_ns += samples[i];
        if (samples[i] > max_ns)
        {
            max_ns = samples[i];
        }
        if (samples[i] < min_ns)
        {
            min_ns = samples[i];
        }
    }

    uint64_t avg_ns = sum_ns / sample_count;
    /* Use the average, not the minimum, and include half the sample spread so
     * very fast LAN measurements do not collapse timers to overly aggressive
     * values while high-latency/jittery links get more slack. */
    uint64_t jitter_ns                      = (max_ns > min_ns) ? (max_ns - min_ns) / WD_LINK_PROBE_JITTER_SPREAD_DIVISOR : 0;
    uint64_t link_rtt_ns                    = 0;
    uint64_t link_jitter_ns                 = 0;
    uint64_t summary_retransmit_grace_ns    = 0;
    uint64_t retransmit_request_interval_ns = 0;
    uint64_t tile_reassembly_timeout_ns     = 0;
    uint64_t active_summary_interval_ns     = 0;
    uint64_t clean_summary_interval_ns      = 0;
    pthread_mutex_lock(&net->lock);
    wd_net_derive_link_profile(net, avg_ns, jitter_ns);
    wd_net_update_summary_cadence_for_budget(server);
    link_rtt_ns                    = net->link_rtt_ns;
    link_jitter_ns                 = net->link_jitter_ns;
    summary_retransmit_grace_ns    = net->summary_retransmit_grace_ns;
    retransmit_request_interval_ns = net->retransmit_request_interval_ns;
    tile_reassembly_timeout_ns     = net->tile_reassembly_timeout_ns;
    active_summary_interval_ns     = net->active_summary_interval_ns;
    clean_summary_interval_ns      = net->clean_summary_interval_ns;
    pthread_mutex_unlock(&net->lock);

    WD_LOG_INFO(
        "TCP link profile rtt=%llu ms jitter=%llu ms summary_grace=%llu ms request_interval=%llu ms reassembly=%llu ms "
        "summary_delta=%llu/%llu ms samples=%u",
        (unsigned long long)(link_rtt_ns / 1000000ull), (unsigned long long)(link_jitter_ns / 1000000ull),
        (unsigned long long)(summary_retransmit_grace_ns / 1000000ull), (unsigned long long)(retransmit_request_interval_ns / 1000000ull),
        (unsigned long long)(tile_reassembly_timeout_ns / 1000000ull), (unsigned long long)(active_summary_interval_ns / 1000000ull),
        (unsigned long long)(clean_summary_interval_ns / 1000000ull), sample_count);
}

static void wd_server_fill_config(struct wd_server* server, uint8_t session_id, uint16_t udp_payload_target,
                                  struct wd_server_config_payload* cfg) {
    memset(cfg, 0, sizeof(*cfg));

    wd_net_update_summary_cadence_for_budget(server);

    cfg->session_id         = session_id;
    cfg->connection_token   = server->net.connection_token;
    cfg->config_epoch       = server->net.config_epoch;
    cfg->content_epoch      = server->net.content_epoch;
    cfg->media_clock_id     = server->net.media_clock_id;
    cfg->server_udp_port    = server->net.udp_port;
    cfg->tile_transport     = server->net.tile_transport;
    cfg->width              = (uint16_t)server->display_width;
    cfg->height             = (uint16_t)server->display_height;
    cfg->tile_width         = server->tile_width;
    cfg->tile_height        = server->tile_height;
    cfg->tiles_x            = server->tiles_x;
    cfg->tiles_y            = server->tiles_y;
    cfg->total_tiles        = server->total_tiles;
    cfg->pixel_format       = WD_PIXEL_FORMAT_XRGB8888;
    cfg->compression_mode   = WD_COMPRESSION_ZSTD;
    cfg->zstd_level         = WD_ZSTD_LEVEL;
    cfg->udp_payload_target = udp_payload_target;
    cfg->capabilities       = server->net.audio_limited ? WD_SERVER_CAP_AUDIO_LIMITED : 0;
    if (server->net.video_stream_negotiated)
    {
        cfg->capabilities |= WD_SERVER_CAP_VIDEO_STREAM;
        if (server->net.video_feedback_negotiated)
        {
            cfg->capabilities |= WD_SERVER_CAP_VIDEO_FEEDBACK;
        }
        cfg->video_codecs    = server->net.video_codecs;
        cfg->video_transport = server->net.video_transport;
    }
    if (server->net.audio_stream_negotiated)
    {
        cfg->capabilities |= WD_SERVER_CAP_AUDIO_STREAM;
        cfg->audio_codec             = server->net.audio_codec;
        cfg->audio_transport         = server->net.audio_transport;
        cfg->audio_sample_rate       = WD_AUDIO_SAMPLE_RATE_DEFAULT;
        cfg->audio_channels          = server->net.audio_channels;
        cfg->audio_frame_samples     = WD_AUDIO_FRAME_SAMPLES_DEFAULT;
        cfg->audio_target_latency_ms = server->net.audio_target_latency_ms;
        cfg->audio_bitrate           = server->net.audio_bitrate;
    }
    cfg->link_rtt_ms                    = wd_ns_to_ms_ceil_u16(server->net.link_rtt_ns);
    cfg->summary_retransmit_grace_ms    = wd_ns_to_ms_ceil_u16(server->net.summary_retransmit_grace_ns);
    cfg->retransmit_request_interval_ms = wd_ns_to_ms_ceil_u16(server->net.retransmit_request_interval_ns);
    cfg->retransmit_inflight_grace_ms   = wd_ns_to_ms_ceil_u16(server->net.retransmit_inflight_grace_ns);
    cfg->tile_reassembly_timeout_ms     = wd_ns_to_ms_ceil_u16(server->net.tile_reassembly_timeout_ns);
    cfg->active_summary_interval_ms     = wd_ns_to_ms_ceil_u16(server->net.active_summary_interval_ns);
    cfg->clean_summary_interval_ms      = wd_ns_to_ms_ceil_u16(server->net.clean_summary_interval_ns);
}

static bool wd_server_queue_current_config_locked(struct wd_server* server, bool secure) {
    if (!server)
    {
        return false;
    }

    struct wd_net_state* net = &server->net;
    if (!net->client_connected || net->session_id == 0 || !net->control_tx || secure != wd_async_tcp_sender_is_secure(net->control_tx) ||
        (secure ? net->tcp_fd != -1 : net->tcp_fd < 0))
    {
        return false;
    }

    struct wd_server_config_payload cfg;
    wd_server_fill_config(server, net->session_id, net->udp_payload_target, &cfg);

    (void)wd_async_tcp_sender_drop_message_type(net->control_tx, WD_MSG_SERVER_CONFIG);
    (void)wd_async_tcp_sender_drop_message_type(net->control_tx, WD_MSG_TILE_GENERATION_SUMMARY);
    /* A summary already submitted to the kernel cannot be removed, but it is
     * safe to let it finish: TCP ordering guarantees that the old summary is
     * consumed before this newer config. Disconnecting here turned an
     * otherwise ordinary resize into a session failure whenever the resize
     * happened to race one in-flight summary. */
    const bool ok = wd_async_tcp_send_message(net->control_tx, secure ? -1 : net->tcp_fd, WD_MSG_SERVER_CONFIG, &cfg, sizeof(cfg));
    if (!ok)
    {
        net->stats.tcp_async_send_failed++;
        WD_LOG_ERROR("failed to queue server config on control channel; closing session");
        /* Secure callers retire the generation on failure, outside net->lock. */
        if (secure)
        {
            net->secure_transport_failed = true;
            (void)wd_eventfd_signal(net->secure_wake_fd);
        }
        else
        {
            (void)shutdown(net->tcp_fd, SHUT_RDWR);
        }
    }

    if (ok)
    {
        wd_stream_account_tcp_control_bytes_locked(net, (uint32_t)(WD_TCP_HEADER_WIRE_SIZE + sizeof(cfg)));
        net->stats.tcp_config_tx++;

        /* Do not release the new-session tile stream merely because the
         * config was queued to TCP. UDP can overtake TCP, and the client must
         * rebuild its framebuffer/texture before it can accept the new
         * session. WD_MSG_CONFIG_APPLIED is the readiness barrier. */
        if (net->config_update_pending)
        {
            net->config_update_sent_ns = wd_now_ns();
        }
    }
    return ok;
}

bool wd_server_send_current_config_locked(struct wd_server* server) {
    return wd_server_queue_current_config_locked(server, server && server->net.security != NULL);
}

bool wd_server_send_secure_config_locked(struct wd_server* server) {
    return wd_server_queue_current_config_locked(server, true);
}

static void wd_server_handle_keyboard_message(struct wd_server* server, const struct wd_server_config_payload* cfg, const uint8_t* payload,
                                              uint32_t payload_size) {
    struct wd_net_state* net = &server->net;

    if (WD_UNLIKELY(payload_size != sizeof(struct wd_keyboard_event_payload)))
    {
        return;
    }

    struct wd_keyboard_event_payload key;
    memcpy(&key, payload, sizeof(key));

    if (WD_LIKELY(wd_keyboard_event_payload_is_valid(&key, payload_size) && key.session_id == cfg->session_id &&
                  key.connection_token == cfg->connection_token))
    {
        pthread_mutex_lock(&net->lock);
        wd_keyboard_queue_event_locked(net, &key, wd_now_ns());
        pthread_mutex_unlock(&net->lock);
        wd_server_wake_input(server);
    }
}

static void wd_server_handle_pointer_message(struct wd_server* server, const struct wd_server_config_payload* cfg, const uint8_t* payload,
                                             uint32_t payload_size) {
    struct wd_net_state* net = &server->net;

    if (WD_UNLIKELY(payload_size != sizeof(struct wd_pointer_event_payload)))
    {
        return;
    }

    struct wd_pointer_event_payload pointer;
    memcpy(&pointer, payload, sizeof(pointer));

    if (WD_LIKELY(wd_pointer_event_payload_is_valid(&pointer, payload_size) && pointer.session_id == cfg->session_id &&
                  pointer.connection_token == cfg->connection_token))
    {
        if (pointer.event_type == WD_POINTER_EVENT_BUTTON && pointer.button == WD_INPUT_BUTTON_RIGHT)
        {
            WD_LOG_DEBUG("received right click %s from client "
                         "x=%u y=%u mods=0x%x timestamp=%" PRIu64,
                         pointer.button_state == WD_POINTER_BUTTON_PRESSED ? "press" : "release", pointer.x, pointer.y, pointer.modifiers,
                         pointer.client_timestamp_ns);
        }
        pthread_mutex_lock(&net->lock);
        wd_pointer_queue_event_locked(net, &pointer, wd_now_ns());
        pthread_mutex_unlock(&net->lock);
        wd_server_wake_input(server);
    }
}

/* The listener and all pending first frames share one poll turn. The first
 * complete valid control hello wins; other candidates cannot carry across
 * the session boundary. */
static bool wd_accept_client_hello(struct wd_server* server, struct wd_initial_admission* initial) {
    struct wd_connection_admission pool;
    wd_admission_init(&pool);
#if WD_SECURITY_BACKEND_BUILT
    pool.lite = server->net.lite;
#endif
    initial->fd = -1;
    while (wd_server_negotiation_should_continue(server) && initial->fd < 0)
    {
        struct pollfd  pfds[1 + WD_NET_PENDING_CONNECTIONS];
        const uint64_t now_ns     = wd_now_ns();
        const nfds_t   count      = wd_admission_pollfds(&pool, server->net.listen_fd, now_ns, pfds);
        const int      timeout_ms = wd_admission_timeout_ms(&pool, now_ns, -1);
        const int      rc         = poll(pfds, count, timeout_ms);
        if (rc < 0 && errno == EINTR)
        {
            continue;
        }
        if (rc < 0 || !wd_server_negotiation_should_continue(server) ||
            !wd_admission_service(&pool, pfds, wd_now_ns(), sizeof(initial->hello), wd_admit_client_hello, initial))
        {
            wd_close_fd(&initial->fd);
            break;
        }
    }
    wd_admission_clear(&pool);
    if (initial->fd < 0)
    {
        return false;
    }
    wd_configure_accepted_tcp_socket(initial->fd);
    return true;
}

struct wd_aux_admission {
    struct wd_server*                     server;
    const struct wd_aux_channel_identity* identity;
    int*                                  input_tcp_fd;
    int*                                  selection_tcp_fd;
    int*                                  video_tcp_fd;
    int*                                  audio_tcp_fd;
};

static bool wd_admit_aux_channel(void* context, int fd, const struct wd_endpoint* peer, const struct wd_tcp_message* message) {
    (void)peer;
    struct wd_aux_admission*              aux              = context;
    struct wd_net_state*                  net              = &aux->server->net;
    const struct wd_aux_channel_identity* identity         = aux->identity;
    int*                                  input_tcp_fd     = aux->input_tcp_fd;
    int*                                  selection_tcp_fd = aux->selection_tcp_fd;
    int*                                  video_tcp_fd     = aux->video_tcp_fd;
    int*                                  audio_tcp_fd     = aux->audio_tcp_fd;
    const uint16_t                        type             = message->message_type;
    const uint32_t                        payload_size     = message->payload_size;
    const uint8_t*                        payload          = message->payload;

    const struct wd_aux_channel_policy policy = {
        .identity         = *identity,
        .input_bound      = *input_tcp_fd >= 0,
        .selection_bound  = *selection_tcp_fd >= 0,
        .video_bound      = video_tcp_fd && *video_tcp_fd >= 0,
        .audio_bound      = audio_tcp_fd && *audio_tcp_fd >= 0,
        .video_negotiated = net->video_stream_negotiated,
        .video_codecs     = net->video_codecs,
        .video_transport  = net->video_transport,
        .audio_negotiated = net->audio_stream_negotiated,
        .audio_codec      = net->audio_codec,
        .audio_transport  = net->audio_transport,
    };
    const enum wd_aux_channel_kind kind     = wd_aux_channel_validate_hello(type, payload, payload_size, &policy);
    bool                           accepted = false;
    switch (kind)
    {
    case WD_AUX_CHANNEL_INPUT:
        *input_tcp_fd = fd;
        accepted      = true;
        break;
    case WD_AUX_CHANNEL_SELECTION:
        *selection_tcp_fd = fd;
        accepted          = true;
        break;
    case WD_AUX_CHANNEL_VIDEO:
        if (video_tcp_fd)
        {
            *video_tcp_fd = fd;
            accepted      = true;
        }
        break;
    case WD_AUX_CHANNEL_AUDIO:
        if (audio_tcp_fd)
        {
            *audio_tcp_fd = fd;
            accepted      = true;
        }
        break;
    case WD_AUX_CHANNEL_INVALID:
    default:
        break;
    }

    if (!accepted)
    {
        WD_LOG_DEBUG("rejected auxiliary handshake message=%s(%u) size=%u", wd_protocol_message_name(type), type, payload_size);
        return false;
    }

    wd_configure_accepted_tcp_socket(fd);
    wd_clear_tcp_receive_timeout(fd);
    return true;
}

static uint32_t wd_aux_admission_max_payload(void) {
    return wd_protocol_channel_max_payload(WD_PROTOCOL_CHANNEL_AUX_HANDSHAKE, WD_PROTOCOL_PHASE_NEGOTIATION, WD_PROTOCOL_CLIENT_TO_SERVER);
}

static bool wd_accept_required_aux_channels(struct wd_server* server, struct wd_connection_admission* pool, struct wd_aux_admission* aux,
                                            int control_fd, uint16_t rtt_ms) {
    const uint64_t timeout_ns  = wd_tcp_aux_accept_timeout_ns(rtt_ms);
    const uint64_t deadline_ns = wd_now_ns() + timeout_ns;
    WD_LOG_DEBUG("waiting for required auxiliary channels rtt=%u ms deadline=%llu ms", (unsigned)rtt_ms,
                 (unsigned long long)(timeout_ns / WD_NSEC_PER_MSEC));
    while ((*aux->input_tcp_fd < 0 || *aux->selection_tcp_fd < 0) && wd_server_negotiation_active(server, deadline_ns))
    {
        const uint64_t now_ns = wd_now_ns();
        if (now_ns >= deadline_ns)
        {
            break;
        }
        const uint64_t remaining_ns = deadline_ns - now_ns;
        const uint64_t remaining_ms = remaining_ns / WD_NSEC_PER_MSEC + (remaining_ns % WD_NSEC_PER_MSEC != 0);
        struct pollfd  pfds[2 + WD_NET_PENDING_CONNECTIONS];
        pfds[0]                 = (struct pollfd){.fd = control_fd, .events = POLLRDHUP};
        const nfds_t count      = 1 + wd_admission_pollfds(pool, server->net.listen_fd, now_ns, pfds + 1);
        const int    timeout_ms = wd_admission_timeout_ms(pool, now_ns, remaining_ms > INT_MAX ? INT_MAX : (int)remaining_ms);
        const int    rc         = poll(pfds, count, timeout_ms);
        if (rc < 0 && errno == EINTR)
        {
            continue;
        }
        if (rc < 0 || (pfds[0].revents & (POLLRDHUP | POLLHUP | POLLERR | POLLNVAL)) ||
            !wd_server_negotiation_active(server, deadline_ns) ||
            !wd_admission_service(pool, pfds + 1, wd_now_ns(), wd_aux_admission_max_payload(), wd_admit_aux_channel, aux))
        {
            return false;
        }
    }
    return wd_server_negotiation_active(server, deadline_ns) && *aux->input_tcp_fd >= 0 && *aux->selection_tcp_fd >= 0;
}

static int wd_tcp_reader_poll_timeout_ms(const struct wd_tcp_reader* const* readers, size_t reader_count, uint64_t now_ns) {
    uint64_t earliest_deadline_ns = 0;

    for (size_t i = 0; i < reader_count; ++i)
    {
        const struct wd_tcp_reader* reader = readers[i];
        if (!wd_tcp_reader_has_partial_frame(reader))
        {
            continue;
        }

        const uint64_t deadline_ns = wd_tcp_reader_deadline_ns(reader);
        if (deadline_ns != 0 && (earliest_deadline_ns == 0 || deadline_ns < earliest_deadline_ns))
        {
            earliest_deadline_ns = deadline_ns;
        }
    }

    if (earliest_deadline_ns == 0)
    {
        return -1;
    }

    if (earliest_deadline_ns <= now_ns)
    {
        return 0;
    }

    const uint64_t remaining_ns = earliest_deadline_ns - now_ns;
    const uint64_t timeout_ms   = (remaining_ns + WD_NSEC_PER_MSEC - 1u) / WD_NSEC_PER_MSEC;
    return timeout_ms > INT_MAX ? INT_MAX : (int)timeout_ms;
}

bool wd_server_dispatch_established_control(struct wd_server* server, struct wd_server_config_payload* cfg, uint16_t selected_udp_payload,
                                            const struct wd_tcp_message* message, wd_server_control_config_fn publish_config_locked) {
    if (!server || !cfg || !message || !publish_config_locked)
        return false;
    struct wd_net_state* net  = &server->net;
    const uint16_t       type = message->message_type;
    /* Borrowed message storage; the transport owner releases it. */
    const uint8_t* const payload      = message->payload;
    const uint32_t       payload_size = message->payload_size;

    if (!wd_protocol_message_allowed(type, WD_PROTOCOL_CHANNEL_CONTROL, WD_PROTOCOL_PHASE_ESTABLISHED, WD_PROTOCOL_CLIENT_TO_SERVER,
                                     payload_size))
    {
        WD_LOG_WARN("rejected control message=%s(%u) size=%u", wd_protocol_message_name(type), type, payload_size);
        return false;
    }

    if (type == WD_MSG_TILE_REPAIR_REQUEST && payload_size >= sizeof(struct wd_tile_repair_request_payload_header))
    {
        struct wd_tile_repair_request_payload_header rh;
        memcpy(&rh, payload, sizeof(rh));

        struct wd_tile_repair_entry entries[WD_GENERATION_BATCH];
        const bool exact_size = wd_generation_unpack(entries, payload + sizeof(rh), payload_size - sizeof(rh), rh.request_count);

        if (rh.session_id == cfg->session_id && rh.connection_token == cfg->connection_token && exact_size)
        {

            pthread_mutex_lock(&net->lock);
            if (rh.content_epoch != net->content_epoch || !wd_tile_repair_count_is_valid(rh.request_count, server->total_tiles))
            {
                pthread_mutex_unlock(&net->lock);
                return true;
            }

            net->stats.retx_req_rx++;

            uint64_t accepted_retransmits = 0;

            for (uint16_t i = 0; i < rh.request_count; ++i)
            {
                if (entries[i].tile_id >= server->total_tiles)
                {
                    continue;
                }

                struct wd_tile_state* tile                 = &net->tiles[entries[i].tile_id];
                uint64_t              requested_generation = entries[i].requested_generation;

                if (requested_generation != 0 && tile->generation < requested_generation)
                {
                    /* Queue the request instead of dropping it; the
                     * stream path will hold it until the requested
                     * generation exists or fresh damage supersedes it. */
                }

                if (requested_generation != 0 && tile->generation > requested_generation)
                {
                    /* The client asked for an older generation. It
                     * still needs this tile, so repair it with the
                     * latest framebuffer instead of dropping the
                     * request and waiting for another summary. */
                    net->stats.retx_req_upgraded_generation++;
                    requested_generation = 0;
                }

                if (wd_stream_queue_retransmit_tile_locked(server, entries[i].tile_id, requested_generation))
                {
                    accepted_retransmits++;
                }
            }

            net->stats.retx_tiles_req += accepted_retransmits;

            pthread_mutex_unlock(&net->lock);
        }
    }
    else if (type == WD_MSG_CONFIG_APPLIED && payload_size == sizeof(struct wd_config_applied_payload))
    {
        struct wd_config_applied_payload applied;
        memcpy(&applied, payload, sizeof(applied));

        pthread_mutex_lock(&net->lock);
        if (net->config_update_pending && wd_config_applied_matches(&applied, net->session_id, net->connection_token, net->config_epoch))
        {
            const uint64_t now_ns      = wd_now_ns();
            net->config_update_pending = false;
            net->stats.tcp_config_applied_ack_rx++;
            if (net->config_update_sent_ns != 0 && now_ns >= net->config_update_sent_ns)
            {
                const uint64_t wait_ns = now_ns - net->config_update_sent_ns;
                net->stats.tcp_config_apply_ack_samples++;
                net->stats.tcp_config_apply_ack_sum_ns += wait_ns;
                if (wait_ns > net->stats.tcp_config_apply_ack_max_ns)
                {
                    net->stats.tcp_config_apply_ack_max_ns = wait_ns;
                }
            }
            net->config_update_sent_ns = 0;

            /* Start the post-resize refresh from current scene
             * contents only after the client has installed the
             * matching geometry/session. Reset pacing so the
             * first refresh is not delayed by the old FPS slot. */
            wd_frame_pacing_reset(&net->stream_policy.frame_pacing);
            net->stream_policy.client_render_pressure_seconds = 0;
            net->stream_policy.frame_rate_good_seconds        = 0;
            wd_stream_invalidate_all_tiles_locked(server);
            wd_server_request_full_refresh(server);
        }
        pthread_mutex_unlock(&net->lock);
    }
    else if (type == WD_MSG_VIDEO_FEEDBACK && payload_size == sizeof(struct wd_video_feedback_payload))
    {
        struct wd_video_feedback_payload feedback;
        memcpy(&feedback, payload, sizeof(feedback));
        pthread_mutex_lock(&net->lock);
        if (net->video_feedback_negotiated && feedback.session_id == cfg->session_id &&
            feedback.connection_token == cfg->connection_token && feedback.content_epoch == net->content_epoch && feedback.sequence != 0 &&
            feedback.sequence > net->stream_policy.video_feedback_sequence && feedback.flags != 0 &&
            (feedback.flags & ~WD_VIDEO_FEEDBACK_FLAG_MASK) == 0 && feedback.decoder_phase <= WD_VIDEO_DECODER_PHASE_RECOVERING)
        {
            net->stream_policy.video_feedback_pending = true;
            net->stream_policy.video_feedback_flags |= feedback.flags;
            net->stream_policy.video_feedback_sequence                = feedback.sequence;
            net->stream_policy.video_feedback_last_frame_id_rx        = feedback.last_frame_id_rx;
            net->stream_policy.video_feedback_last_frame_id_decoded   = feedback.last_frame_id_decoded;
            net->stream_policy.video_feedback_last_frame_id_presented = feedback.last_frame_id_presented;
            net->stream_policy.video_feedback_decode_queue_depth      = feedback.decode_queue_depth;
            net->stream_policy.video_feedback_decode_queue_capacity   = feedback.decode_queue_capacity;
            net->stream_policy.video_feedback_present_queue_depth     = feedback.present_queue_depth;
            net->stream_policy.video_feedback_present_queue_capacity  = feedback.present_queue_capacity;
            net->stream_policy.video_feedback_presentation_stall_ms   = feedback.presentation_stall_ms;
            net->stream_policy.video_feedback_audio_sync_hold_ms      = feedback.audio_sync_hold_ms;
            net->stream_policy.video_feedback_decoder_phase           = feedback.decoder_phase;
            WD_LOG_DEBUG("video feedback accepted: epoch=%llu sequence=%llu flags=0x%x phase=%u "
                         "last_rx=%llu last_decoded=%llu last_presented=%llu decode_q=%u/%u present_q=%u/%u "
                         "stall_ms=%u av_hold_ms=%u",
                         (unsigned long long)feedback.content_epoch, (unsigned long long)feedback.sequence, (unsigned)feedback.flags,
                         (unsigned)feedback.decoder_phase, (unsigned long long)feedback.last_frame_id_rx,
                         (unsigned long long)feedback.last_frame_id_decoded, (unsigned long long)feedback.last_frame_id_presented,
                         (unsigned)feedback.decode_queue_depth, (unsigned)feedback.decode_queue_capacity,
                         (unsigned)feedback.present_queue_depth, (unsigned)feedback.present_queue_capacity,
                         (unsigned)feedback.presentation_stall_ms, (unsigned)feedback.audio_sync_hold_ms);
        }
        pthread_mutex_unlock(&net->lock);
    }
    else if (type == WD_MSG_CLIENT_STATS && payload_size == sizeof(struct wd_client_stats_payload))
    {
        struct wd_client_stats_payload cs;
        memcpy(&cs, payload, sizeof(cs));

        if (cs.session_id == cfg->session_id && cs.connection_token == cfg->connection_token &&
            (cs.flags & ~WD_CLIENT_STATS_FLAG_MASK) == 0 && cs.audio_playback_state <= WD_CLIENT_AUDIO_PLAYBACK_STARVED &&
            cs.video_decoder_phase <= WD_VIDEO_DECODER_PHASE_RECOVERING && cs.video_waiting_keyframe <= 1 &&
            (cs.video_decode_queue_capacity == 0 || (cs.video_decode_queue_depth <= cs.video_decode_queue_capacity &&
                                                     cs.video_decode_queue_depth_max <= cs.video_decode_queue_capacity)))
        {
            pthread_mutex_lock(&net->lock);
            net->stats.client_stats_rx++;
            net->stats.client_udp_packets_rx += cs.udp_packets_rx;
            net->stats.client_udp_bytes_rx += cs.udp_bytes_rx;
            net->stats.client_tiles_completed += cs.udp_tiles_completed;
            net->stats.client_completed_packets += cs.udp_completed_packets;
            net->stats.client_partial_tiles_timed_out += cs.partial_tiles_timed_out;
            net->stats.client_old_generation_tiles += cs.udp_ignored_old_generation;
            net->stats.client_retx_requests_tx += cs.retx_requests_tx;
            net->stats.client_udp_interarrival_samples += cs.udp_interarrival_samples;
            net->stats.client_udp_interarrival_sum_ns += cs.udp_interarrival_sum_ns;
            net->stats.client_udp_interarrival_jitter_samples += cs.udp_interarrival_jitter_samples;
            net->stats.client_udp_interarrival_jitter_sum_ns += cs.udp_interarrival_jitter_sum_ns;
            if ((cs.flags & WD_CLIENT_STATS_RENDER_VISIBLE) != 0)
            {
                net->stats.client_render_visible_reports++;
            }
            else
            {
                net->stats.client_render_hidden_reports++;
            }
            if ((cs.flags & WD_CLIENT_STATS_WINDOW_FOCUSED) != 0)
            {
                net->stats.client_window_focused_reports++;
            }
            else
            {
                net->stats.client_window_unfocused_reports++;
            }
            if ((cs.flags & WD_CLIENT_STATS_GPU_PRESENT_CAPABLE) != 0)
            {
                net->stats.client_gpu_present_capable_reports++;
            }
            else
            {
                net->stats.client_gpu_present_incapable_reports++;
            }
            if (cs.udp_interarrival_max_ns > net->stats.client_udp_interarrival_max_ns)
            {
                net->stats.client_udp_interarrival_max_ns = cs.udp_interarrival_max_ns;
            }
            net->stats.client_render_frames += cs.render_frames;
            net->stats.client_present_samples += cs.present_samples;
            net->stats.client_present_sum_ns += cs.present_sum_ns;
            if (cs.present_max_ns > net->stats.client_present_max_ns)
            {
                net->stats.client_present_max_ns = cs.present_max_ns;
            }
            net->stats.client_input_present_samples += cs.input_present_samples;
            net->stats.client_input_present_sum_ns += cs.input_present_sum_ns;
            net->stats.client_video_frames_rx += cs.video_frames_rx;
            net->stats.client_video_bytes_rx += cs.video_bytes_rx;
            net->stats.client_video_frames_decoded += cs.video_frames_decoded;
            net->stats.client_video_frames_presented += cs.video_frames_presented;
            net->stats.client_video_decode_failed += cs.video_decode_failed;
            net->stats.client_video_publish_failed += cs.video_publish_failed;
            net->stats.client_video_control_frames_rx += cs.video_control_frames_rx;
            net->stats.client_video_need_keyframe_drops += cs.video_need_keyframe_drops;
            net->stats.client_video_decoder_resets += cs.video_decoder_resets;
            net->stats.client_video_decode_samples += cs.video_decode_samples;
            net->stats.client_video_decode_sum_ns += cs.video_decode_sum_ns;
            net->stats.client_video_messages_rx += cs.video_messages_rx;
            net->stats.client_video_data_frames_rx += cs.video_data_frames_rx;
            net->stats.client_video_invalid_frames_rx += cs.video_invalid_frames_rx;
            net->stats.client_video_stale_frames_dropped += cs.video_stale_frames_dropped;
            if (cs.video_last_frame_id_rx > net->stats.client_video_last_frame_id_rx)
            {
                net->stats.client_video_last_frame_id_rx = cs.video_last_frame_id_rx;
            }
            if (cs.video_last_frame_id_decoded > net->stats.client_video_last_frame_id_decoded)
            {
                net->stats.client_video_last_frame_id_decoded = cs.video_last_frame_id_decoded;
            }
            if (cs.video_last_frame_id_presented > net->stats.client_video_last_frame_id_presented)
            {
                net->stats.client_video_last_frame_id_presented = cs.video_last_frame_id_presented;
            }
            net->stats.client_video_present_latency_samples += cs.video_present_latency_samples;
            net->stats.client_video_present_latency_sum_ns += cs.video_present_latency_sum_ns;
            net->stats.client_video_gpu_frames_presented += cs.video_gpu_frames_presented;
            net->stats.client_video_gpu_present_failures += cs.video_gpu_present_failures;
            net->stats.client_video_gpu_present_fallbacks += cs.video_gpu_present_fallbacks;
            net->stats.client_tile_present_direct += cs.tile_present_direct;
            net->stats.client_tile_present_overflow_fallbacks += cs.tile_present_overflow_fallbacks;
            if (cs.tile_present_queue_depth_max > net->stats.client_tile_present_queue_depth_max)
            {
                net->stats.client_tile_present_queue_depth_max = cs.tile_present_queue_depth_max;
            }
            net->stats.client_lock_wait_samples += cs.lock_wait_samples;
            net->stats.client_lock_wait_sum_ns += cs.lock_wait_sum_ns;
            if (cs.lock_wait_max_ns > net->stats.client_lock_wait_max_ns)
            {
                net->stats.client_lock_wait_max_ns = cs.lock_wait_max_ns;
            }
            net->stats.client_audio_messages_rx += cs.audio_messages_rx;
            net->stats.client_audio_packets_rx += cs.audio_packets_rx;
            net->stats.client_audio_bytes_rx += cs.audio_bytes_rx;
            net->stats.client_audio_decode_failed += cs.audio_decode_failed;
            net->stats.client_audio_discontinuities += cs.audio_discontinuities;
            net->stats.client_audio_late_drops += cs.audio_late_drops;
            net->stats.client_audio_underflows += cs.audio_underflows;
            net->stats.client_audio_video_sync_holds += cs.audio_video_sync_holds;
            net->stats.client_audio_video_sync_drops += cs.audio_video_sync_drops;
            net->stats.client_video_decode_queue_drops += cs.video_decode_queue_drops;
            net->stats.client_video_decode_queue_depth = cs.video_decode_queue_depth;
            if (cs.video_decode_queue_depth_max > net->stats.client_video_decode_queue_depth_max)
            {
                net->stats.client_video_decode_queue_depth_max = cs.video_decode_queue_depth_max;
            }
            net->stats.client_video_decode_queue_capacity      = cs.video_decode_queue_capacity;
            net->stats.client_video_decoder_phase              = cs.video_decoder_phase;
            net->stats.client_video_waiting_keyframe           = cs.video_waiting_keyframe;
            net->stats.client_audio_video_sync_hold_current_ms = cs.audio_video_sync_hold_current_ms;
            if (cs.audio_video_sync_hold_max_ms > net->stats.client_audio_video_sync_hold_max_ms)
            {
                net->stats.client_audio_video_sync_hold_max_ms = cs.audio_video_sync_hold_max_ms;
            }
            net->stats.client_audio_video_startup_timeouts += cs.audio_video_startup_timeouts;
            net->stats.client_audio_video_startup_hold_ms = cs.audio_video_startup_hold_ms;
            net->stats.client_audio_playback_state        = cs.audio_playback_state;
            net->stats.client_video_queue_overflow_drops += cs.video_queue_overflow_drops;
            net->stats.client_video_queue_depth = cs.video_queue_depth;
            if (cs.video_queue_depth_max > net->stats.client_video_queue_depth_max)
            {
                net->stats.client_video_queue_depth_max = cs.video_queue_depth_max;
            }
            net->stats.client_video_oldest_pts_usec     = cs.video_oldest_pts_usec;
            net->stats.client_audio_video_delta_samples = cs.audio_video_delta_samples;
            net->stats.client_tile_frames_presented += cs.tile_frames_presented;
            if (cs.tile_content_epoch_presented > net->stats.client_tile_content_epoch_presented)
            {
                net->stats.client_tile_content_epoch_presented = cs.tile_content_epoch_presented;
            }
            if (cs.video_content_epoch_presented > net->stats.client_video_content_epoch_presented)
            {
                net->stats.client_video_content_epoch_presented = cs.video_content_epoch_presented;
            }
            pthread_mutex_unlock(&net->lock);
        }
    }
    else if (type == WD_MSG_LAUNCH_COMMAND && payload_size == sizeof(struct wd_launch_command_payload))
    {
        struct wd_launch_command_payload launch;
        memcpy(&launch, payload, sizeof(launch));
        if (wd_launch_command_payload_matches(&launch, cfg->session_id, cfg->connection_token))
        {
            pthread_mutex_lock(&net->lock);
            if (net->client_connected && net->session_id == launch.session_id && net->connection_token == launch.connection_token &&
                !net->launch_command_pending)
            {
                memcpy(net->launch_command, launch.command, sizeof(launch.command));
                net->launch_session_id       = launch.session_id;
                net->launch_connection_token = launch.connection_token;
                net->launch_command_pending  = true;
            }
            pthread_mutex_unlock(&net->lock);
        }
    }
    else if (type == WD_MSG_DISPLAY_RESIZE && payload_size == sizeof(struct wd_display_resize_payload))
    {
        struct wd_display_resize_payload resize;
        memcpy(&resize, payload, sizeof(resize));

        if (resize.session_id == cfg->session_id && resize.connection_token == cfg->connection_token && resize.width != 0 &&
            resize.height != 0)
        {
            if (wd_server_request_display_size(server, resize.width, resize.height))
            {
                pthread_mutex_lock(&net->lock);
                bool config_sent = publish_config_locked(server);
                if (config_sent)
                {
                    wd_server_fill_config(server, net->session_id, selected_udp_payload, cfg);
                }
                pthread_mutex_unlock(&net->lock);
                if (!config_sent)
                {
                    return false;
                }

                WD_LOG_INFO("client resized display to %ux%u", server->display_width, server->display_height);
            }
            else
            {
                WD_LOG_ERROR("rejected display resize to %ux%u", resize.width, resize.height);
            }
        }
    }

    return true;
}

static bool wd_server_begin_session(struct wd_server* server, const struct wd_client_hello_payload* offer,
                                    struct wd_negotiation_snapshot* snapshot) {
    struct wd_net_state*                 net                 = &server->net;
    const struct wd_client_hello_payload hello               = *offer;
    uint16_t                             previous_refresh_hz = (uint16_t)((server->output_refresh_mhz + 500u) / 1000u);
    if (previous_refresh_hz < WD_SERVER_MIN_REFRESH_HZ || previous_refresh_hz > WD_SERVER_MAX_REFRESH_HZ)
    {
        previous_refresh_hz = WD_SERVER_IDLE_REFRESH_HZ;
    }
    *snapshot = (struct wd_negotiation_snapshot){
        .width      = server->display_width,
        .height     = server->display_height,
        .refresh_hz = previous_refresh_hz,
    };

    const uint16_t requested_refresh_hz = wd_frame_rate_normalize_client_request(hello.requested_session_fps);
    const uint32_t requested_width      = hello.desired_width != 0 ? hello.desired_width : server->display_width;
    const uint32_t requested_height     = hello.desired_height != 0 ? hello.desired_height : server->display_height;
    if ((hello.desired_width == 0) != (hello.desired_height == 0) ||
        !wd_server_request_display_mode(server, requested_width, requested_height, requested_refresh_hz))
    {
        WD_LOG_ERROR("rejected requested client display mode %ux%u@%uHz", requested_width, requested_height, requested_refresh_hz);
        return false;
    }

    uint64_t connection_token = 0;
    uint64_t media_clock_id   = 0;
    if (!wd_connection_identity_generate(&connection_token, &media_clock_id))
    {
        WD_LOG_ERROR("failed to obtain secure randomness for connection identity");
        wd_server_rollback_failed_negotiation(server, snapshot);
        return false;
    }

    pthread_mutex_lock(&net->lock);

    /* Policy inputs and client feedback are session-scoped. Do not let a
     * previous tile/video owner influence the first controller sample of
     * the new connection. Lifetime log totals are maintained separately. */
    memset(&net->stats, 0, sizeof(net->stats));
    net->input_since_last_summary    = false;
    net->summary_input_sequence      = 0;
    net->input_since_last_fresh_tile = false;
    net->last_input_sequence         = 0;
    net->last_input_inject_ns        = 0;
    net->udp_send_pressure_log_ns    = 0;
    net->udp_send_pressure_drops     = 0;

    net->connection_token     = connection_token;
    net->media_clock_id       = media_clock_id;
    net->media_clock_start_ns = wd_now_ns();
    net->connection_epoch++;
    if (net->connection_epoch == 0)
    {
        net->connection_epoch = 1;
    }
    net->config_epoch++;
    if (net->config_epoch == 0)
    {
        net->config_epoch = 1;
    }
    net->content_epoch++;
    net->input_correlation_inflight_sequence = 0;
    if (net->content_epoch == 0)
    {
        net->content_epoch = 1;
    }

    net->session_id = wd_connection_next_session_id(net->session_id);

    pthread_mutex_unlock(&net->lock);
    return true;
}

struct wd_negotiated_media {
    bool     audio_limited;
    uint32_t video_codec, audio_bitrate;
    uint16_t audio_latency_ms;
    uint8_t  audio_channels;
    bool     video_feedback;
};
static struct wd_negotiated_media wd_server_select_media(struct wd_server* server, const struct wd_client_hello_payload* offer,
                                                         uint64_t selected_link_rate) {
    struct wd_net_state*                 net   = &server->net;
    const struct wd_client_hello_payload hello = *offer;
    const uint64_t                       effective_rate = wd_bandwidth_session_rate(selected_link_rate, hello.link_cap_kib_per_second);
    const bool limited = wd_audio_limit_for_rate(effective_rate, (hello.capabilities & WD_CLIENT_CAP_AUDIO_STREAM) != 0,
                                                 (hello.capabilities & WD_CLIENT_CAP_FORCE_AUDIO) != 0);
    if (limited)
        wd_log_status("Audio disabled at %llu B/s (below 1 MB/s). Client can use --force-audio.", (unsigned long long)effective_rate);
    const bool client_audio_capable = !limited && (hello.capabilities & WD_CLIENT_CAP_AUDIO_STREAM) != 0 &&
                                      (hello.audio_codecs & WD_AUDIO_CODEC_OPUS) != 0 && hello.audio_transport == WD_AUDIO_TRANSPORT_TCP &&
                                      hello.audio_max_channels >= 1 && net->audio_stream && wd_audio_stream_prepare(net->audio_stream);
    const uint32_t audio_bitrate =
        client_audio_capable ? wd_bandwidth_audio_select_bitrate(effective_rate, WD_AUDIO_BITRATE_DEFAULT, WD_AUDIO_BITRATE_MIN) : 0;
    uint32_t selected_video_codec = 0;
    if ((hello.capabilities & WD_CLIENT_CAP_VIDEO_STREAM) != 0 && hello.video_transport == WD_VIDEO_TRANSPORT_TCP)
    {
        const uint64_t                 rate = effective_rate;
        const struct wd_bandwidth_plan plan = wd_bandwidth_plan_build(rate, WD_BANDWIDTH_MODE_VIDEO, audio_bitrate != 0, audio_bitrate);
        const uint32_t target = wd_bandwidth_video_target_kib(plan.video_bytes_per_second, hello.video_bitrate_kib_per_second);
        const uint16_t fps = wd_frame_rate_normalize_client_request(hello.requested_session_fps);
        const struct wd_video_caps decode = {hello.video_codecs, hello.video_hw_codecs, hello.video_decode_cpus};

        pthread_mutex_lock(&net->video_encoder_lock);
        const struct wd_video_caps encode = wd_video_encoder_capabilities(net->video_encoder);
        pthread_mutex_unlock(&net->video_encoder_lock);

        selected_video_codec = wd_video_choose_codec(encode, decode, server->display_width, server->display_height, fps, target);
        WD_LOG_INFO("video negotiation: codec=%s display=%ux%u fps=%u target_kib=%u encode=0x%x hw_encode=0x%x encode_cpus=%u "
                    "decode=0x%x hw_decode=0x%x decode_cpus=%u",
                    wd_video_codec_name(selected_video_codec), server->display_width, server->display_height, fps, target,
                    encode.codecs, encode.hardware, encode.cpus, decode.codecs, decode.hardware, decode.cpus);
    }
    const bool client_video_feedback = selected_video_codec != 0 && (hello.capabilities & WD_CLIENT_CAP_VIDEO_FEEDBACK) != 0;
    const uint8_t  selected_audio_channels = client_audio_capable && hello.audio_max_channels >= 2 ? 2 : (client_audio_capable ? 1 : 0);
    const uint16_t selected_audio_latency_ms =
        client_audio_capable && hello.audio_target_latency_ms != 0 ? hello.audio_target_latency_ms : WD_AUDIO_TARGET_LATENCY_MS_DEFAULT;
    return (struct wd_negotiated_media){
        .video_codec      = selected_video_codec,
        .video_feedback   = client_video_feedback,
        .audio_limited    = limited,
        .audio_bitrate    = audio_bitrate,
        .audio_channels   = selected_audio_channels,
        .audio_latency_ms = selected_audio_latency_ms,
    };
}

static void wd_server_apply_offer_locked(struct wd_server* server, const struct wd_client_hello_payload* offered,
                                         const struct wd_negotiated_media* media, uint16_t selected_udp_payload,
                                         uint64_t selected_link_rate) {
    struct wd_net_state*                 net                  = &server->net;
    const struct wd_client_hello_payload hello                = *offered;
    const uint32_t                       selected_video_codec = media->video_codec, selected_audio_bitrate = media->audio_bitrate;
    const uint8_t                        selected_audio_channels   = media->audio_channels;
    const uint16_t                       selected_audio_latency_ms = media->audio_latency_ms;
    const bool                           client_video_tcp = selected_video_codec != 0, client_video_feedback = media->video_feedback;
    const bool                           client_audio_tcp = selected_audio_bitrate != 0;
    net->udp_payload_target                               = selected_udp_payload;
    net->video_stream_negotiated                          = client_video_tcp;
    net->video_feedback_negotiated                        = client_video_feedback;
    net->video_codecs                                     = client_video_tcp ? selected_video_codec : 0;
    net->video_transport                                  = client_video_tcp ? WD_VIDEO_TRANSPORT_TCP : 0;
    net->audio_stream_negotiated                          = client_audio_tcp;
    net->audio_codec                                      = client_audio_tcp ? WD_AUDIO_CODEC_OPUS : 0;
    net->audio_transport                                  = client_audio_tcp ? WD_AUDIO_TRANSPORT_TCP : 0;
    net->audio_channels                                   = selected_audio_channels;
    net->audio_target_latency_ms                          = client_audio_tcp ? selected_audio_latency_ms : 0;
    net->tcp_cap_kib                                      = hello.link_cap_kib_per_second;
    net->tcp_tile_backlog                                 = false;
    net->audio_limited                                    = media->audio_limited;
    net->compact_generations                              = (hello.capabilities & WD_CLIENT_CAP_COMPACT) != 0;
    net->audio_bitrate                                    = client_audio_tcp ? selected_audio_bitrate : 0;
    if (client_audio_tcp)
    {
        net->audio_epoch++;
        if (net->audio_epoch == 0)
        {
            net->audio_epoch = 1;
        }
    }
    wd_stream_policy_set_link_rate(&net->stream_policy, selected_link_rate, client_audio_tcp, selected_audio_bitrate);
    wd_stream_policy_begin_session(&net->stream_policy, &hello, net->content_epoch);
    WD_LOG_INFO("bandwidth plan: mode=tiles link_safe=%llu KiB/s fresh=%llu KiB/s repair=%llu KiB/s "
                "audio_required=%llu KiB/s audio_reserved=%llu KiB/s audio_cap=%llu KiB/s control=%llu KiB/s overhead=%llu KiB/s",
                (unsigned long long)(net->stream_policy.safe_link_bytes_per_second / 1024ull),
                (unsigned long long)(net->stream_policy.tile_fresh_bytes_per_second / 1024ull),
                (unsigned long long)(net->stream_policy.tile_repair_bytes_per_second / 1024ull),
                (unsigned long long)(net->stream_policy.audio_required_bytes_per_second / 1024ull),
                (unsigned long long)(net->stream_policy.audio_reserved_bytes_per_second / 1024ull),
                (unsigned long long)(net->stream_policy.audio_cap_bytes_per_second / 1024ull),
                (unsigned long long)(net->stream_policy.control_bytes_per_second / 1024ull),
                (unsigned long long)(net->stream_policy.overhead_bytes_per_second / 1024ull));
    WD_LOG_INFO(
        "video mode control: mode=%s bitrate_kib=%u min_dirty_pct=%u enter_seconds=%u exit_dirty_pct=%u exit_seconds=%u negotiated=%s",
        wd_video_mode_name(net->stream_policy.video_mode), net->stream_policy.video_bitrate_kib_per_second,
        net->stream_policy.video_min_dirty_percent, net->stream_policy.video_enter_seconds, net->stream_policy.video_exit_dirty_percent,
        net->stream_policy.video_exit_seconds, client_video_tcp ? "yes" : "no");
}

static void wd_server_publish_session_locked(struct wd_server* server, const struct wd_endpoint* client_udp_addr, bool video_ready) {
    struct wd_net_state* net = &server->net;
    net->stats.tcp_input_channel_accepted++;
    net->stats.tcp_selection_channel_accepted++;
    if (video_ready)
    {
        net->stats.tcp_video_channel_accepted++;
    }
    WD_LOG_INFO("tile transport: selected=%s", net->tile_transport == WD_TILE_TCP ? "tcp" : "udp");
    net->client_udp_addr       = *client_udp_addr;
    net->client_connected      = true;
    net->config_update_pending = net->security != NULL;
    net->config_update_sent_ns = net->security ? wd_now_ns() : 0;
    if (net->control_tx)
    {
        (void)wd_async_tcp_sender_drop_message_type(net->control_tx, WD_MSG_TILE_GENERATION_SUMMARY);
    }
    net->summary_epoch++;
    if (net->summary_epoch == 0)
    {
        net->summary_epoch = 1;
    }
    net->dirty_region_cursor = 0;
    wd_dirty_region_scheduler_reset(net->dirty_region_scheduler);
    if (net->dirty_region_queued)
    {
        memset(net->dirty_region_queued, 0, server->total_tiles * sizeof(*net->dirty_region_queued));
    }
    if (net->dirty_region_enqueued_ns)
    {
        memset(net->dirty_region_enqueued_ns, 0, server->total_tiles * sizeof(*net->dirty_region_enqueued_ns));
    }
    net->dirty_region_count = 0;
    if (net->dirty_queued)
    {
        memset(net->dirty_queued, 0, server->total_tiles * sizeof(*net->dirty_queued));
    }
    if (net->dirty_queue_enqueued_ns)
    {
        memset(net->dirty_queue_enqueued_ns, 0, server->total_tiles * sizeof(*net->dirty_queue_enqueued_ns));
    }
    if (net->retransmit_queued)
    {
        memset(net->retransmit_queued, 0, server->total_tiles * sizeof(*net->retransmit_queued));
    }
    if (net->retransmit_queue_enqueued_ns)
    {
        memset(net->retransmit_queue_enqueued_ns, 0, server->total_tiles * sizeof(*net->retransmit_queue_enqueued_ns));
    }
    if (net->retransmit_requested_generation)
    {
        memset(net->retransmit_requested_generation, 0, server->total_tiles * sizeof(*net->retransmit_requested_generation));
    }
    if (net->summary_dirty_tiles)
    {
        memset(net->summary_dirty_tiles, 0, server->total_tiles * sizeof(*net->summary_dirty_tiles));
    }
    net->dirty_queue_read       = 0;
    net->dirty_queue_write      = 0;
    net->dirty_queue_count      = 0;
    net->retransmit_queue_count = 0;
    net->summary_dirty_count    = 0;
    wd_stream_invalidate_all_tiles_locked(server);
    wd_server_request_full_refresh(server);
    wd_frame_pacing_reset(&net->stream_policy.frame_pacing);
    server->last_summary_ns       = 0;
    server->last_delta_summary_ns = 0;
    WD_LOG_DEBUG("waiting for compositor-owned full refresh for new client");

    net->stats.tcp_hello_rx++;
    net->stats.tcp_config_tx++;

    net->key_queue_count                     = 0;
    net->pointer_queue_count                 = 0;
    net->key_state_reset_pending             = true;
    net->pointer_state_reset_pending         = true;
    net->input_since_last_summary            = false;
    net->summary_input_sequence              = 0;
    net->input_since_last_fresh_tile         = false;
    net->last_input_sequence                 = 0;
    net->last_input_inject_ns                = 0;
    net->input_correlation_inflight_sequence = 0;

    free(net->clipboard_text);
    net->clipboard_text          = NULL;
    net->clipboard_text_size     = 0;
    net->clipboard_text_pending  = false;
    net->clipboard_paste_pending = false;

    free(net->primary_text);
    net->primary_text              = NULL;
    net->primary_text_size         = 0;
    net->primary_text_pending      = false;
    net->clipboard_request_pending = false;
    net->primary_request_pending   = false;
    wd_cursor_queue_current_locked(server);
}

static void wd_server_retire_session_locked(struct wd_server* server) {
    struct wd_net_state* net    = &server->net;
    net->client_connected       = false;
    net->launch_command_pending = false;
    net->connection_epoch++;
    if (net->connection_epoch == 0)
    {
        net->connection_epoch = 1;
    }
    net->content_epoch++;
    if (net->content_epoch == 0)
    {
        net->content_epoch = 1;
    }
    net->config_update_pending = false;
    net->config_update_sent_ns = 0;
    wd_stream_video_reset_locked(server, "client disconnected", false, false);
    net->video_stream_negotiated             = false;
    net->video_feedback_negotiated           = false;
    net->video_codecs                        = 0;
    net->video_transport                     = 0;
    net->audio_stream_negotiated             = false;
    net->audio_codec                         = 0;
    net->audio_transport                     = 0;
    net->audio_channels                      = 0;
    net->audio_target_latency_ms             = 0;
    net->audio_bitrate                       = 0;
    net->key_queue_count                     = 0;
    net->pointer_queue_count                 = 0;
    net->key_state_reset_pending             = true;
    net->pointer_state_reset_pending         = true;
    net->input_since_last_summary            = false;
    net->summary_input_sequence              = 0;
    net->input_since_last_fresh_tile         = false;
    net->last_input_sequence                 = 0;
    net->last_input_inject_ns                = 0;
    net->input_correlation_inflight_sequence = 0;

    free(net->clipboard_text);
    net->clipboard_text          = NULL;
    net->clipboard_text_size     = 0;
    net->clipboard_text_pending  = false;
    net->clipboard_paste_pending = false;

    free(net->primary_text);
    net->primary_text              = NULL;
    net->primary_text_size         = 0;
    net->primary_text_pending      = false;
    net->clipboard_request_pending = false;
    net->primary_request_pending   = false;
}

static void wd_server_dispatch_selection(struct wd_server* server, const struct wd_server_config_payload* cfg,
                                         const struct wd_tcp_message* selection_message) {
    struct wd_net_state* net = &server->net;
    if (selection_message->message_type == WD_MSG_FILE)
    {
        uint8_t  response[sizeof(struct wd_file_header) + WD_FILE_CHUNK];
        uint32_t n = wd_file_step(server->file_transfer, cfg->session_id, cfg->connection_token, selection_message->payload,
                                  selection_message->payload_size, response);
        if (n)
        {
            pthread_mutex_lock(&net->lock);
            bool ok = net->selection_tx && wd_net_selection_ready(net) &&
                      wd_async_tcp_send_message(net->selection_tx, net->selection_tcp_fd, WD_MSG_FILE, response, n);
            pthread_mutex_unlock(&net->lock);
            if (!ok)
                WD_LOG_WARN("File transfer paused. Reconnect to resume.");
        }
        return;
    }
    if ((selection_message->message_type == WD_MSG_CLIPBOARD_SET || selection_message->message_type == WD_MSG_PRIMARY_SET) &&
        selection_message->payload_size >= sizeof(struct wd_selection_payload_header))
    {
        pthread_mutex_lock(&net->lock);
        net->stats.tcp_selection_channel_rx++;
        wd_clipboard_queue_client_set_locked(net, cfg->session_id, cfg->connection_token, selection_message->payload,
                                             selection_message->payload_size, selection_message->message_type == WD_MSG_PRIMARY_SET);
        pthread_mutex_unlock(&net->lock);
        wd_server_wake_input(server);
    }
    else if (selection_message->message_type == WD_MSG_CLIPBOARD_PASTE && selection_message->payload_size == 0)
    {
        pthread_mutex_lock(&net->lock);
        net->stats.tcp_selection_channel_rx++;
        wd_clipboard_queue_client_paste_locked(net);
        pthread_mutex_unlock(&net->lock);
        wd_server_wake_input(server);
    }
    else if (selection_message->message_type == WD_MSG_PRIMARY_PASTE &&
             selection_message->payload_size == sizeof(struct wd_pointer_event_payload))
    {
        struct wd_pointer_event_payload pointer;
        memcpy(&pointer, selection_message->payload, sizeof(pointer));
        if (wd_pointer_event_payload_is_valid(&pointer, sizeof(pointer)) && pointer.session_id == cfg->session_id &&
            pointer.connection_token == cfg->connection_token && pointer.event_type == WD_POINTER_EVENT_BUTTON &&
            pointer.button == WD_INPUT_BUTTON_MIDDLE && pointer.button_state == WD_POINTER_BUTTON_PRESSED)
        {
            const uint64_t server_rx_timestamp_ns = wd_now_ns();

            pthread_mutex_lock(&net->lock);
            net->stats.tcp_selection_channel_rx++;
            wd_pointer_queue_click_locked(net, &pointer, server_rx_timestamp_ns);
            pthread_mutex_unlock(&net->lock);
            wd_server_wake_input(server);
        }
    }
    else if ((selection_message->message_type == WD_MSG_CLIPBOARD_REQUEST || selection_message->message_type == WD_MSG_PRIMARY_REQUEST) &&
             selection_message->payload_size == 0)
    {
        pthread_mutex_lock(&net->lock);
        net->stats.tcp_selection_channel_rx++;
        wd_clipboard_queue_client_request_locked(net, selection_message->message_type == WD_MSG_PRIMARY_REQUEST);
        pthread_mutex_unlock(&net->lock);
        wd_server_wake_input(server);
    }
}

#if WD_SECURITY_BACKEND_BUILT
enum wd_secure_server_phase {
    WD_SECURE_SERVER_HELLO,
    WD_SECURE_SERVER_MAIN_PATH,
    WD_SECURE_SERVER_MTU_PATH,
    WD_SECURE_SERVER_PROBE_START,
    WD_SECURE_SERVER_PROBE_SEND,
    WD_SECURE_SERVER_PROBE_RESULT,
    WD_SECURE_SERVER_LINK,
    WD_SECURE_SERVER_CONFIG,
    WD_SECURE_SERVER_BIND,
    WD_SECURE_SERVER_ACTIVE,
};

struct wd_secure_probe_slot {
    struct wd_security_probe_ticket ticket;
    struct wd_buffer*               buffer;
    bool                            completed, sent;
};

struct wd_secure_server_session {
    struct wd_secure_admission           admission;
    struct wd_secure_control_negotiation negotiation;
    struct wd_security_session_registry* registry;
    wd_security_handle                   control, path[2];
    struct wd_async_udp_sender*          probe_tx;
    struct wd_secure_probe_slot          probes[WD_SECURITY_RUNTIME_PROBE_BATCH];
    struct wd_negotiation_snapshot       snapshot;
    struct wd_client_hello_payload       hello;
    struct wd_server_config_payload      config;
    enum wd_secure_server_phase          phase;
    wd_security_handle                   audio_generation;
    int                                  mtu_fd;
    unsigned int                         probe_domain;
    uint16_t                             probe_count, selected_payload;
    uint64_t                             selected_rate, bind_deadline;
    bool                                 tcp_tiles;
    bool                                 prepared, link_sent, probe_started;
};

static struct wd_security_control* wd_live_control(struct wd_secure_server_session* s) {
    return wd_security_session_control(s->registry, s->control);
}
static struct wd_security_path* wd_live_path(struct wd_secure_server_session* s, unsigned int index) {
    return wd_security_session_path(s->registry, s->path[index]);
}

static bool wd_create_secure_sender(struct wd_async_tcp_sender** sender, uint64_t generation, int wake, uint64_t bytes) {
    if (!wd_async_tcp_sender_create_secure(sender, generation))
        return false;
    wd_async_tcp_sender_set_max_pending_bytes(*sender, bytes);
    wd_async_tcp_sender_set_secure_wake(*sender, wake);
    return true;
}

static void wd_secure_server_free_probes(struct wd_secure_server_session* s) {
    wd_async_udp_sender_abort(s->probe_tx);
    s->probe_tx = NULL;
    for (size_t i = 0; i < WD_SECURITY_RUNTIME_PROBE_BATCH; ++i)
    {
        wd_buffer_release(s->probes[i].buffer);
        s->probes[i] = (struct wd_secure_probe_slot){0};
    }
}

static void wd_secure_server_reset_locked(struct wd_server* server, struct wd_secure_server_session* s) {
    struct wd_net_state* net = &server->net;
    net->secure_control      = NULL;
    net->secure_main_path    = NULL;
    net->secure_input = net->secure_selection = net->secure_video = 0;
    net->secure_transport_failed                                  = false;
    if (s->prepared)
    {
        wd_server_retire_session_locked(server);
        wd_async_udp_sender_abort(net->udp_tx);
        net->udp_tx             = NULL;
        net->udp_tx_queued_seen = net->udp_tx_completed_seen = net->udp_tx_failed_seen = 0;
        net->udp_tx_sqe_exhausted_seen = net->udp_tx_submit_calls_seen = net->udp_tx_partial_submits_seen = 0;
    }
    wd_async_tcp_sender_destroy(net->control_tx);
    wd_async_tcp_sender_destroy(net->selection_tx);
    wd_async_tcp_sender_destroy(net->video_tx);
    net->control_tx = net->selection_tx = net->video_tx = NULL;
    /* All probe callbacks finish before their slot is reused. The callbacks
     * never dereference a path that admission may already have revoked. */
    wd_secure_server_free_probes(s);
    wd_close_fd(&s->mtu_fd);
    wd_secure_control_negotiation_clear(&s->negotiation);
    s->control = s->path[0] = s->path[1] = 0;
    s->phase                             = WD_SECURE_SERVER_HELLO;
    s->probe_domain = s->probe_count = 0;
    s->selected_payload              = wd_security_probe_fallback_payload();
    s->selected_rate                 = WD_UDP_RATE_DEFAULT_BYTES_PER_SECOND;
    s->audio_generation              = 0;
    s->tcp_tiles = s->prepared = s->link_sent = s->probe_started = false;
}

static int wd_secure_server_path(struct wd_secure_server_session* s, unsigned int index, int fd, uint64_t now) {
    struct wd_security_control* control = wd_live_control(s);
    if (!s->path[index])
    {
        struct wd_security_path*    path   = NULL;
        enum wd_security_udp_domain domain = index ? WD_SECURITY_UDP_DOMAIN_MTU : WD_SECURITY_UDP_DOMAIN_MAIN;
        int                         rc     = wd_security_path_create(&path, control, domain, fd, now);
        if (rc == -EAGAIN)
            return 0;
        if (rc)
            return rc;
        rc = wd_security_session_track_path(s->registry, s->control, path, &s->path[index]);
        if (rc)
        {
            wd_security_path_destroy(path);
            return rc;
        }
        return 2;
    }
    struct wd_security_path* path = wd_live_path(s, index);
    if (!path)
        return -ESTALE;
    if (wd_security_path_ready(path))
        return 1;

    uint8_t        wire[WD_SECURITY_UDP_OVERHEAD_BYTES + WD_SECURITY_PATH_TOKEN_BYTES];
    const uint64_t now_ms = now / WD_NSEC_PER_MSEC;
    for (unsigned int i = 0; i < WD_SECURITY_RUNTIME_PROBE_BATCH; ++i)
    {
        struct wd_endpoint source;
        socklen_t          len   = sizeof(source);
        ssize_t            bytes = recvfrom(fd, wire, sizeof(wire), MSG_DONTWAIT | MSG_TRUNC, (struct sockaddr*)&source, &len);
        if (bytes < 0)
        {
            if (errno == EINTR)
                continue;
            if (errno == EAGAIN)
                break;
            return -errno;
        }
        size_t unused = 0;
        if (bytes == sizeof(wire) && wd_endpoint_valid(&source, len))
            (void)wd_security_path_receive(path, fd, &source, wire, (size_t)bytes, NULL, 0, &unused, now_ms);
    }
    int rc = wd_security_path_confirm(path, now);
    if (!rc)
        return 2;
    if (rc != -EACCES && rc != -EAGAIN)
        return rc;

    size_t bytes = 0;
    rc           = wd_security_path_challenge(path, wire, sizeof(wire), &bytes, now_ms);
    if (rc == -EAGAIN || rc == -EACCES)
        return 0;
    if (rc)
        return rc;
    struct wd_endpoint peer;
    int                send_fd;
    if (wd_security_path_peer(path, &send_fd, &peer))
        return -ESTALE;
    (void)sendto(send_fd, wire, bytes, MSG_DONTWAIT, (struct sockaddr*)&peer, wd_endpoint_len(&peer));
    return 2;
}

static int wd_secure_queue_probe_start(struct wd_secure_server_session* s, struct wd_net_state* net, uint64_t now) {
    uint16_t                                type;
    const void*                             payload;
    uint32_t                                size;
    const struct wd_mtu_probe_start_payload mtu = {
        .session_id       = net->session_id,
        .connection_token = net->connection_token,
        .probe_count      = wd_security_probe_mtu_count(),
    };
    const struct wd_throughput_probe_start_payload throughput = {
        .session_id       = net->session_id,
        .connection_token = net->connection_token,
        .probe_count      = UINT8_MAX,
        .payload_size     = s->selected_payload,
        .duration_ms      = WD_THROUGHPUT_PROBE_DURATION_MS,
    };
    if (s->probe_domain)
    {
        type    = WD_MSG_MTU_PROBE_START;
        payload = &mtu;
        size    = sizeof(mtu);
    }
    else
    {
        type    = WD_MSG_THROUGHPUT_PROBE_START;
        payload = &throughput;
        size    = sizeof(throughput);
    }
    struct wd_buffer* frame = wd_buffer_alloc(WD_TCP_HEADER_WIRE_SIZE + size);
    if (!frame)
        return -ENOMEM;
    uint8_t* data = wd_buffer_data(frame);
    int      rc   = -EPROTO;
    if (wd_tcp_frame_header_encode(data, type, size))
    {
        memcpy(data + WD_TCP_HEADER_WIRE_SIZE, payload, size);
        rc = wd_security_control_queue(wd_live_control(s), frame, now);
    }
    wd_buffer_release(frame);
    if (rc == -EAGAIN)
        return 0;
    if (rc)
        return rc;
    s->probe_count   = 0;
    s->probe_started = false;
    s->phase         = WD_SECURE_SERVER_PROBE_SEND;
    return 2;
}

static void wd_secure_probe_completion(void* context, bool sent) {
    struct wd_secure_probe_slot* slot = context;
    slot->completed                   = true;
    slot->sent                        = sent;
}

static int wd_secure_server_send_probe(struct wd_secure_server_session* s, struct wd_net_state* net, uint64_t now) {
    struct wd_security_path*    path    = wd_live_path(s, s->probe_domain);
    struct wd_security_control* control = wd_live_control(s);
    if (!path || !control)
        return -ESTALE;
    if (!s->probe_started)
    {
        if (wd_security_control_queued(control) || wd_security_control_pending_ciphertext(control))
            return 0;
        if (!s->probe_tx && !wd_async_udp_sender_create(&s->probe_tx, WD_SECURITY_RUNTIME_PROBE_BATCH))
            return -ENOMEM;
        int rc = wd_security_probe_begin(path, now);
        if (rc)
            return rc;
        s->probe_started = true;
    }

    wd_async_udp_sender_reap(s->probe_tx);
    int                fd;
    struct wd_endpoint peer;
    if (wd_security_path_peer(path, &fd, &peer))
        return -ESTALE;
    const uint64_t deadline = wd_security_probe_deadline_ns(path);
    bool           done     = !deadline || now >= deadline;
    bool           progress = false;
    for (size_t i = 0; i < WD_SECURITY_RUNTIME_PROBE_BATCH; ++i)
    {
        struct wd_secure_probe_slot* slot = &s->probes[i];
        if (slot->completed)
        {
            int rc          = wd_security_probe_complete(&slot->ticket, slot->sent ? (ssize_t)slot->ticket.wire_size : -EIO);
            slot->completed = false;
            if (rc)
                return rc;
            progress = true;
        }
        if (s->probe_domain && s->probe_count >= wd_security_probe_mtu_count())
            done = true;
        if (done || slot->ticket.owner)
            continue;
        size_t capacity =
            s->probe_domain ? WD_IPV4_UDP_PAYLOAD_MAX : s->selected_payload + WD_UDP_TILE_HEADER_MIN_SIZE + WD_SECURITY_UDP_OVERHEAD_BYTES;
        if (!slot->buffer || wd_buffer_size(slot->buffer) < capacity)
        {
            wd_buffer_release(slot->buffer);
            slot->buffer = wd_buffer_alloc(capacity);
            if (!slot->buffer)
                return -ENOMEM;
        }
        size_t bytes = 0;
        int    rc    = wd_security_probe_seal(path, WD_TILE_64x64, net->content_epoch, wd_buffer_data(slot->buffer), capacity, &bytes,
                                              &slot->ticket, wd_now_ns());
        if (rc == -ETIMEDOUT || rc == -ENODATA)
        {
            done = true;
            continue;
        }
        if (rc)
            return rc;
        if (s->probe_domain)
            ++s->probe_count;
        enum wd_async_udp_send_status queued = wd_async_udp_send_packet_owned(s->probe_tx, fd, &peer, NULL, 0, slot->buffer, 0,
                                                                              (uint32_t)bytes, wd_secure_probe_completion, slot);
        if (queued != WD_ASYNC_UDP_SEND_QUEUED)
        {
            (void)wd_security_probe_complete(&slot->ticket, -EIO);
            if (!s->probe_domain)
                done = true;
        }
        progress = true;
    }
    (void)wd_async_udp_sender_flush(s->probe_tx);
    if (done)
    {
        const int rc = wd_security_probe_finish(path);
        if (rc && rc != -EAGAIN)
            return rc;
        if (!rc)
        {
            s->phase = WD_SECURE_SERVER_PROBE_RESULT;
            return 2;
        }
    }
    return progress ? 2 : 0;
}

static int wd_secure_server_advance_locked(struct wd_server* server, struct wd_secure_server_session* s, uint64_t now) {
    struct wd_net_state* net = &server->net;
    switch (s->phase)
    {
    case WD_SECURE_SERVER_MAIN_PATH: {
        int rc = wd_secure_server_path(s, 0, net->udp_fd, now);
        if (rc == -ETIMEDOUT && s->hello.tile_transport == WD_TILE_AUTO)
        {
            WD_LOG_INFO("authenticated UDP path timed out, selecting TCP tiles");
            s->tcp_tiles = true;
            wd_close_fd(&s->mtu_fd);
            s->phase = WD_SECURE_SERVER_LINK;
            return 2;
        }
        if (rc != 1)
            return rc;
        s->phase = WD_SECURE_SERVER_MTU_PATH;
        return 2;
    }
    case WD_SECURE_SERVER_MTU_PATH: {
        int rc = s->mtu_fd >= 0 ? wd_secure_server_path(s, 1, s->mtu_fd, now) : -ETIMEDOUT;
        if (rc == -ETIMEDOUT)
        {
            if (s->path[1])
                (void)wd_security_session_retire(s->registry, s->path[1]);
            s->path[1] = 0;
            wd_close_fd(&s->mtu_fd);
        }
        else if (rc != 1)
            return rc;
        s->probe_domain = rc == 1 ? 1u : 0u;
        s->phase        = WD_SECURE_SERVER_PROBE_START;
        return 2;
    }
    case WD_SECURE_SERVER_PROBE_START:
        return wd_secure_queue_probe_start(s, net, now);
    case WD_SECURE_SERVER_PROBE_SEND:
        return wd_secure_server_send_probe(s, net, now);
    case WD_SECURE_SERVER_LINK:
        if (!s->link_sent)
        {
            const struct wd_link_probe_payload ping = {
                .session_id       = net->session_id,
                .connection_token = net->connection_token,
                .sequence         = 1,
                .timestamp_ns     = now,
            };
            int rc = wd_secure_control_negotiation_ping(&s->negotiation, &ping);
            if (rc)
                return rc;
            s->link_sent = true;
            return 2;
        }
        return 0;
    default:
        return 0;
    }
}

static int wd_secure_server_receive(struct wd_server* server, struct wd_secure_server_session* s, const struct wd_tcp_message* message,
                                    uint64_t now) {
    struct wd_net_state* net = &server->net;
    if (s->phase == WD_SECURE_SERVER_ACTIVE)
        return wd_server_dispatch_established_control(server, &s->config, s->selected_payload, message, wd_server_send_secure_config_locked)
                   ? 0
                   : -EPROTO;
    if (s->phase == WD_SECURE_SERVER_HELLO && message->message_type == WD_MSG_CLIENT_HELLO)
    {
        memcpy(&s->hello, message->payload, sizeof(s->hello));
        if (!wd_client_hello_payload_is_valid(&s->hello, sizeof(s->hello)) || !wd_server_begin_session(server, &s->hello, &s->snapshot))
            return -EPROTO;
        s->prepared = true;
        if (s->hello.tile_transport == WD_TILE_TCP)
        {
            s->tcp_tiles = true;
            s->phase = WD_SECURE_SERVER_LINK;
            return 0;
        }
        s->mtu_fd = wd_create_udp_mtu_probe_socket(net->listen_address.sin_family);
        if (s->mtu_fd >= 0)
        {
            struct wd_endpoint bind_address = net->listen_address;
            if (bind(s->mtu_fd, (struct sockaddr*)&bind_address, wd_endpoint_len(&bind_address)) < 0)
                wd_close_fd(&s->mtu_fd);
        }
        s->phase = WD_SECURE_SERVER_MAIN_PATH;
        return 0;
    }

    pthread_mutex_lock(&net->lock);
    int rc = -EPROTO;
    if (s->phase == WD_SECURE_SERVER_PROBE_RESULT && s->probe_domain && message->message_type == WD_MSG_MTU_PROBE_RESULT)
    {
        s->selected_payload = wd_security_probe_selected_payload(wd_live_control(s));
        if (s->path[1])
            (void)wd_security_session_retire(s->registry, s->path[1]);
        s->path[1] = 0;
        wd_close_fd(&s->mtu_fd);
        s->probe_domain = 0;
        s->phase        = WD_SECURE_SERVER_PROBE_START;
        rc              = 0;
    }
    else if (s->phase == WD_SECURE_SERVER_PROBE_RESULT && !s->probe_domain && message->message_type == WD_MSG_THROUGHPUT_PROBE_RESULT)
    {
        struct wd_throughput_probe_result_payload report;
        memcpy(&report, message->payload, sizeof(report));
        s->tcp_tiles = report.packets_received == 0 && s->hello.tile_transport == WD_TILE_AUTO;
        if (!report.packets_received && !s->tcp_tiles)
        {
            pthread_mutex_unlock(&net->lock);
            return -ENETUNREACH;
        }
        s->selected_rate = wd_security_probe_selected_rate(wd_live_control(s));
        wd_secure_server_free_probes(s);
        s->phase = WD_SECURE_SERVER_LINK;
        rc       = 0;
    }
    else if (s->phase == WD_SECURE_SERVER_LINK && message->message_type == WD_MSG_LINK_PROBE_PONG)
    {
        uint64_t rtt = 0;
        if (wd_secure_control_negotiation_receive(&s->negotiation, s->control, message, now, &rtt) == 1)
        {
            wd_net_derive_link_profile(net, rtt, 0);
            s->phase = WD_SECURE_SERVER_CONFIG;
            rc       = 0;
        }
    }
    pthread_mutex_unlock(&net->lock);
    return rc;
}

static int wd_secure_server_publish_config(struct wd_server* server, struct wd_secure_server_session* s, uint64_t now) {
    struct wd_net_state*             net   = &server->net;
    if (s->tcp_tiles)
    {
        s->selected_payload = WD_TCP_TILE_PAYLOAD_MAX;
        s->selected_rate = WD_UDP_RATE_DEFAULT_BYTES_PER_SECOND;
    }
    const struct wd_negotiated_media media = wd_server_select_media(server, &s->hello, s->selected_rate);
    pthread_mutex_lock(&net->lock);
    net->tile_transport = s->tcp_tiles ? WD_TILE_TCP : WD_TILE_UDP;
    wd_server_apply_offer_locked(server, &s->hello, &media, s->selected_payload, s->selected_rate);
    wd_server_fill_config(server, net->session_id, s->selected_payload, &s->config);
    struct wd_security_control* control = wd_live_control(s);
    struct wd_security_keys*    keys    = wd_security_control_keys(control);
    int                         rc      = wd_security_keys_allow(keys, WD_SECURITY_CHANNEL_INPUT, 1);
    if (!rc)
        rc = wd_security_keys_allow(keys, WD_SECURITY_CHANNEL_SELECTION, 1);
    if (!rc && media.video_codec)
        rc = wd_security_keys_allow(keys, WD_SECURITY_CHANNEL_VIDEO, 1);
    if (!rc && media.audio_bitrate)
        rc = wd_security_keys_allow(keys, WD_SECURITY_CHANNEL_AUDIO, 1);
    if (!rc)
        rc = wd_secure_control_negotiation_config(&s->negotiation, &s->config);
    if (!rc)
    {
        wd_security_control_pause_negotiation_read(control);
        s->bind_deadline = now + wd_tcp_aux_accept_timeout_ns(s->config.link_rtt_ms);
        s->phase         = WD_SECURE_SERVER_BIND;
    }
    pthread_mutex_unlock(&net->lock);
    return rc;
}

static int wd_secure_server_activate_locked(struct wd_server* server, struct wd_secure_server_session* s, uint64_t now) {
    struct wd_net_state* net   = &server->net;
    wd_security_handle   video = wd_security_session_current_auxiliary(s->registry, WD_SECURITY_CHANNEL_VIDEO);
    wd_security_handle   audio = wd_security_session_current_auxiliary(s->registry, WD_SECURITY_CHANNEL_AUDIO);
    if (now < s->bind_deadline &&
        ((net->video_stream_negotiated && !wd_security_auxiliary_bound(wd_security_session_auxiliary(s->registry, video))) ||
         (net->audio_stream_negotiated && !wd_security_auxiliary_bound(wd_security_session_auxiliary(s->registry, audio)))))
        return 0;
    int rc = wd_security_session_mark_active(s->registry, s->control, now);
    if (rc == -EACCES && now < s->bind_deadline)
        return 0;
    if (rc)
        return rc;
    if (!net->udp_tx && !wd_async_udp_sender_create(&net->udp_tx, WD_SERVER_UDP_TX_RING_ENTRIES))
        return -ENOMEM;
    struct wd_endpoint       peer = {0};
    int                      unused;
    struct wd_security_path* path = s->tcp_tiles ? NULL : wd_live_path(s, 0);
    if (!s->tcp_tiles && wd_security_path_peer(path, &unused, &peer))
        return -ESTALE;
    if (!wd_create_secure_sender(&net->control_tx, s->control, net->secure_wake_fd, WD_SERVER_CONTROL_TX_PENDING_BYTES))
        return -ENOMEM;
    net->secure_control   = wd_live_control(s);
    net->secure_main_path = path;
    s->phase              = WD_SECURE_SERVER_ACTIVE;
    wd_server_publish_session_locked(server, &peer, false);
    return 2;
}

static int wd_secure_server_aux_sink(void* context, uint64_t generation, struct wd_buffer* frame, uint64_t now) {
    (void)generation;
    return wd_security_auxiliary_queue(context, frame, now);
}
static int wd_secure_server_video_sink(void* context, const struct wd_video_frame_payload_header* header, struct wd_buffer* packet,
                                       size_t offset, uint64_t now) {
    return wd_security_auxiliary_queue_video(context, header, packet, offset, now);
}

static int wd_secure_server_service_aux(struct wd_server* server, struct wd_secure_server_session* s,
                                        enum wd_security_channel_class channel, uint64_t now) {
    struct wd_net_state*  net     = &server->net;
    struct wd_tcp_message message = {0};
    pthread_mutex_lock(&net->lock);
    const wd_security_handle      handle = wd_security_session_current_auxiliary(s->registry, channel);
    int                           rc     = handle ? wd_security_session_step(s->registry, handle, now, &message) : 0;
    struct wd_security_auxiliary* owner  = wd_security_session_auxiliary(s->registry, handle);
    if (s->phase != WD_SECURE_SERVER_ACTIVE)
    {
        pthread_mutex_unlock(&net->lock);
        wd_tcp_message_release(&message);
        return rc > 0 ? 2 : 0;
    }
    const bool live       = wd_security_session_dispatchable(s->registry, handle);
    const bool drained    = live && !wd_security_auxiliary_queued(owner) && !wd_security_auxiliary_pending_ciphertext(owner);
    int        drained_rc = 0;
    bool       stop_audio = false, start_audio = false, reset_input = false;
    switch (channel)
    {
    case WD_SECURITY_CHANNEL_INPUT:
        if (!live)
            drained_rc = -EACCES;
        else
        {
            if (net->secure_input && net->secure_input != handle)
            {
                net->key_queue_count = net->pointer_queue_count = 0;
                net->key_state_reset_pending = net->pointer_state_reset_pending = true;
                reset_input                                                     = true;
            }
            net->secure_input = handle;
        }
        break;
    case WD_SECURITY_CHANNEL_SELECTION:
        if (net->secure_selection != (live ? handle : 0))
        {
            wd_async_tcp_sender_destroy(net->selection_tx);
            net->selection_tx     = NULL;
            net->secure_selection = 0;
            if (live && wd_create_secure_sender(&net->selection_tx, handle, net->secure_wake_fd, WD_SERVER_CONTROL_TX_PENDING_BYTES))
                net->secure_selection = handle;
            else if (live)
                drained_rc = -ENOMEM;
        }
        if (net->secure_selection)
        {
            if (drained)
                wd_async_tcp_sender_secure_finish(net->selection_tx, handle);
            drained_rc = wd_async_tcp_sender_drain_secure(net->selection_tx, handle, wd_secure_server_aux_sink, owner, now);
        }
        break;
    case WD_SECURITY_CHANNEL_VIDEO:
        if (net->secure_video != (live ? handle : 0))
        {
            const bool replaced = net->secure_video != 0;
            net->secure_video   = 0;
            if (replaced)
                wd_stream_video_reset_locked(server, "authenticated video channel retired", false, false);
            wd_async_tcp_sender_destroy(net->video_tx);
            net->video_tx = NULL;
            if (live && wd_create_secure_sender(&net->video_tx, handle, net->secure_wake_fd, WD_SERVER_VIDEO_TX_PENDING_BYTES))
                net->secure_video = handle;
            else if (live)
                drained_rc = -ENOMEM;
        }
        if (net->secure_video)
        {
            if (drained)
                wd_async_tcp_sender_secure_finish(net->video_tx, handle);
            drained_rc = wd_async_tcp_sender_drain_secure_video(net->video_tx, handle, wd_secure_server_video_sink, owner, now);
        }
        break;
    case WD_SECURITY_CHANNEL_AUDIO:
        stop_audio  = s->audio_generation && (!live || s->audio_generation != handle);
        start_audio = live && s->audio_generation != handle;
        if (live && s->audio_generation == handle)
            drained_rc = wd_audio_stream_drain_secure(net->audio_stream, handle, drained, wd_secure_server_aux_sink, owner, now);
        break;
    default:
        break;
    }
    if (drained_rc < 0 && handle && channel != WD_SECURITY_CHANNEL_INPUT)
        (void)wd_security_session_retire(s->registry, handle);
    if (!wd_security_session_current(s->registry))
    {
        net->secure_main_path = NULL;
        net->secure_control   = NULL;
    }
    pthread_mutex_unlock(&net->lock);

    if (reset_input)
        wd_server_wake_input(server);
    if (rc == 1 && live && channel == WD_SECURITY_CHANNEL_INPUT)
    {
        if (message.message_type == WD_MSG_KEYBOARD_KEY)
            wd_server_handle_keyboard_message(server, &s->config, message.payload, message.payload_size);
        else if (message.message_type == WD_MSG_POINTER_EVENT)
            wd_server_handle_pointer_message(server, &s->config, message.payload, message.payload_size);
    }
    else if (rc == 1 && live && channel == WD_SECURITY_CHANNEL_SELECTION)
    {
        wd_server_dispatch_selection(server, &s->config, &message);
    }
    wd_tcp_message_release(&message);
    if (stop_audio)
    {
        wd_audio_stream_stop(net->audio_stream);
        s->audio_generation = 0;
    }
    if (start_audio)
    {
        const bool started =
            wd_audio_stream_start_secure(net->audio_stream, handle, net->secure_wake_fd, s->config.session_id, s->config.connection_token,
                                         net->audio_epoch, s->config.media_clock_id, net->media_clock_start_ns, s->config.audio_channels,
                                         s->config.audio_bitrate, s->config.audio_target_latency_ms);
        if (started)
            s->audio_generation = handle;
        else
        {
            pthread_mutex_lock(&net->lock);
            (void)wd_security_session_retire(s->registry, handle);
            pthread_mutex_unlock(&net->lock);
        }
    }
    if (channel == WD_SECURITY_CHANNEL_INPUT && drained_rc < 0)
        return drained_rc;
    return rc > 0 || drained_rc != 0 || start_audio || stop_audio ? 2 : 0;
}

static void wd_secure_server_run(struct wd_server* server) {
    struct wd_net_state*            net = &server->net;
    struct wd_secure_server_session s   = {.registry         = net->secure_registry,
                                           .mtu_fd           = -1,
                                           .selected_payload = wd_security_probe_fallback_payload(),
                                           .selected_rate    = WD_UDP_RATE_DEFAULT_BYTES_PER_SECOND};
    if (wd_secure_admission_init(&s.admission, net->listen_fd, net->security, s.registry))
    {
        wd_net_publish_startup_result(net, WD_NET_STARTUP_FAILED, WD_NET_LISTENER_STAGE_NONE, EINVAL);
        return;
    }
    wd_net_publish_startup_result(net, WD_NET_STARTUP_READY, WD_NET_LISTENER_STAGE_NONE, 0);

    bool progress = false;
    while (wd_net_run_state_is_running(&net->run_state))
    {
        struct pollfd pfds[WD_SECURE_ADMISSION_POLL_CAPACITY + 8];
        pthread_mutex_lock(&net->lock);
        const uint64_t before = wd_now_ns();
        nfds_t         count  = wd_secure_admission_pollfds(&s.admission, before, pfds);
        pfds[count++]         = wd_secure_control_dispatch_pollfd(&s.negotiation.dispatch);
        const nfds_t wake     = count;
        pfds[count++]         = (struct pollfd){.fd = net->secure_wake_fd, .events = POLLIN};
        pfds[count++]         = (struct pollfd){.fd = s.phase == WD_SECURE_SERVER_MAIN_PATH ? net->udp_fd : -1, .events = POLLIN};
        pfds[count++]         = (struct pollfd){.fd = s.phase == WD_SECURE_SERVER_MTU_PATH ? s.mtu_fd : -1, .events = POLLIN};
        int wait_ms           = s.control && s.phase != WD_SECURE_SERVER_ACTIVE ? (int)WD_SECURITY_RUNTIME_POLL_MS : -1;
        for (enum wd_security_channel_class ch = WD_SECURITY_CHANNEL_INPUT; ch <= WD_SECURITY_CHANNEL_AUDIO; ++ch)
        {
            struct wd_security_auxiliary* aux =
                wd_security_session_auxiliary(s.registry, wd_security_session_current_auxiliary(s.registry, ch));
            if (!aux)
                continue;
            pfds[count++]           = (struct pollfd){.fd = wd_security_auxiliary_fd(aux), .events = wd_security_auxiliary_events(aux)};
            const uint64_t deadline = wd_security_auxiliary_deadline_ns(aux);
            if (deadline)
            {
                const uint64_t left = deadline > before ? deadline - before : 0;
                const uint64_t ms   = left / WD_NSEC_PER_MSEC + (left % WD_NSEC_PER_MSEC != 0);
                if (ms <= INT_MAX && (wait_ms < 0 || ms < (uint64_t)wait_ms))
                    wait_ms = (int)ms;
            }
        }
        wait_ms = wd_secure_admission_timeout(&s.admission, before, wait_ms);
        wait_ms = wd_secure_control_timeout(&s.negotiation.dispatch, before, wait_ms, progress);
        pthread_mutex_unlock(&net->lock);
        if (poll(pfds, count, wait_ms) < 0)
        {
            if (errno == EINTR)
                continue;
            break;
        }
        if ((pfds[wake].revents & POLLIN) && !wd_eventfd_clear(net->secure_wake_fd))
        {
            WD_LOG_ERROR("secure server wake eventfd read failed: %s", strerror(errno));
            break;
        }
        if (!wd_net_run_state_is_running(&net->run_state))
            break;

        pthread_mutex_lock(&net->lock);
        const uint64_t           now     = wd_now_ns();
        int                      rc      = wd_secure_admission_service(&s.admission, pfds, now);
        const wd_security_handle current = wd_security_session_current(s.registry);
        if (rc < 0)
        {
            pthread_mutex_unlock(&net->lock);
            break;
        }
        if (s.control != current)
        {
            const bool                           had_session = s.prepared, was_active = s.phase == WD_SECURE_SERVER_ACTIVE;
            const struct wd_negotiation_snapshot snapshot = s.snapshot;
            wd_secure_server_reset_locked(server, &s);
            if (current)
            {
                s.control = current;
                rc        = wd_secure_control_negotiation_init(&s.negotiation, s.registry, current);
                if (rc)
                    (void)wd_security_session_retire(s.registry, current);
            }
            pthread_mutex_unlock(&net->lock);
            wd_audio_stream_stop(net->audio_stream);
            if (had_session)
            {
                wd_server_wake_input(server);
                if (!was_active)
                    wd_server_rollback_failed_negotiation(server, &snapshot);
                else
                    (void)wd_server_request_display_mode(server, snapshot.width, snapshot.height, WD_SERVER_IDLE_REFRESH_HZ);
            }
            progress = true;
            continue;
        }
        if (!current)
        {
            pthread_mutex_unlock(&net->lock);
            progress = false;
            continue;
        }

        if (net->secure_transport_failed)
        {
            (void)wd_security_session_retire(s.registry, current);
            net->secure_main_path = NULL;
            net->secure_control   = NULL;
            pthread_mutex_unlock(&net->lock);
            progress = true;
            continue;
        }

        /* The same lock excludes compositor tile sealing during TLS rekey
         * and registry retirement. Application callbacks run after unlock. */
        struct wd_tcp_message message = {0};
        rc                            = wd_security_session_step(s.registry, current, now, &message);
        progress                      = rc > 0;
        const bool have_message       = rc == 1;
        if (rc >= 0)
        {
            rc = wd_secure_control_negotiation_flush(&s.negotiation, now);
            progress |= rc > 0;
        }
        if (rc >= 0 && !have_message)
        {
            rc = wd_secure_server_advance_locked(server, &s, now);
            progress |= rc > 0;
        }
        if (rc >= 0 && s.phase == WD_SECURE_SERVER_ACTIVE)
        {
            struct wd_security_control* control = wd_live_control(&s);
            if (!wd_security_control_queued(control) && !wd_security_control_pending_ciphertext(control))
            {
                wd_async_tcp_sender_secure_finish(net->control_tx, current);
                rc = wd_async_tcp_sender_drain_secure(net->control_tx, current, wd_secure_control_dispatch_sink, &s.negotiation.dispatch,
                                                      now);
                progress |= rc > 0;
            }
        }
        if (rc < 0 || !wd_security_session_current(s.registry))
        {
            net->secure_main_path = NULL;
            net->secure_control   = NULL;
        }
        pthread_mutex_unlock(&net->lock);

        if (rc >= 0 && have_message)
            rc = wd_secure_server_receive(server, &s, &message, now);
        wd_tcp_message_release(&message);
        if (rc >= 0 && s.phase == WD_SECURE_SERVER_CONFIG)
            rc = wd_secure_server_publish_config(server, &s, now);
        for (enum wd_security_channel_class ch = WD_SECURITY_CHANNEL_INPUT; rc >= 0 && ch <= WD_SECURITY_CHANNEL_AUDIO; ++ch)
        {
            rc = wd_secure_server_service_aux(server, &s, ch, now);
            progress |= rc > 0;
        }
        if (rc >= 0 && s.phase == WD_SECURE_SERVER_BIND)
        {
            pthread_mutex_lock(&net->lock);
            rc = wd_secure_server_activate_locked(server, &s, now);
            pthread_mutex_unlock(&net->lock);
            if (rc == 2)
            {
                wd_server_wake_input(server);
                WD_LOG_INFO("authenticated client connected");
                progress = true;
            }
        }
        if (rc < 0)
        {
            WD_LOG_DEBUG("retiring authenticated session: stage=%d result=%d", s.phase, rc);
            pthread_mutex_lock(&net->lock);
            net->secure_main_path = NULL;
            net->secure_control   = NULL;
            (void)wd_security_session_retire(s.registry, current);
            pthread_mutex_unlock(&net->lock);
            progress = true;
        }
    }

    pthread_mutex_lock(&net->lock);
    wd_secure_admission_clear(&s.admission);
    net->secure_main_path = NULL;
    net->secure_control   = NULL;
    if (s.control)
        (void)wd_security_session_retire(s.registry, s.control);
    wd_secure_server_reset_locked(server, &s);
    pthread_mutex_unlock(&net->lock);
    wd_audio_stream_stop(net->audio_stream);
    wd_server_wake_input(server);
}
#endif

void* wd_net_thread_main(void* arg) {
    struct wd_server*    server = arg;
    struct wd_net_state* net    = &server->net;

    struct wd_net_listener listener;
    wd_net_listener_init(&listener);
    enum wd_net_listener_stage failed_stage  = WD_NET_LISTENER_STAGE_NONE;
    int                        startup_error = 0;

    if (!wd_net_listener_open(&listener, net->tcp_port, net->udp_port, &net->listen_address, &failed_stage, &startup_error))
    {
        wd_net_publish_startup_result(net, WD_NET_STARTUP_FAILED, failed_stage, startup_error);
        return NULL;
    }

    pthread_mutex_lock(&net->lock);
    net->listen_fd = listener.listen_fd;
    net->udp_fd    = listener.udp_fd;
    net->tcp_port  = listener.tcp_port;
    net->udp_port  = listener.udp_port;
    pthread_mutex_unlock(&net->lock);

    wd_udp_socket_disable_df_best_effort(net->udp_fd);

    {
        char tcp_local[64];
        char udp_local[64];

        wd_format_socket_endpoint(net->listen_fd, false, tcp_local, sizeof(tcp_local));
        wd_format_socket_endpoint(net->udp_fd, false, udp_local, sizeof(udp_local));
        WD_LOG_INFO("network listening tcp=%s udp_sender=%s tcp_fd=%d udp_fd=%d", tcp_local, udp_local, net->listen_fd, net->udp_fd);
    }

    int sndbuf = WD_UDP_SOCKET_BUFFER_BYTES;
    if (setsockopt(net->udp_fd, SOL_SOCKET, SO_SNDBUF, &sndbuf, sizeof(sndbuf)) < 0)
    {
        WD_LOG_ERROR("setsockopt SO_SNDBUF failed: %s", strerror(errno));
    }
    else
    {
        int       actual     = 0;
        socklen_t actual_len = sizeof(actual);

        if (getsockopt(net->udp_fd, SOL_SOCKET, SO_SNDBUF, &actual, &actual_len) == 0)
        {
            WD_LOG_INFO("UDP send buffer requested=%d actual=%d", sndbuf, actual);
        }
    }

#if WD_SECURITY_BACKEND_BUILT
    if (net->security)
    {
        wd_secure_server_run(server);
        pthread_mutex_lock(&net->lock);
        wd_close_fd(&net->udp_fd);
        wd_close_fd(&net->listen_fd);
        pthread_mutex_unlock(&net->lock);
        return NULL;
    }
#endif

    wd_net_publish_startup_result(net, WD_NET_STARTUP_READY, WD_NET_LISTENER_STAGE_NONE, 0);

    while (wd_net_run_state_is_running(&net->run_state))
    {
        struct wd_initial_admission initial;
        if (!wd_accept_client_hello(server, &initial))
        {
            if (wd_net_run_state_is_running(&net->run_state))
            {
                WD_LOG_ERROR("connection admission listener failed; stopping network service");
                wd_net_run_state_set(&net->run_state, false);
            }
            break;
        }
        const struct wd_endpoint             peer_addr = initial.peer;
        int                                  tcp_fd    = initial.fd;
        const struct wd_client_hello_payload hello     = initial.hello;

        struct wd_negotiation_snapshot negotiation_snapshot;
        if (!wd_server_begin_session(server, &hello, &negotiation_snapshot))
        {
            close(tcp_fd);
            continue;
        }
        struct wd_server_config_payload cfg;
        const uint8_t                   session_id = net->session_id;

        struct wd_endpoint client_udp_addr;
        memset(&client_udp_addr, 0, sizeof(client_udp_addr));

        client_udp_addr            = peer_addr;
        client_udp_addr.sin_port   = htons(hello.client_udp_port);

        struct wd_tcp_reader negotiation_reader;
        wd_tcp_reader_init(&negotiation_reader, wd_protocol_channel_max_payload(WD_PROTOCOL_CHANNEL_CONTROL, WD_PROTOCOL_PHASE_NEGOTIATION,
                                                                                WD_PROTOCOL_CLIENT_TO_SERVER));
        const uint64_t negotiation_deadline_ns = wd_now_ns() + (uint64_t)WD_TCP_NEGOTIATION_TIMEOUT_MS * WD_NSEC_PER_MSEC;

        bool       udp_received = false;
        const bool force_tcp    = hello.tile_transport == WD_TILE_TCP;
        uint16_t   selected_udp_payload =
            force_tcp ? WD_TCP_TILE_PAYLOAD_MAX :
                        run_udp_mtu_probe(server, tcp_fd, &client_udp_addr, &negotiation_reader, negotiation_deadline_ns);
        if (!wd_server_negotiation_active(server, negotiation_deadline_ns))
        {
            wd_tcp_reader_destroy(&negotiation_reader);
            wd_server_rollback_failed_negotiation(server, &negotiation_snapshot);
            close(tcp_fd);
            continue;
        }

        uint64_t selected_link_rate = force_tcp ? WD_UDP_RATE_DEFAULT_BYTES_PER_SECOND :
            run_udp_throughput_probe(server, tcp_fd, &client_udp_addr, selected_udp_payload, &negotiation_reader, negotiation_deadline_ns,
                                     &udp_received);
        if (!udp_received && hello.tile_transport == WD_TILE_UDP)
        {
            WD_LOG_WARN("UDP tiles explicitly required but the client received no throughput probes");
            wd_tcp_reader_destroy(&negotiation_reader);
            wd_server_rollback_failed_negotiation(server, &negotiation_snapshot);
            close(tcp_fd);
            continue;
        }
        if (!udp_received && !force_tcp)
        {
            WD_LOG_INFO("no UDP throughput probes received, selecting TCP tiles");
            selected_udp_payload = WD_TCP_TILE_PAYLOAD_MAX;
            selected_link_rate = WD_UDP_RATE_DEFAULT_BYTES_PER_SECOND;
        }
        const struct wd_negotiated_media media                = wd_server_select_media(server, &hello, selected_link_rate);
        const uint32_t                   selected_video_codec = media.video_codec, selected_audio_bitrate = media.audio_bitrate;
        const uint16_t                   selected_audio_latency_ms = media.audio_latency_ms;
        const uint8_t                    selected_audio_channels   = media.audio_channels;
        const bool                       client_video_tcp = selected_video_codec != 0, client_audio_tcp = selected_audio_bitrate != 0;
        if (!wd_server_negotiation_active(server, negotiation_deadline_ns))
        {
            wd_tcp_reader_destroy(&negotiation_reader);
            wd_server_rollback_failed_negotiation(server, &negotiation_snapshot);
            close(tcp_fd);
            continue;
        }

        pthread_mutex_lock(&net->lock);
        net->tile_transport = udp_received ? WD_TILE_UDP : WD_TILE_TCP;
        wd_server_apply_offer_locked(server, &hello, &media, selected_udp_payload, selected_link_rate);
        pthread_mutex_unlock(&net->lock);

        run_tcp_link_probe(server, tcp_fd, &negotiation_reader, negotiation_deadline_ns);
        const bool negotiation_active = wd_server_negotiation_active(server, negotiation_deadline_ns);
        wd_tcp_reader_destroy(&negotiation_reader);
        if (!negotiation_active)
        {
            WD_LOG_WARN("control negotiation cancelled or exceeded %ld ms", WD_TCP_NEGOTIATION_TIMEOUT_MS);
            wd_server_rollback_failed_negotiation(server, &negotiation_snapshot);
            close(tcp_fd);
            continue;
        }

        pthread_mutex_lock(&net->lock);
        wd_server_fill_config(server, session_id, selected_udp_payload, &cfg);
        pthread_mutex_unlock(&net->lock);

        if (!wd_send_tcp_message(tcp_fd, WD_MSG_SERVER_CONFIG, &cfg, sizeof(cfg)))
        {
            WD_LOG_ERROR("failed to send server config");
            wd_server_rollback_failed_negotiation(server, &negotiation_snapshot);
            close(tcp_fd);
            continue;
        }

        int                                  input_tcp_fd     = -1;
        int                                  selection_tcp_fd = -1;
        int                                  video_tcp_fd     = -1;
        int                                  audio_tcp_fd     = -1;
        const struct wd_aux_channel_identity aux_identity     = {
            .session_id       = cfg.session_id,
            .connection_token = cfg.connection_token,
        };
        struct wd_connection_admission pending_aux;
        wd_admission_init(&pending_aux);
#if WD_SECURITY_BACKEND_BUILT
        pending_aux.lite = net->lite;
#endif
        pending_aux.frame_lifetime_ns = wd_tcp_aux_accept_timeout_ns(cfg.link_rtt_ms);
        struct wd_aux_admission aux   = {
            .server           = server,
            .identity         = &aux_identity,
            .input_tcp_fd     = &input_tcp_fd,
            .selection_tcp_fd = &selection_tcp_fd,
            .video_tcp_fd     = &video_tcp_fd,
            .audio_tcp_fd     = &audio_tcp_fd,
        };
        if (!wd_accept_required_aux_channels(server, &pending_aux, &aux, tcp_fd, cfg.link_rtt_ms))
        {
            wd_admission_clear(&pending_aux);
            WD_LOG_ERROR("required input/selection channels were not established");
            wd_close_fd(&input_tcp_fd);
            wd_close_fd(&selection_tcp_fd);
            wd_close_fd(&video_tcp_fd);
            wd_close_fd(&audio_tcp_fd);
            wd_server_rollback_failed_negotiation(server, &negotiation_snapshot);
            close(tcp_fd);
            continue;
        }

        wd_clear_tcp_receive_timeout(tcp_fd);

        pthread_mutex_lock(&net->lock);

        net->tcp_fd           = tcp_fd;
        net->input_tcp_fd     = input_tcp_fd;
        net->selection_tcp_fd = selection_tcp_fd;
        net->video_tcp_fd     = video_tcp_fd;
        net->audio_tcp_fd     = audio_tcp_fd;
        wd_server_publish_session_locked(server, &client_udp_addr, video_tcp_fd >= 0);

        pthread_mutex_unlock(&net->lock);
        wd_server_wake_input(server);

        if (audio_tcp_fd >= 0 && !wd_audio_stream_start(net->audio_stream, audio_tcp_fd, cfg.session_id, cfg.connection_token,
                                                        net->audio_epoch, cfg.media_clock_id, net->media_clock_start_ns,
                                                        selected_audio_channels, selected_audio_bitrate, selected_audio_latency_ms))
        {
            WD_LOG_ERROR("failed to start negotiated audio stream");
            close(audio_tcp_fd);
            audio_tcp_fd = -1;
            pthread_mutex_lock(&net->lock);
            net->audio_tcp_fd = -1;
            pthread_mutex_unlock(&net->lock);
        }

        {
            char control_local[64];
            char control_remote[64];
            char udp_local[64];
            char udp_remote[64];

            wd_format_socket_endpoint(tcp_fd, false, control_local, sizeof(control_local));
            wd_format_socket_endpoint(tcp_fd, true, control_remote, sizeof(control_remote));
            wd_format_socket_endpoint(net->udp_fd, false, udp_local, sizeof(udp_local));
            wd_format_sockaddr_in(&client_udp_addr, udp_remote, sizeof(udp_remote));

            WD_LOG_INFO("client connected; control_tcp=%s<->%s udp=%s->%s input_channel=%s selection_channel=%s video_channel=%s "
                        "video_stream=%s video_codec=%s video_transport=%s audio_channel=%s audio_stream=%s audio_codec=%s display=%ux%u "
                        "tile=%ux%u requested_session_fps=%u requested_link_cap_kib_per_sec=%u tile_media_kib_per_sec=%llu",
                        control_local, control_remote, udp_local, udp_remote, input_tcp_fd >= 0 ? "yes" : "no",
                        selection_tcp_fd >= 0 ? "yes" : "no", video_tcp_fd >= 0 ? "yes" : "no", client_video_tcp ? "yes" : "no",
                        client_video_tcp ? wd_video_codec_name(selected_video_codec) : "none", client_video_tcp ? "tcp" : "none",
                        audio_tcp_fd >= 0 ? "yes" : "no", client_audio_tcp ? "yes" : "no", client_audio_tcp ? "opus" : "none",
                        server->display_width, server->display_height, server->tile_width, server->tile_height,
                        wd_frame_rate_normalize_client_request(hello.requested_session_fps), hello.link_cap_kib_per_second,
                        (unsigned long long)(net->stream_policy.tile_media_bytes_per_second / 1024ull));

            if (input_tcp_fd >= 0)
            {
                wd_log_tcp_channel_endpoint("input", input_tcp_fd);
            }
            if (selection_tcp_fd >= 0)
            {
                wd_log_tcp_channel_endpoint("selection", selection_tcp_fd);
            }
            if (video_tcp_fd >= 0)
            {
                wd_log_tcp_channel_endpoint("video", video_tcp_fd);
            }
            if (audio_tcp_fd >= 0)
            {
                wd_log_tcp_channel_endpoint("audio", audio_tcp_fd);
            }
        }

        struct wd_tcp_reader control_reader;
        struct wd_tcp_reader input_reader;
        struct wd_tcp_reader selection_reader;
        struct wd_tcp_reader video_reader;
        wd_tcp_reader_init(&control_reader, wd_protocol_channel_max_payload(WD_PROTOCOL_CHANNEL_CONTROL, WD_PROTOCOL_PHASE_ESTABLISHED,
                                                                            WD_PROTOCOL_CLIENT_TO_SERVER));
        wd_tcp_reader_init(&input_reader, wd_protocol_channel_max_payload(WD_PROTOCOL_CHANNEL_INPUT, WD_PROTOCOL_PHASE_ESTABLISHED,
                                                                          WD_PROTOCOL_CLIENT_TO_SERVER));
        wd_tcp_reader_init(&selection_reader, wd_protocol_channel_max_payload(WD_PROTOCOL_CHANNEL_SELECTION, WD_PROTOCOL_PHASE_ESTABLISHED,
                                                                              WD_PROTOCOL_CLIENT_TO_SERVER));
        wd_tcp_reader_init(&video_reader, wd_protocol_channel_max_payload(WD_PROTOCOL_CHANNEL_VIDEO, WD_PROTOCOL_PHASE_ESTABLISHED,
                                                                          WD_PROTOCOL_CLIENT_TO_SERVER));

        while (wd_net_run_state_is_running(&net->run_state))
        {
            struct pollfd pfds[6 + WD_NET_PENDING_CONNECTIONS];
            nfds_t        nfds            = 0;
            nfds_t        control_pfd_idx = 0;
            nfds_t        input_pfd_idx   = 0;
            nfds_t        select_pfd_idx  = 0;
            nfds_t        video_pfd_idx   = 0;
            nfds_t        audio_pfd_idx   = 0;
            nfds_t        listen_pfd_idx  = 0;
            bool          have_input_pfd  = false;
            bool          have_select_pfd = false;
            bool          have_video_pfd  = false;
            bool          have_audio_pfd  = false;
            bool          have_listen_pfd = false;

            memset(pfds, 0, sizeof(pfds));
            control_pfd_idx   = nfds;
            pfds[nfds].fd     = tcp_fd;
            pfds[nfds].events = POLLIN;
            nfds++;

            if (input_tcp_fd >= 0)
            {
                input_pfd_idx     = nfds;
                have_input_pfd    = true;
                pfds[nfds].fd     = input_tcp_fd;
                pfds[nfds].events = POLLIN;
                nfds++;
            }

            if (selection_tcp_fd >= 0)
            {
                select_pfd_idx    = nfds;
                have_select_pfd   = true;
                pfds[nfds].fd     = selection_tcp_fd;
                pfds[nfds].events = POLLIN;
                nfds++;
            }

            if (video_tcp_fd >= 0)
            {
                video_pfd_idx     = nfds;
                have_video_pfd    = true;
                pfds[nfds].fd     = video_tcp_fd;
                pfds[nfds].events = POLLIN;
                nfds++;
            }
            if (audio_tcp_fd >= 0)
            {
                audio_pfd_idx     = nfds;
                have_audio_pfd    = true;
                pfds[nfds].fd     = audio_tcp_fd;
                pfds[nfds].events = POLLIN;
                nfds++;
            }

            const uint64_t poll_now_ns = wd_now_ns();
            if (selection_tcp_fd < 0 || (client_video_tcp && video_tcp_fd < 0) || (client_audio_tcp && audio_tcp_fd < 0))
            {
                listen_pfd_idx  = nfds;
                have_listen_pfd = true;
                nfds += wd_admission_pollfds(&pending_aux, net->listen_fd, poll_now_ns, pfds + nfds);
            }
            else
            {
                wd_admission_clear(&pending_aux);
            }

            const struct wd_tcp_reader* readers[] = {&control_reader, &input_reader, &selection_reader, &video_reader};
            int poll_timeout_ms = wd_tcp_reader_poll_timeout_ms(readers, sizeof(readers) / sizeof(readers[0]), poll_now_ns);
            if (have_listen_pfd)
            {
                poll_timeout_ms = wd_admission_timeout_ms(&pending_aux, poll_now_ns, poll_timeout_ms);
            }

            const int poll_rc = poll(pfds, nfds, poll_timeout_ms);
            if (poll_rc < 0 && errno == EINTR)
            {
                continue;
            }

            if (poll_rc < 0 || !wd_net_run_state_is_running(&net->run_state))
            {
                break;
            }

            const uint64_t receive_now_ns = wd_now_ns();

            if (have_listen_pfd)
            {
                int old_selection_fd = selection_tcp_fd;
                int old_video_fd     = video_tcp_fd;
                int old_audio_fd     = audio_tcp_fd;

                if (!wd_admission_service(&pending_aux, pfds + listen_pfd_idx, receive_now_ns, wd_aux_admission_max_payload(),
                                          wd_admit_aux_channel, &aux))
                {
                    break;
                }

                if (selection_tcp_fd >= 0 && old_selection_fd < 0)
                {
                    if (!wd_server_rotate_selection_tcp_sender(server))
                    {
                        WD_LOG_ERROR("failed to rotate selection TCP sender for replacement channel");
                        close(selection_tcp_fd);
                        selection_tcp_fd = -1;
                    }
                    else
                    {
                        pthread_mutex_lock(&net->lock);
                        net->selection_tcp_fd = selection_tcp_fd;
                        net->stats.tcp_selection_channel_accepted++;
                        pthread_mutex_unlock(&net->lock);
                        wd_tcp_reader_reset(&selection_reader);
                        wd_log_tcp_channel_endpoint("replacement selection", selection_tcp_fd);
                    }
                }

                if (video_tcp_fd >= 0 && old_video_fd < 0)
                {
                    pthread_mutex_lock(&net->lock);
                    net->video_tcp_fd = video_tcp_fd;
                    net->stats.tcp_video_channel_accepted++;
                    pthread_mutex_unlock(&net->lock);
                    wd_tcp_reader_reset(&video_reader);
                    wd_log_tcp_channel_endpoint("late video", video_tcp_fd);
                }

                if (audio_tcp_fd >= 0 && old_audio_fd < 0)
                {
                    pthread_mutex_lock(&net->lock);
                    net->audio_tcp_fd = audio_tcp_fd;
                    pthread_mutex_unlock(&net->lock);
                    if (!wd_audio_stream_start(net->audio_stream, audio_tcp_fd, cfg.session_id, cfg.connection_token, net->audio_epoch,
                                               cfg.media_clock_id, net->media_clock_start_ns, selected_audio_channels,
                                               selected_audio_bitrate, selected_audio_latency_ms))
                    {
                        WD_LOG_ERROR("failed to start late audio channel");
                        close(audio_tcp_fd);
                        audio_tcp_fd = -1;
                        pthread_mutex_lock(&net->lock);
                        net->audio_tcp_fd = -1;
                        pthread_mutex_unlock(&net->lock);
                    }
                    else
                    {
                        wd_log_tcp_channel_endpoint("late audio", audio_tcp_fd);
                    }
                }
            }

            if (have_input_pfd &&
                ((pfds[input_pfd_idx].revents & (POLLIN | POLLHUP | POLLERR | POLLNVAL)) || wd_tcp_reader_has_partial_frame(&input_reader)))
            {
                struct wd_tcp_message     input_message;
                enum wd_tcp_reader_status input_status =
                    wd_tcp_reader_receive(&input_reader, input_tcp_fd, receive_now_ns, WD_TCP_FRAME_IDLE_TIMEOUT_NS,
                                          WD_TCP_FRAME_MAX_LIFETIME_NS, &input_message);

                if (input_status == WD_TCP_READER_MESSAGE &&
                    !wd_protocol_message_allowed(input_message.message_type, WD_PROTOCOL_CHANNEL_INPUT, WD_PROTOCOL_PHASE_ESTABLISHED,
                                                 WD_PROTOCOL_CLIENT_TO_SERVER, input_message.payload_size))
                {
                    WD_LOG_WARN("rejected input channel message=%s(%u) size=%u", wd_protocol_message_name(input_message.message_type),
                                input_message.message_type, input_message.payload_size);
                    wd_tcp_message_release(&input_message);
                    input_status = WD_TCP_READER_INVALID_FRAME;
                }

                if (input_status == WD_TCP_READER_MESSAGE)
                {
                    pthread_mutex_lock(&net->lock);
                    net->stats.tcp_input_channel_rx++;
                    pthread_mutex_unlock(&net->lock);

                    if (input_message.message_type == WD_MSG_KEYBOARD_KEY)
                    {
                        wd_server_handle_keyboard_message(server, &cfg, input_message.payload, input_message.payload_size);
                    }
                    else if (input_message.message_type == WD_MSG_POINTER_EVENT)
                    {
                        wd_server_handle_pointer_message(server, &cfg, input_message.payload, input_message.payload_size);
                    }

                    wd_tcp_message_release(&input_message);
                }
                else if (input_status != WD_TCP_READER_NEED_MORE)
                {
                    wd_log_tcp_reader_failure("input", input_tcp_fd, input_status, &input_reader);
                    wd_tcp_reader_reset(&input_reader);
                    close(input_tcp_fd);
                    input_tcp_fd = -1;

                    pthread_mutex_lock(&net->lock);
                    if (net->input_tcp_fd >= 0)
                    {
                        net->input_tcp_fd = -1;
                        net->stats.tcp_input_channel_closed++;
                    }
                    pthread_mutex_unlock(&net->lock);
                    break;
                }
            }

            if (have_select_pfd && ((pfds[select_pfd_idx].revents & (POLLIN | POLLHUP | POLLERR | POLLNVAL)) ||
                                    wd_tcp_reader_has_partial_frame(&selection_reader)))
            {
                struct wd_tcp_message     selection_message;
                enum wd_tcp_reader_status selection_status =
                    wd_tcp_reader_receive(&selection_reader, selection_tcp_fd, receive_now_ns, WD_TCP_FRAME_IDLE_TIMEOUT_NS,
                                          WD_TCP_FRAME_MAX_LIFETIME_NS, &selection_message);

                if (selection_status == WD_TCP_READER_MESSAGE &&
                    !wd_protocol_message_allowed(selection_message.message_type, WD_PROTOCOL_CHANNEL_SELECTION,
                                                 WD_PROTOCOL_PHASE_ESTABLISHED, WD_PROTOCOL_CLIENT_TO_SERVER,
                                                 selection_message.payload_size))
                {
                    WD_LOG_WARN("rejected selection channel message=%s(%u) size=%u",
                                wd_protocol_message_name(selection_message.message_type), selection_message.message_type,
                                selection_message.payload_size);
                    wd_tcp_message_release(&selection_message);
                    selection_status = WD_TCP_READER_INVALID_FRAME;
                }

                if (selection_status == WD_TCP_READER_MESSAGE)
                {
                    wd_server_dispatch_selection(server, &cfg, &selection_message);
                    wd_tcp_message_release(&selection_message);
                }
                else if (selection_status != WD_TCP_READER_NEED_MORE)
                {
                    const int failed_selection_fd = selection_tcp_fd;
                    wd_log_tcp_reader_failure("selection", failed_selection_fd, selection_status, &selection_reader);
                    wd_tcp_reader_reset(&selection_reader);
                    close(failed_selection_fd);
                    selection_tcp_fd = -1;

                    pthread_mutex_lock(&net->lock);
                    if (net->selection_tcp_fd == failed_selection_fd)
                    {
                        net->selection_tcp_fd = -1;
                        net->stats.tcp_selection_channel_closed++;
                    }
                    pthread_mutex_unlock(&net->lock);
                    WD_LOG_WARN("selection TCP channel closed; display session remains active while waiting for replacement");
                }
            }

            if (have_video_pfd &&
                ((pfds[video_pfd_idx].revents & (POLLIN | POLLHUP | POLLERR | POLLNVAL)) || wd_tcp_reader_has_partial_frame(&video_reader)))
            {
                struct wd_tcp_message     video_message;
                enum wd_tcp_reader_status video_status =
                    wd_tcp_reader_receive(&video_reader, video_tcp_fd, receive_now_ns, WD_TCP_FRAME_IDLE_TIMEOUT_NS,
                                          WD_TCP_FRAME_MAX_LIFETIME_NS, &video_message);

                if (video_status == WD_TCP_READER_MESSAGE &&
                    !wd_protocol_message_allowed(video_message.message_type, WD_PROTOCOL_CHANNEL_VIDEO, WD_PROTOCOL_PHASE_ESTABLISHED,
                                                 WD_PROTOCOL_CLIENT_TO_SERVER, video_message.payload_size))
                {
                    WD_LOG_WARN("rejected video channel message=%s(%u) size=%u", wd_protocol_message_name(video_message.message_type),
                                video_message.message_type, video_message.payload_size);
                    wd_tcp_message_release(&video_message);
                    video_status = WD_TCP_READER_INVALID_FRAME;
                }

                if (video_status == WD_TCP_READER_MESSAGE)
                {
                    pthread_mutex_lock(&net->lock);
                    net->stats.tcp_video_channel_rx++;
                    pthread_mutex_unlock(&net->lock);
                    wd_tcp_message_release(&video_message);
                }
                else if (video_status != WD_TCP_READER_NEED_MORE)
                {
                    wd_log_tcp_reader_failure("video", video_tcp_fd, video_status, &video_reader);
                    wd_tcp_reader_reset(&video_reader);
                    close(video_tcp_fd);
                    video_tcp_fd = -1;

                    pthread_mutex_lock(&net->lock);
                    if (net->video_tcp_fd >= 0)
                    {
                        net->video_tcp_fd = -1;
                        net->stats.tcp_video_channel_closed++;
                        wd_stream_video_reset_locked(server, "video channel closed", false, false);
                    }
                    pthread_mutex_unlock(&net->lock);
                }
            }

            if (have_audio_pfd && (pfds[audio_pfd_idx].revents & (POLLIN | POLLHUP | POLLERR | POLLNVAL)))
            {
                wd_audio_stream_stop(net->audio_stream);
                close(audio_tcp_fd);
                audio_tcp_fd = -1;
                pthread_mutex_lock(&net->lock);
                net->audio_tcp_fd = -1;
                pthread_mutex_unlock(&net->lock);
                WD_LOG_INFO("audio TCP channel closed");
            }

            if ((pfds[control_pfd_idx].revents & (POLLIN | POLLHUP | POLLERR | POLLNVAL)) ||
                wd_tcp_reader_has_partial_frame(&control_reader))
            {
                struct wd_tcp_message           control_message;
                const enum wd_tcp_reader_status control_status = wd_tcp_reader_receive(
                    &control_reader, tcp_fd, receive_now_ns, WD_TCP_FRAME_IDLE_TIMEOUT_NS, WD_TCP_FRAME_MAX_LIFETIME_NS, &control_message);
                if (control_status == WD_TCP_READER_NEED_MORE)
                {
                    continue;
                }
                if (control_status != WD_TCP_READER_MESSAGE)
                {
                    wd_log_tcp_reader_failure("control", tcp_fd, control_status, &control_reader);
                    break;
                }

                const bool handled = wd_server_dispatch_established_control(server, &cfg, selected_udp_payload, &control_message,
                                                                            wd_server_send_current_config_locked);
                wd_tcp_message_release(&control_message);
                if (!handled)
                    break;
            }
        }

        wd_admission_clear(&pending_aux);
        wd_tcp_reader_destroy(&control_reader);
        wd_tcp_reader_destroy(&input_reader);
        wd_tcp_reader_destroy(&selection_reader);
        wd_tcp_reader_destroy(&video_reader);

        pthread_mutex_lock(&net->lock);

        if (net->tcp_fd == tcp_fd)
        {
            net->tcp_fd = -1;
        }
        if (net->input_tcp_fd == input_tcp_fd)
        {
            net->input_tcp_fd = -1;
        }
        if (net->selection_tcp_fd == selection_tcp_fd)
        {
            net->selection_tcp_fd = -1;
        }
        if (net->video_tcp_fd == video_tcp_fd)
        {
            net->video_tcp_fd = -1;
        }
        if (net->audio_tcp_fd == audio_tcp_fd)
        {
            net->audio_tcp_fd = -1;
        }

        wd_server_retire_session_locked(server);

        pthread_mutex_unlock(&net->lock);
        wd_server_wake_input(server);

        if (!wd_server_rotate_session_tcp_senders(server))
        {
            WD_LOG_ERROR("failed to rotate async TCP senders at client session boundary; stopping network service");
            wd_net_run_state_set(&net->run_state, false);
        }

        if (!wd_server_request_display_mode(server, server->display_width, server->display_height, WD_SERVER_IDLE_REFRESH_HZ))
        {
            WD_LOG_WARN("failed to restore idle output refresh to %u Hz after disconnect", WD_SERVER_IDLE_REFRESH_HZ);
        }

        wd_audio_stream_stop(net->audio_stream);
        close(tcp_fd);
        if (input_tcp_fd >= 0)
        {
            close(input_tcp_fd);
            input_tcp_fd = -1;
        }
        if (selection_tcp_fd >= 0)
        {
            close(selection_tcp_fd);
            selection_tcp_fd = -1;
        }
        if (video_tcp_fd >= 0)
        {
            close(video_tcp_fd);
            video_tcp_fd = -1;
        }
        if (audio_tcp_fd >= 0)
        {
            close(audio_tcp_fd);
            audio_tcp_fd = -1;
        }

        WD_LOG_INFO("client disconnected; waiting for reconnect");
    }

    wd_audio_stream_stop(net->audio_stream);
    pthread_mutex_lock(&net->lock);
    wd_close_fd(&net->tcp_fd);
    wd_close_fd(&net->input_tcp_fd);
    wd_close_fd(&net->selection_tcp_fd);
    wd_close_fd(&net->video_tcp_fd);
    wd_close_fd(&net->audio_tcp_fd);
    wd_close_fd(&net->udp_fd);
    wd_close_fd(&net->listen_fd);
    pthread_mutex_unlock(&net->lock);

    return NULL;
}
