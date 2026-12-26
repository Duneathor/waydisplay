#include "waydisplay/wd_endpoint.h"
#include "client_transport.hpp"

#include "client_async_tcp.hpp"
#include "waydisplay/wd_config.h"
#include "waydisplay/wd_eventfd.h"
#include "waydisplay/wd_log.h"
#include "waydisplay/wd_net.h"
#include "waydisplay/wd_protocol.h"
#include "waydisplay/wd_tcp_connect.h"
#include "waydisplay/wd_time.h"
#if WD_SECURITY_BACKEND_BUILT
#include "wd_security_lite.h"
#endif

#include <arpa/inet.h>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <unistd.h>

namespace waydisplay {
namespace {

void format_sockaddr_in(const wd_endpoint& addr, char* buf, size_t buf_size) {
    char ip[INET6_ADDRSTRLEN]{};

    if (!buf || buf_size == 0)
    {
        return;
    }

    if (::wd_endpoint_ip(&addr, ip, sizeof(ip)) == nullptr)
    {
        std::snprintf(buf, buf_size, "<invalid>:%u", static_cast<unsigned>(ntohs(addr.sin_port)));
        return;
    }

    std::snprintf(buf, buf_size, addr.sin_family == AF_INET6 ? "[%s]:%u" : "%s:%u", ip, static_cast<unsigned>(ntohs(addr.sin_port)));
}

void format_socket_endpoint(int fd, bool peer, char* buf, size_t buf_size) {
    wd_endpoint addr{};
    socklen_t   addr_len = sizeof(addr);

    if (!buf || buf_size == 0)
    {
        return;
    }

    std::snprintf(buf, buf_size, "unavailable");

    if (fd < 0)
    {
        std::snprintf(buf, buf_size, "closed");
        return;
    }

    if ((peer ? ::getpeername(fd, reinterpret_cast<sockaddr*>(&addr), &addr_len)
              : ::getsockname(fd, reinterpret_cast<sockaddr*>(&addr), &addr_len)) != 0)
    {
        std::snprintf(buf, buf_size, "unavailable:%s", std::strerror(errno));
        return;
    }

    if (!wd_endpoint_len(&addr))
    {
        std::snprintf(buf, buf_size, "non-ipv4");
        return;
    }

    format_sockaddr_in(addr, buf, buf_size);
}

void log_tcp_channel_endpoint(const char* channel, int fd) {
    char local[64]{};
    char remote[64]{};

    format_socket_endpoint(fd, false, local, sizeof(local));
    format_socket_endpoint(fd, true, remote, sizeof(remote));
    WD_LOG_INFO("%s TCP channel connected local=%s remote=%s", channel, local, remote);
}

void log_udp_endpoint(const ClientState& state) {
    char local[64]{};

    format_socket_endpoint(state.session.transport.udp_fd, false, local, sizeof(local));
    WD_LOG_INFO("UDP receive endpoint local=%s requested_port=%u fd=%d", local, state.client_udp_port, state.session.transport.udp_fd);
}

bool configure_connected_tcp_socket(int fd, const char* label) {
    const char* socket_label = label ? label : "TCP socket";
    const int   yes          = 1;

    if (::setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &yes, sizeof(yes)) != 0)
    {
        WD_LOG_ERROR("%s failed to enable TCP_NODELAY: %s", socket_label, std::strerror(errno));
        return false;
    }
    if (::setsockopt(fd, SOL_SOCKET, SO_KEEPALIVE, &yes, sizeof(yes)) != 0)
    {
        WD_LOG_ERROR("%s failed to enable SO_KEEPALIVE: %s", socket_label, std::strerror(errno));
        return false;
    }

#ifdef TCP_KEEPIDLE
    const int keepalive_idle = WD_TCP_KEEPALIVE_IDLE_SEC;
    if (::setsockopt(fd, IPPROTO_TCP, TCP_KEEPIDLE, &keepalive_idle, sizeof(keepalive_idle)) != 0)
    {
        WD_LOG_ERROR("%s failed to set TCP_KEEPIDLE: %s", socket_label, std::strerror(errno));
        return false;
    }
#endif
#ifdef TCP_KEEPINTVL
    const int keepalive_interval = WD_TCP_KEEPALIVE_INTERVAL_SEC;
    if (::setsockopt(fd, IPPROTO_TCP, TCP_KEEPINTVL, &keepalive_interval, sizeof(keepalive_interval)) != 0)
    {
        WD_LOG_ERROR("%s failed to set TCP_KEEPINTVL: %s", socket_label, std::strerror(errno));
        return false;
    }
#endif
#ifdef TCP_KEEPCNT
    const int keepalive_probes = WD_TCP_KEEPALIVE_PROBES;
    if (::setsockopt(fd, IPPROTO_TCP, TCP_KEEPCNT, &keepalive_probes, sizeof(keepalive_probes)) != 0)
    {
        WD_LOG_ERROR("%s failed to set TCP_KEEPCNT: %s", socket_label, std::strerror(errno));
        return false;
    }
#endif
#ifdef TCP_USER_TIMEOUT
    const unsigned int user_timeout_ms = WD_TCP_USER_TIMEOUT_MS;
    if (::setsockopt(fd, IPPROTO_TCP, TCP_USER_TIMEOUT, &user_timeout_ms, sizeof(user_timeout_ms)) != 0)
    {
        WD_LOG_ERROR("%s failed to set TCP_USER_TIMEOUT: %s", socket_label, std::strerror(errno));
        return false;
    }
#endif

    return true;
}

} // namespace

ClientAsyncTcpSender* create_client_tcp_sender(const char* label, uint64_t max_pending_bytes) {
    ClientAsyncTcpSender* sender = client_async_tcp_sender_create(WD_CLIENT_TCP_TX_RING_ENTRIES, max_pending_bytes);
    if (!sender) [[unlikely]]
    {
        WD_LOG_ERROR("failed to create io_uring TCP sender for %s channel", label ? label : "unknown");
    }
    return sender;
}

void destroy_client_tcp_sender(ClientAsyncTcpSender*& sender) {
    if (sender)
    {
        client_async_tcp_sender_destroy(sender);
        sender = nullptr;
    }
}

size_t client_async_udp_packet_bytes(const wd_server_config_payload& config) {
    uint16_t udp_payload_target = config.udp_payload_target;
    if (udp_payload_target == 0)
    {
        udp_payload_target = WD_UDP_PAYLOAD_TARGET;
    }
    return WD_UDP_TILE_HEADER_MAX_SIZE + static_cast<size_t>(udp_payload_target) + WD_CLIENT_UDP_RECV_SLACK_BYTES;
}

ClientAsyncUdpReceiver* create_client_udp_receiver(ClientState& state, const wd_server_config_payload& config) {
    const size_t            packet_bytes = client_async_udp_packet_bytes(config);
    ClientAsyncUdpReceiver* receiver =
        client_async_udp_receiver_create(state.session.transport.udp_fd, WD_CLIENT_UDP_RX_RING_ENTRIES, packet_bytes);
    if (!receiver) [[unlikely]]
    {
        WD_LOG_ERROR("failed to create io_uring UDP receiver");
    }
    else if (!client_async_udp_receiver_ready(receiver)) [[unlikely]]
    {
        WD_LOG_ERROR("io_uring UDP receiver setup failed with outstanding receives; reconnect required");
    }
    else
    {
        state.stats.udp_async_receiver_generations.fetch_add(1, std::memory_order_relaxed);
        WD_LOG_INFO("UDP receive enabled buffer=%zu", packet_bytes);
    }
    return receiver;
}

void destroy_client_udp_receiver(ClientState& state) {
    std::lock_guard<std::mutex> stats_lock(state.session.async_udp_stats_mutex);
    if (!state.session.udp_receiver)
    {
        return;
    }

    ClientAsyncUdpReceiverStats   final_stats{};
    const ClientAsyncUdpStatsSeen before = state.session.udp_seen;
    client_async_udp_receiver_destroy(state.session.udp_receiver, &final_stats);
    if (final_stats.posted >= before.posted)
    {
        state.stats.udp_async_posted.fetch_add(final_stats.posted - before.posted, std::memory_order_relaxed);
    }
    if (final_stats.retired >= before.retired)
    {
        const uint64_t drained = final_stats.retired - before.retired;
        state.stats.udp_async_retired.fetch_add(drained, std::memory_order_relaxed);
        state.stats.udp_async_drained_on_reconfigure.fetch_add(drained, std::memory_order_relaxed);
    }
    if (final_stats.completed >= before.completed)
    {
        state.stats.udp_async_completed.fetch_add(final_stats.completed - before.completed, std::memory_order_relaxed);
    }
    if (final_stats.failed >= before.failed)
    {
        state.stats.udp_async_failed.fetch_add(final_stats.failed - before.failed, std::memory_order_relaxed);
    }
    if (final_stats.submit_failed >= before.submit_failed)
    {
        state.stats.udp_async_submit_failed.fetch_add(final_stats.submit_failed - before.submit_failed, std::memory_order_relaxed);
    }
    if (final_stats.cancels >= before.cancels)
    {
        const uint64_t cancelled = final_stats.cancels - before.cancels;
        state.stats.udp_async_cancels.fetch_add(cancelled, std::memory_order_relaxed);
        state.stats.udp_async_cancelled_on_reconfigure.fetch_add(cancelled, std::memory_order_relaxed);
    }
    if (final_stats.accounting_errors >= before.accounting_errors)
    {
        state.stats.udp_async_accounting_errors.fetch_add(final_stats.accounting_errors - before.accounting_errors,
                                                          std::memory_order_relaxed);
    }
    state.stats.udp_async_inflight_current.store(0, std::memory_order_relaxed);
    state.stats.udp_async_prepared_current.store(0, std::memory_order_relaxed);
    state.session.udp_receiver = nullptr;
}

static int channel_fd(const ClientState& state, ClientTcpChannel channel) {
    switch (channel)
    {
    case ClientTcpChannel::Control:
        return state.session.transport.control_fd;
    case ClientTcpChannel::Input:
        return state.session.transport.input_fd;
    case ClientTcpChannel::Selection:
        return state.session.transport.selection_fd;
    }
    return -1;
}

static ClientAsyncTcpSender* channel_sender(const ClientState& state, ClientTcpChannel channel) {
    switch (channel)
    {
    case ClientTcpChannel::Control:
        return state.session.control_tcp_sender;
    case ClientTcpChannel::Input:
        return state.session.input_tcp_sender;
    case ClientTcpChannel::Selection:
        return state.session.selection_tcp_sender;
    }
    return nullptr;
}

bool client_tcp_channel_available(const ClientState& state, ClientTcpChannel channel) {
    if (state.session.secure)
    {
        return channel_sender(state, channel) &&
               (channel != ClientTcpChannel::Selection || state.session.selection_tcp_connected.load(std::memory_order_acquire));
    }
    return channel_fd(state, channel) >= 0;
}

ClientAsyncTcpSendResult client_try_send_tcp_message_queued(ClientState& state, ClientTcpChannel channel, uint16_t message_type,
                                                            const void* payload, uint32_t payload_size) {
    if (!client_tcp_channel_available(state, channel)) [[unlikely]]
        return ClientAsyncTcpSendResult::Failed;
    ClientAsyncTcpSender* sender = channel_sender(state, channel);
    if (!sender) [[unlikely]]
        return ClientAsyncTcpSendResult::Failed;
    const auto result = client_async_tcp_try_send_message(sender, channel_fd(state, channel), message_type, payload, payload_size);
    if (result == ClientAsyncTcpSendResult::Queued && state.session.secure)
        (void)wd_eventfd_signal(state.session.secure_wake_fd);
    return result;
}

bool client_send_tcp_message_queued(ClientState& state, ClientTcpChannel channel, uint16_t message_type, const void* payload,
                                    uint32_t payload_size) {
    return client_try_send_tcp_message_queued(state, channel, message_type, payload, payload_size) == ClientAsyncTcpSendResult::Queued;
}

bool update_async_seen(ClientState& state, ClientAsyncTcpSender* sender, ClientAsyncTcpStatsSeen& seen) {
    if (!sender)
    {
        return true;
    }

    ClientAsyncTcpSenderStats stats = client_async_tcp_sender_stats(sender);
    if (stats.queued >= seen.queued)
    {
        state.stats.tcp_async_queued.fetch_add(stats.queued - seen.queued, std::memory_order_relaxed);
    }
    if (stats.completed >= seen.completed)
    {
        state.stats.tcp_async_completed.fetch_add(stats.completed - seen.completed, std::memory_order_relaxed);
    }
    if (stats.failed >= seen.failed)
    {
        state.stats.tcp_async_failed.fetch_add(stats.failed - seen.failed, std::memory_order_relaxed);
    }
    if (stats.overflows >= seen.overflows)
    {
        state.stats.tcp_async_overflow.fetch_add(stats.overflows - seen.overflows, std::memory_order_relaxed);
    }
    if (stats.partial_resubmits >= seen.partial_resubmits)
    {
        state.stats.tcp_async_partial.fetch_add(stats.partial_resubmits - seen.partial_resubmits, std::memory_order_relaxed);
    }
    if (stats.coalesced >= seen.coalesced)
    {
        state.stats.tcp_async_coalesced.fetch_add(stats.coalesced - seen.coalesced, std::memory_order_relaxed);
    }

    const uint64_t interval_inflight_max = client_async_tcp_sender_take_inflight_max(sender);
    uint64_t       current_max           = state.stats.tcp_async_inflight_max.load(std::memory_order_relaxed);
    while (interval_inflight_max > current_max &&
           !state.stats.tcp_async_inflight_max.compare_exchange_weak(current_max, interval_inflight_max, std::memory_order_relaxed,
                                                                     std::memory_order_relaxed))
    {
    }

    seen.queued            = stats.queued;
    seen.completed         = stats.completed;
    seen.failed            = stats.failed;
    seen.overflows         = stats.overflows;
    seen.partial_resubmits = stats.partial_resubmits;
    seen.coalesced         = stats.coalesced;
    seen.inflight_max      = stats.inflight_max;
    return !stats.fatal;
}

void update_async_udp_seen(ClientState& state) {
    std::lock_guard<std::mutex> stats_lock(state.session.async_udp_stats_mutex);
    if (!state.session.udp_receiver)
    {
        state.stats.udp_async_inflight_current.store(0, std::memory_order_relaxed);
        state.stats.udp_async_prepared_current.store(0, std::memory_order_relaxed);
        return;
    }

    ClientAsyncUdpReceiverStats stats = client_async_udp_receiver_stats(state.session.udp_receiver);
    ClientAsyncUdpStatsSeen&    seen  = state.session.udp_seen;
    if (stats.posted >= seen.posted)
    {
        state.stats.udp_async_posted.fetch_add(stats.posted - seen.posted, std::memory_order_relaxed);
    }
    if (stats.retired >= seen.retired)
    {
        state.stats.udp_async_retired.fetch_add(stats.retired - seen.retired, std::memory_order_relaxed);
    }
    if (stats.completed >= seen.completed)
    {
        state.stats.udp_async_completed.fetch_add(stats.completed - seen.completed, std::memory_order_relaxed);
    }
    if (stats.failed >= seen.failed)
    {
        state.stats.udp_async_failed.fetch_add(stats.failed - seen.failed, std::memory_order_relaxed);
    }
    if (stats.submit_failed >= seen.submit_failed)
    {
        state.stats.udp_async_submit_failed.fetch_add(stats.submit_failed - seen.submit_failed, std::memory_order_relaxed);
    }
    if (stats.cancels >= seen.cancels)
    {
        state.stats.udp_async_cancels.fetch_add(stats.cancels - seen.cancels, std::memory_order_relaxed);
    }
    if (stats.accounting_errors >= seen.accounting_errors)
    {
        state.stats.udp_async_accounting_errors.fetch_add(stats.accounting_errors - seen.accounting_errors, std::memory_order_relaxed);
    }

    state.stats.udp_async_inflight_current.store(stats.inflight, std::memory_order_relaxed);
    state.stats.udp_async_prepared_current.store(stats.prepared, std::memory_order_relaxed);

    const uint64_t interval_inflight_max = client_async_udp_receiver_take_inflight_max(state.session.udp_receiver);
    uint64_t       current_max           = state.stats.udp_async_inflight_max.load(std::memory_order_relaxed);
    while (interval_inflight_max > current_max &&
           !state.stats.udp_async_inflight_max.compare_exchange_weak(current_max, interval_inflight_max, std::memory_order_relaxed,
                                                                     std::memory_order_relaxed))
    {
    }

    seen.posted            = stats.posted;
    seen.retired           = stats.retired;
    seen.completed         = stats.completed;
    seen.failed            = stats.failed;
    seen.submit_failed     = stats.submit_failed;
    seen.cancels           = stats.cancels;
    seen.inflight_max      = stats.inflight_max;
    seen.accounting_errors = stats.accounting_errors;
}

bool set_socket_rcvbuf(int fd, int requested_bytes) {
    if (fd < 0)
    {
        return false;
    }

    if (::setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &requested_bytes, sizeof(requested_bytes)) != 0) [[unlikely]]
    {
        WD_LOG_ERROR("setsockopt SO_RCVBUF failed: %s", std::strerror(errno));
        return false;
    }

    int       actual_bytes = 0;
    socklen_t actual_len   = sizeof(actual_bytes);

    if (::getsockopt(fd, SOL_SOCKET, SO_RCVBUF, &actual_bytes, &actual_len) == 0)
    {
        WD_LOG_INFO("UDP receive buffer: requested=%d actual=%d", requested_bytes, actual_bytes);
    }

    return true;
}

bool open_udp_socket(ClientState& state, bool allow_ephemeral) {
    const auto family              = state.server_host.find(':') == std::string::npos ? AF_INET : AF_INET6;
    state.session.transport.udp_fd = ::socket(family, SOCK_DGRAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    if (state.session.transport.udp_fd < 0) [[unlikely]]
    {
        WD_LOG_ERROR("socket UDP failed: %s", std::strerror(errno));
        return false;
    }

    wd_endpoint bind_addr{};
    bind_addr.sin_family      = family;
    bind_addr.sin_addr.s_addr = htonl(INADDR_ANY);
    bind_addr.sin_port        = htons(state.client_udp_port);
#if defined(WD_REGRESSION_TELEMETRY)
    // Keep the UDP socket usable but unreachable at the TCP peer address
    // (127.0.0.1). This exercises the real probe timeout without firewall rules.
    if (std::getenv("WAYDISPLAY_REGRESSION_ISOLATE_UDP"))
        bind_addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK + 1u);
#endif

    // The server can already own the default UDP port on loopback. Only
    // renegotiate a port here, before the hello, never during a resize.
    const int fd = state.session.transport.udp_fd;
    auto* addr = reinterpret_cast<sockaddr*>(&bind_addr);
    int       rc   = ::bind(fd, addr, wd_endpoint_len(&bind_addr));
    if (rc < 0 && errno == EADDRINUSE && allow_ephemeral && state.client_udp_port == WD_CLIENT_DEFAULT_UDP_PORT)
    {
        bind_addr.sin_port = 0;
        rc                 = ::bind(fd, addr, wd_endpoint_len(&bind_addr));
        if (rc == 0)
        {
            socklen_t size = sizeof(bind_addr);
            rc = ::getsockname(fd, addr, &size);
            if (rc == 0)
            {
                WD_LOG_INFO("default client UDP port %u busy, using local port %u", state.client_udp_port, ntohs(bind_addr.sin_port));
                state.client_udp_port = ntohs(bind_addr.sin_port);
            }
        }
    }
    if (rc < 0) [[unlikely]]
    {
        WD_LOG_ERROR("cannot bind local UDP port %u: %s", state.client_udp_port, std::strerror(errno));
        ::close(state.session.transport.udp_fd);
        state.session.transport.udp_fd = -1;
        return false;
    }

    set_socket_rcvbuf(state.session.transport.udp_fd, WD_UDP_SOCKET_BUFFER_BYTES);
    log_udp_endpoint(state);

    return true;
}

bool connect_udp_socket_to_server(ClientState& state, const wd_server_config_payload& config) {
    if (state.session.transport.udp_fd < 0 || config.server_udp_port == 0)
    {
        return false;
    }

    wd_endpoint addr{};
    addr.sin_port   = htons(config.server_udp_port);
    if (!wd_endpoint_parse(&addr, state.server_host.c_str()))
    {
        WD_LOG_ERROR("invalid IP address for UDP peer: %s", state.server_host.c_str());
        return false;
    }
    if (::connect(state.session.transport.udp_fd, reinterpret_cast<sockaddr*>(&addr), wd_endpoint_len(&addr)) < 0) [[unlikely]]
    {
        WD_LOG_ERROR("connect UDP peer failed: %s", std::strerror(errno));
        return false;
    }
    WD_LOG_INFO("UDP peer connected: %s:%u", state.server_host.c_str(), config.server_udp_port);
    return true;
}

static bool make_tcp_peer(const ClientState& state, wd_endpoint& addr) {
    addr            = {};
    addr.sin_port   = htons(state.tcp_port);
    if (!wd_endpoint_parse(&addr, state.server_host.c_str()))
    {
        WD_LOG_ERROR("invalid IP address: %s", state.server_host.c_str());
        return false;
    }
    return true;
}

static bool connect_tcp_requests(const ClientState& state, wd_tcp_connect_request* requests, size_t count, uint64_t timeout_ns,
                                 int control_fd) {
    wd_endpoint peer{};
    if (!make_tcp_peer(state, peer))
    {
        return false;
    }
#if WD_SECURITY_BACKEND_BUILT
    const uint64_t deadline = wd_now_ns() + timeout_ns;
#endif
    bool ok = wd_tcp_connect_batch(&peer, requests, count, timeout_ns, control_fd, configure_connected_tcp_socket);
#if WD_SECURITY_BACKEND_BUILT
    if (ok && state.session.lite)
    {
        // The control hello is sent separately. All auxiliary hellos,
        // including reconnects, must prove possession before publication.
        for (size_t i = 0; i < count; ++i)
        {
            auto& request = requests[i];
            if (request.fd >= 0 && request.message_type &&
                wd_lite_client_authenticate(state.session.lite, request.fd, request.message_type, request.payload,
                                             request.payload_size, deadline))
            {
                request.error = EACCES;
                ::close(request.fd);
                request.fd = -1;
                if (request.required)
                    ok = false;
            }
        }
        if (!ok)
        {
            for (size_t i = 0; i < count; ++i)
            {
                if (requests[i].fd >= 0)
                    ::close(requests[i].fd);
                requests[i].fd = -1;
            }
        }
    }
#endif
    for (size_t i = 0; i < count; ++i)
    {
        if (requests[i].error)
        {
            WD_LOG_WARN("%s failed: %s", requests[i].label, std::strerror(requests[i].error));
        }
    }
    return ok;
}

bool open_tcp_socket(ClientState& state) {
    wd_tcp_connect_request request{"control", 0, nullptr, 0, true, -1, 0};
    if (!connect_tcp_requests(state, &request, 1, WD_TCP_NEGOTIATION_FRAME_MAX_LIFETIME_NS, -1))
    {
        return false;
    }
    state.session.transport.control_fd = request.fd;
    log_tcp_channel_endpoint("control", request.fd);
    return true;
}

bool create_selection_tcp_transport(ClientState& state, int* out_fd, ClientAsyncTcpSender** out_sender) {
    if (!out_fd || !out_sender)
    {
        return false;
    }
    *out_fd     = -1;
    *out_sender = nullptr;
    wd_selection_channel_hello_payload hello{};
    uint16_t                           rtt_ms;
    {
        std::lock_guard<std::mutex> lock(state.config_mutex);
        hello.session_id       = state.config.session_id;
        hello.connection_token = state.config.connection_token;
        rtt_ms                 = state.config.link_rtt_ms;
    }
    wd_tcp_connect_request request{"selection", WD_MSG_SELECTION_CHANNEL_HELLO, &hello, sizeof(hello), true, -1, 0};
    if (!connect_tcp_requests(state, &request, 1, wd_tcp_aux_connect_timeout_ns(rtt_ms), -1))
    {
        return false;
    }
    static_assert(WD_CLIENT_SELECTION_TX_PENDING_BYTES >=
                  WD_TCP_HEADER_WIRE_SIZE + sizeof(wd_selection_payload_header) + WD_SELECTION_MAX_TEXT_BYTES);
    ClientAsyncTcpSender* sender = create_client_tcp_sender("selection", WD_CLIENT_SELECTION_TX_PENDING_BYTES);
    if (!sender)
    {
        ::close(request.fd);
        return false;
    }
    *out_fd     = request.fd;
    *out_sender = sender;
    return true;
}

bool open_auxiliary_tcp_sockets(ClientState& state) {
    wd_input_channel_hello_payload     input{};
    wd_selection_channel_hello_payload selection{};
    wd_video_channel_hello_payload     video{};
    wd_audio_channel_hello_payload     audio{};
    uint16_t                           rtt_ms;
    {
        std::lock_guard<std::mutex> lock(state.config_mutex);
        input.session_id = selection.session_id = video.session_id = audio.session_id = state.config.session_id;
        input.connection_token = selection.connection_token = video.connection_token = audio.connection_token =
            state.config.connection_token;
        rtt_ms = state.config.link_rtt_ms;
    }
    video.video_codecs    = state.video_codecs;
    video.video_transport = state.video_transport;
    audio.audio_codecs    = state.audio_codec;
    audio.audio_transport = state.audio_transport;

    wd_tcp_connect_request requests[WD_TCP_CONNECT_BATCH_MAX] = {
        {"input", WD_MSG_INPUT_CHANNEL_HELLO, &input, sizeof(input), true, -1, 0},
        {"selection", WD_MSG_SELECTION_CHANNEL_HELLO, &selection, sizeof(selection), true, -1, 0},
    };
    size_t       count       = 2;
    const size_t video_index = state.video_stream_negotiated ? count++ : WD_TCP_CONNECT_BATCH_MAX;
    const size_t audio_index = state.audio_stream_negotiated && state.session.audio_playback ? count++ : WD_TCP_CONNECT_BATCH_MAX;
    if (video_index < count)
    {
        requests[video_index] = {"video", WD_MSG_VIDEO_CHANNEL_HELLO, &video, sizeof(video), false, -1, 0};
    }
    if (audio_index < count)
    {
        requests[audio_index] = {"audio", WD_MSG_AUDIO_CHANNEL_HELLO, &audio, sizeof(audio), false, -1, 0};
    }
    const uint64_t timeout_ns = wd_tcp_aux_connect_timeout_ns(rtt_ms);
    WD_LOG_DEBUG("establishing %zu auxiliary TCP channels in parallel rtt=%u ms deadline=%llu ms", count, static_cast<unsigned>(rtt_ms),
                 static_cast<unsigned long long>(timeout_ns / WD_NSEC_PER_MSEC));
    if (!connect_tcp_requests(state, requests, count, timeout_ns, state.session.transport.control_fd))
    {
        return false;
    }

    ClientAsyncTcpSender* input_sender     = create_client_tcp_sender("input");
    ClientAsyncTcpSender* selection_sender = create_client_tcp_sender("selection", WD_CLIENT_SELECTION_TX_PENDING_BYTES);
    if (!input_sender || !selection_sender)
    {
        destroy_client_tcp_sender(input_sender);
        destroy_client_tcp_sender(selection_sender);
        for (size_t i = 0; i < count; ++i)
        {
            if (requests[i].fd >= 0)
            {
                ::close(requests[i].fd);
            }
        }
        return false;
    }

    // No session worker has started yet. Publish only after both mandatory
    // transports and senders exist; media failures remain independent.
    state.session.transport.input_fd     = requests[0].fd;
    state.session.input_tcp_sender       = input_sender;
    state.session.transport.selection_fd = requests[1].fd;
    state.session.selection_tcp_sender   = selection_sender;
    state.session.selection_tcp_connected.store(true, std::memory_order_release);
    log_tcp_channel_endpoint("input", requests[0].fd);
    log_tcp_channel_endpoint("selection", requests[1].fd);
    if (video_index < count && requests[video_index].fd >= 0)
    {
        const int                   fd = requests[video_index].fd;
        std::lock_guard<std::mutex> lock(state.session.video_tcp_mutex);
        state.session.transport.video_fd = fd;
        state.session.video_tcp_connected.store(true, std::memory_order_release);
        state.session.video_unavailable.store(false, std::memory_order_release);
        log_tcp_channel_endpoint("video", fd);
    }
    if (audio_index < count && requests[audio_index].fd >= 0)
    {
        const int                   fd = requests[audio_index].fd;
        std::lock_guard<std::mutex> lock(state.session.audio_tcp_mutex);
        state.session.transport.audio_fd = fd;
        state.session.audio_tcp_connected.store(true, std::memory_order_release);
        log_tcp_channel_endpoint("audio", fd);
    }
    return true;
}

} // namespace waydisplay
