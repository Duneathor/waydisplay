#define _GNU_SOURCE
#include "waydisplay/wd_endpoint.h"
#include "../../src/client/wd_secure_connect.h"
#include "../../src/server/wd_net_listener.h"
#include "../../src/server/wd_secure_admission.h"
#include "test_temp.h"
#include "waydisplay/wd_time.h"
#include "wd_secure_control_dispatch.h"
#include "wd_security_runtime.h"
#include "wd_security_storage.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <netinet/tcp.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static void pump(struct wd_security_tls* from, struct wd_security_tls* to) {
    unsigned char bytes[4096];
    size_t        n = wd_security_tls_output_pending(from);
    if (n > sizeof(bytes))
        n = sizeof(bytes);
    if (n > wd_security_tls_input_space(to))
        n = wd_security_tls_input_space(to);
    if (!n)
        return;
    WD_TEST_CHECK(wd_security_tls_drain(from, bytes, n) == (ssize_t)n);
    WD_TEST_CHECK(wd_security_tls_feed(to, bytes, n) == (ssize_t)n);
}

static void handshake(struct wd_security_runtime* server, struct wd_security_runtime* client) {
    struct wd_security_tls *s = NULL, *c = NULL;
    WD_TEST_CHECK(!wd_security_tls_accept(&s, wd_security_runtime_server_profile(server), 100));
    WD_TEST_CHECK(!wd_security_tls_connect(&c, WD_SECURITY_CHANNEL_CONTROL, wd_security_runtime_client_pin(client), 100));
    int sr = -EAGAIN, cr = -EAGAIN;
    for (unsigned i = 0; i < 1000 && (sr != 1 || cr != 1); ++i)
    {
        if (cr == -EAGAIN)
            cr = wd_security_tls_handshake(c, 100);
        WD_TEST_CHECK(cr == 1 || cr == -EAGAIN);
        pump(c, s);
        if (sr == -EAGAIN)
            sr = wd_security_tls_handshake(s, 100);
        WD_TEST_CHECK(sr == 1 || sr == -EAGAIN);
        pump(s, c);
    }
    WD_TEST_CHECK(sr == 1 && cr == 1);
    wd_security_tls_destroy(c);
    wd_security_tls_destroy(s);
}

static int dial(uint16_t port) {
    int                fd   = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    struct wd_endpoint addr = {.sin_family = AF_INET, .sin_port = htons(port), .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    WD_TEST_CHECK(fd >= 0 && !connect(fd, (struct sockaddr*)&addr, sizeof(addr)));
    return fd;
}
static void admission_turn(struct wd_secure_admission* a) {
    struct pollfd p[WD_SECURE_ADMISSION_POLL_CAPACITY];
    uint64_t      now = wd_now_ns();
    nfds_t        n   = wd_secure_admission_pollfds(a, now, p);
    WD_TEST_CHECK(poll(p, n, wd_secure_admission_timeout(a, now, 1)) >= 0);
    WD_TEST_CHECK(!wd_secure_admission_service(a, p, wd_now_ns()));
}
struct dispatch_test {
    wd_security_handle handle;
    uint16_t           type;
    const void*        payload;
    size_t             size;
    unsigned           received;
    int                result;
};
static int receive_control(void* context, wd_security_handle handle, const struct wd_tcp_message* message) {
    struct dispatch_test* t = context;
    WD_TEST_CHECK(handle == t->handle && message->message_type == t->type);
    WD_TEST_CHECK(message->payload_size == t->size);
    WD_TEST_CHECK(!memcmp(message->payload, t->payload, t->size));
    ++t->received;
    return t->result;
}
static struct wd_buffer* dispatch_frame(uint16_t type, const void* payload, uint32_t size) {
    struct wd_buffer* frame = wd_buffer_alloc(WD_TCP_HEADER_WIRE_SIZE + size);
    WD_TEST_CHECK(frame);
    WD_TEST_CHECK(wd_tcp_frame_header_encode(wd_buffer_data(frame), type, size));
    memcpy(wd_buffer_data(frame) + WD_TCP_HEADER_WIRE_SIZE, payload, size);
    return frame;
}
struct producer_test {
    struct wd_buffer* frame;
    unsigned          accepted;
};
static void producer_accepted(void* context, struct wd_buffer* frame) {
    struct producer_test* p = context;
    WD_TEST_CHECK(p->frame == frame);
    wd_buffer_release(p->frame);
    p->frame = NULL;
    ++p->accepted;
}
static int service_drain(void* context, uint64_t generation, wd_tcp_queue_sink_fn sink, void* sink_context, uint64_t now) {
    struct producer_test* p = context;
    if (!p->frame)
        return 0;
    int rc = sink(sink_context, generation, p->frame, now);
    if (rc == -EAGAIN)
        return 0;
    if (rc)
        return rc;
    producer_accepted(p, p->frame);
    return 1;
}
static void dispatch_exchange(const struct wd_secure_control_dispatch* tx, const struct wd_secure_control_dispatch* rx, uint16_t type,
                              const void* payload, uint32_t size, int result) {
    struct wd_buffer*                 frame = dispatch_frame(type, payload, size);
    struct producer_test              p     = {frame, 0};
    struct wd_secure_control_dispatch sink  = *tx;
    WD_TEST_CHECK(service_drain(&p, sink.handle, wd_secure_control_dispatch_sink, &sink, wd_now_ns()) == 1);
    wd_security_session_reap(sink.registry);
    WD_TEST_CHECK(!p.frame && p.accepted == 1);
    WD_TEST_CHECK(!service_drain(&p, sink.handle, wd_secure_control_dispatch_sink, &sink, wd_now_ns()));
    struct dispatch_test t          = {rx->handle, type, payload, size, 0, result};
    struct dispatch_test unexpected = {tx->handle, 0, NULL, 0, 0, 0};
    uint64_t             end        = wd_now_ns() + UINT64_C(5000000000);
    while (!t.received && wd_now_ns() < end)
    {
        struct pollfd pfds[] = {wd_secure_control_dispatch_pollfd(tx), wd_secure_control_dispatch_pollfd(rx)};
        WD_TEST_CHECK(pfds[0].fd >= 0 && pfds[1].fd >= 0);
        WD_TEST_CHECK(poll(pfds, 2, 1) >= 0);
        int a = wd_secure_control_dispatch_step(tx, wd_now_ns(), receive_control, &unexpected);
        WD_TEST_CHECK(a == 0 || a == 2);
        int b = wd_secure_control_dispatch_step(rx, wd_now_ns(), receive_control, &t);
        WD_TEST_CHECK(t.received ? b == (result ? result : 2) : (b == 0 || b == 2));
    }
    WD_TEST_CHECK(t.received == 1 && !unexpected.received);
}
struct negotiation_test {
    struct wd_secure_control_negotiation* n;
    unsigned                              received;
    uint64_t                              rtt;
};
static int receive_negotiation(void* context, wd_security_handle handle, const struct wd_tcp_message* message) {
    struct negotiation_test* t  = context;
    int                      rc = wd_secure_control_negotiation_receive(t->n, handle, message, wd_now_ns(), &t->rtt);
    if (rc != 1)
        return rc ? rc : -EPROTO;
    ++t->received;
    return 0;
}
static void negotiation_probe(struct wd_security_session_registry* client, struct wd_security_session_registry* server) {
    struct wd_secure_control_negotiation c, s;
    WD_TEST_CHECK(!wd_secure_control_negotiation_init(&c, client, wd_security_session_current(client)));
    WD_TEST_CHECK(!wd_secure_control_negotiation_init(&s, server, wd_security_session_current(server)));
    struct wd_link_probe_payload ping = {.session_id = 1, .connection_token = 7, .sequence = 4, .timestamp_ns = wd_now_ns()};
    WD_TEST_CHECK(!wd_secure_control_negotiation_ping(&s, &ping));
    WD_TEST_CHECK(wd_secure_control_negotiation_ping(&s, &ping) == -EAGAIN);
    WD_TEST_CHECK(wd_secure_control_negotiation_flush(&s, wd_now_ns()) == 1);
    struct wd_link_probe_payload altered = ping;
    altered.timestamp_ns ^= 1u;
    struct wd_tcp_message bad = {.message_type = WD_MSG_LINK_PROBE_PONG, .payload_size = sizeof(altered), .payload = (uint8_t*)&altered};
    WD_TEST_CHECK(wd_secure_control_negotiation_receive(&s, s.dispatch.handle, &bad, wd_now_ns(), NULL) == -EPROTO);
    WD_TEST_CHECK(s.awaiting_pong);
    struct producer_test p = {dispatch_frame(WD_MSG_LINK_PROBE_PING, &ping, sizeof(ping)), 0};
    WD_TEST_CHECK(!service_drain(&p, s.dispatch.handle, wd_secure_control_dispatch_sink, &s.dispatch, wd_now_ns()));
    WD_TEST_CHECK(p.frame && !p.accepted);
    WD_TEST_CHECK(wd_secure_control_dispatch_sink(&s.dispatch, s.dispatch.handle, p.frame, wd_now_ns()) == -EAGAIN);
    WD_TEST_CHECK(wd_secure_control_dispatch_sink(&s.dispatch, 0, p.frame, wd_now_ns()) == -ESTALE);
    wd_buffer_release(p.frame);
    struct negotiation_test ct = {&c, 0, 0}, st = {&s, 0, 0};
    uint64_t                end = wd_now_ns() + UINT64_C(5000000000);
    while (!st.received && wd_now_ns() < end)
    {
        struct pollfd fds[] = {wd_secure_control_dispatch_pollfd(&c.dispatch), wd_secure_control_dispatch_pollfd(&s.dispatch)};
        WD_TEST_CHECK(poll(fds, 2, 1) >= 0);
        WD_TEST_CHECK(wd_secure_control_dispatch_step(&s.dispatch, wd_now_ns(), receive_negotiation, &st) >= 0);
        WD_TEST_CHECK(wd_secure_control_dispatch_step(&c.dispatch, wd_now_ns(), receive_negotiation, &ct) >= 0);
        WD_TEST_CHECK(wd_secure_control_negotiation_flush(&c, wd_now_ns()) >= 0);
    }
    WD_TEST_CHECK(ct.received == 1 && st.received == 1 && !s.awaiting_pong && st.rtt > 0);
    struct wd_tcp_message replay = {.message_type = WD_MSG_LINK_PROBE_PONG, .payload_size = sizeof(ping), .payload = (uint8_t*)&ping};
    WD_TEST_CHECK(wd_secure_control_negotiation_receive(&s, s.dispatch.handle, &replay, wd_now_ns(), NULL) == -EPROTO);
    wd_secure_control_negotiation_clear(&c);
    wd_secure_control_negotiation_clear(&s);
}
static void service_config(struct wd_security_session_registry* client, struct wd_security_session_registry* server) {
    struct wd_secure_control_negotiation c, s;
    WD_TEST_CHECK(!wd_secure_control_negotiation_init(&c, client, wd_security_session_current(client)));
    WD_TEST_CHECK(!wd_secure_control_negotiation_init(&s, server, wd_security_session_current(server)));
    const struct wd_server_config_payload cfg = {.session_id          = 1,
                                                 .connection_token    = 7,
                                                 .config_epoch        = 1,
                                                 .content_epoch       = 1,
                                                 .server_udp_port     = 12345,
                                                 .width               = 800,
                                                 .height              = 608,
                                                 .tile_width          = 16,
                                                 .tile_height         = 16,
                                                 .tiles_x             = 50,
                                                 .tiles_y             = 38,
                                                 .total_tiles         = 1900,
                                                 .pixel_format        = WD_PIXEL_FORMAT_XRGB8888,
                                                 .compression_mode    = WD_COMPRESSION_ZSTD,
                                                 .zstd_level          = 1,
                                                 .udp_payload_target  = WD_MIN_PROBED_UDP_PAYLOAD,
                                                 .capabilities        = WD_SERVER_CAP_VIDEO_STREAM | WD_SERVER_CAP_AUDIO_STREAM,
                                                 .video_codecs        = WD_VIDEO_CODEC_H265,
                                                 .video_transport     = WD_VIDEO_TRANSPORT_TCP,
                                                 .media_clock_id      = 42,
                                                 .audio_codec         = WD_AUDIO_CODEC_OPUS,
                                                 .audio_transport     = WD_AUDIO_TRANSPORT_TCP,
                                                 .audio_sample_rate   = WD_AUDIO_SAMPLE_RATE_DEFAULT,
                                                 .audio_channels      = 2,
                                                 .audio_frame_samples = WD_AUDIO_FRAME_SAMPLES_DEFAULT,
                                                 .audio_bitrate       = WD_AUDIO_BITRATE_DEFAULT};
    WD_TEST_CHECK(!wd_secure_control_negotiation_config(&s, &cfg));
    WD_TEST_CHECK(wd_secure_control_negotiation_config(&s, &cfg) == -EAGAIN);
    uint64_t now = wd_now_ns(), deadline = wd_secure_control_dispatch_deadline(&s.dispatch);
    WD_TEST_CHECK(deadline > now);
    WD_TEST_CHECK(wd_secure_control_timeout(&s.dispatch, deadline, -1, 0) == 0);
    WD_TEST_CHECK(wd_secure_control_timeout(&s.dispatch, deadline - 1, -1, 0) == 1);
    WD_TEST_CHECK(wd_secure_control_timeout(&s.dispatch, now, 0, 0) == 0);
    WD_TEST_CHECK(wd_secure_control_timeout(&s.dispatch, now, -1, 1) == 0);
    struct dispatch_test         ct       = {c.dispatch.handle, WD_MSG_SERVER_CONFIG, &cfg, sizeof(cfg), 0, 0};
    struct dispatch_test         st       = {s.dispatch.handle, 0, NULL, 0, 0, 0};
    uint64_t                     end      = now + UINT64_C(5000000000);
    struct wd_link_probe_payload ping     = {.session_id = 1, .connection_token = 7, .sequence = 10, .timestamp_ns = now};
    struct producer_test         producer = {dispatch_frame(WD_MSG_LINK_PROBE_PING, &ping, sizeof(ping)), 0};
    int                          cr = 2, sr = 2;
    while (!ct.received && wd_now_ns() < end)
    {
        struct pollfd p[] = {wd_secure_control_dispatch_pollfd(&c.dispatch), wd_secure_control_dispatch_pollfd(&s.dispatch)};
        now               = wd_now_ns();
        int timeout       = wd_secure_control_timeout(&c.dispatch, now, 1, cr == 2);
        timeout           = wd_secure_control_timeout(&s.dispatch, now, timeout, sr == 2);
        WD_TEST_CHECK(poll(p, 2, timeout) >= 0);
        sr = wd_secure_control_service(&s, wd_now_ns(), receive_control, &st, service_drain, &producer);
        cr = wd_secure_control_service(&c, wd_now_ns(), receive_control, &ct, NULL, NULL);
        WD_TEST_CHECK(sr >= 0 && cr >= 0);
    }
    WD_TEST_CHECK(ct.received == 1 && !st.received && !s.pending);
    /* The producer cannot overtake the staged config. Finish the next frame. */
    ct = (struct dispatch_test){c.dispatch.handle, WD_MSG_LINK_PROBE_PING, &ping, sizeof(ping), 0, 0};
    while (!ct.received && wd_now_ns() < end)
    {
        struct pollfd p[] = {wd_secure_control_dispatch_pollfd(&c.dispatch), wd_secure_control_dispatch_pollfd(&s.dispatch)};
        WD_TEST_CHECK(poll(p, 2, 1) >= 0);
        WD_TEST_CHECK(wd_secure_control_service(&s, wd_now_ns(), receive_control, &st, service_drain, &producer) >= 0);
        WD_TEST_CHECK(wd_secure_control_service(&c, wd_now_ns(), receive_control, &ct, NULL, NULL) >= 0);
    }
    WD_TEST_CHECK(ct.received == 1 && !st.received && producer.accepted == 1 && !producer.frame);
    wd_secure_control_negotiation_clear(&c);
    wd_secure_control_negotiation_clear(&s);
}
struct loop_test {
    const struct wd_security_pin* pin;
    uint16_t                      port;
    wd_security_handle            generation;
    unsigned                      changes;
    unsigned                      received;
};
static int loop_generation(void* context, wd_security_handle generation) {
    struct loop_test* t = context;
    t->generation       = generation;
    ++t->changes;
    return 0;
}
static int loop_receive(void* context, wd_security_handle generation, const struct wd_tcp_message* message) {
    struct loop_test* t = context;
    WD_TEST_CHECK(generation && generation == t->generation);
    WD_TEST_CHECK(message->message_type == WD_MSG_CLIENT_HELLO);
    const struct wd_client_hello_payload expected = {.client_udp_port = 12345};
    WD_TEST_CHECK(message->payload_size == sizeof(expected));
    WD_TEST_CHECK(!memcmp(message->payload, &expected, sizeof(expected)));
    ++t->received;
    return 0;
}
static void bind_on_listener(struct wd_secure_admission* a, struct wd_security_session_registry* client, const struct wd_security_pin* pin,
                             uint16_t port, enum wd_security_channel_class channel) {
    struct wd_security_session_registry*   server        = a->registry;
    wd_security_handle                     parent        = wd_security_session_current(client);
    wd_security_handle                     server_parent = wd_security_session_current(server);
    struct wd_security_control*            c             = wd_security_session_control(client, parent);
    const struct wd_server_config_payload* cfg           = wd_security_control_negotiated_config(c);
    WD_TEST_CHECK(cfg);
    struct wd_security_control* remote_control = wd_security_session_control(server, server_parent);
    WD_TEST_CHECK(!wd_security_keys_allow(wd_security_control_keys(c), channel, 1));
    WD_TEST_CHECK(!wd_security_keys_allow(wd_security_control_keys(remote_control), channel, 1));
    struct wd_security_auth_metrics before, after;
    wd_security_auth_pool_get_metrics(wd_security_runtime_auth_pool(a->runtime), &before);
    struct wd_security_auxiliary* aux = NULL;
    WD_TEST_CHECK(!wd_security_auxiliary_connect(&aux, dial(port), channel, pin, wd_security_control_keys(c), cfg->session_id,
                                                 cfg->connection_token, wd_now_ns()));
    if (channel == WD_SECURITY_CHANNEL_VIDEO)
        WD_TEST_CHECK(!wd_security_auxiliary_set_video_codec(aux, cfg->video_codecs));
    if (channel == WD_SECURITY_CHANNEL_AUDIO)
        WD_TEST_CHECK(!wd_security_auxiliary_set_audio_config(aux, cfg));
    wd_security_handle local = 0;
    WD_TEST_CHECK(!wd_security_session_track_auxiliary(client, parent, aux, &local));
    const uint64_t end   = wd_now_ns() + 5u * WD_NSEC_PER_SEC;
    bool           bound = false;
    while (wd_now_ns() < end)
    {
        struct wd_tcp_message m;
        int                   rc = wd_security_session_step(client, local, wd_now_ns(), &m);
        WD_TEST_CHECK(rc == 0 || rc == 2);
        if (wd_security_auxiliary_state(aux) == WD_SECURITY_AUX_CANDIDATE)
            WD_TEST_CHECK(!wd_security_session_commit(client, local, wd_now_ns()));
        admission_turn(a);
        wd_security_handle remote = wd_security_session_current_auxiliary(server, channel);
        if (remote)
        {
            rc = wd_security_session_step(server, remote, wd_now_ns(), &m);
            WD_TEST_CHECK(rc == 0 || rc == 2);
            WD_TEST_CHECK(!wd_security_session_dispatchable(server, remote));
            if (wd_security_auxiliary_bound(aux) && wd_security_auxiliary_bound(wd_security_session_auxiliary(server, remote)))
            {
                bound = true;
                break;
            }
        }
    }
    WD_TEST_CHECK(bound && wd_security_session_current(server) == server_parent);
    WD_TEST_CHECK(wd_security_session_current_auxiliary(client, channel) == local);
    if (channel == WD_SECURITY_CHANNEL_AUDIO)
    {
        wd_security_handle remote = wd_security_session_current_auxiliary(server, channel);
        int fd = wd_security_auxiliary_fd(wd_security_session_auxiliary(server, remote));
        int nodelay = -1;
        socklen_t size = sizeof(nodelay);
        WD_TEST_CHECK(getsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &nodelay, &size) == 0);
        fprintf(stderr, "authenticated server audio TCP_NODELAY=%d\n", nodelay);
        WD_TEST_CHECK(nodelay == 1);
    }
    wd_security_auth_pool_get_metrics(wd_security_runtime_auth_pool(a->runtime), &after);
    WD_TEST_CHECK(before.submitted == after.submitted);
}
static void dispatch_control(struct wd_security_session_registry* client, struct wd_security_session_registry* server,
                             struct wd_secure_server_loop* loop, struct loop_test* lt) {
    struct wd_secure_control_dispatch tx, rx, stale;
    wd_security_handle                ch = wd_security_session_current(client), sh = wd_security_session_current(server);
    WD_TEST_CHECK(!wd_secure_control_dispatch_init(&tx, client, ch));
    WD_TEST_CHECK(!wd_secure_control_dispatch_init(&rx, server, sh));
    WD_TEST_CHECK(wd_secure_control_dispatch_init(&stale, client, 0) == -ESTALE);
    WD_TEST_CHECK(wd_secure_control_dispatch_pollfd(&stale).fd == -1);
    WD_TEST_CHECK(!wd_secure_control_dispatch_deadline(&stale));
    WD_TEST_CHECK(wd_secure_control_dispatch_deadline(&tx) > 0);
    const struct wd_client_hello_payload hello = {.client_udp_port = 12345};
    struct wd_buffer*                    frame = dispatch_frame(WD_MSG_CLIENT_HELLO, &hello, sizeof(hello));
    WD_TEST_CHECK(wd_secure_control_dispatch_queue(&stale, frame, wd_now_ns()) == -ESTALE);
    wd_buffer_release(frame);
    struct wd_secure_control_negotiation initial;
    WD_TEST_CHECK(!wd_secure_control_negotiation_init(&initial, client, ch));
    WD_TEST_CHECK(!wd_secure_control_negotiation_hello(&initial, &hello));
    WD_TEST_CHECK(wd_secure_control_negotiation_hello(&initial, &hello) == -EAGAIN);
    WD_TEST_CHECK(wd_secure_control_negotiation_flush(&initial, wd_now_ns()) == 1);
    WD_TEST_CHECK(!wd_secure_control_negotiation_flush(&initial, wd_now_ns()));
    struct dispatch_test unexpected = {ch, 0, NULL, 0, 0, 0};
    uint64_t             hello_end  = wd_now_ns() + UINT64_C(5000000000);
    while (!lt->received && wd_now_ns() < hello_end)
    {
        struct pollfd fds[] = {wd_secure_control_dispatch_pollfd(&tx), wd_secure_control_dispatch_pollfd(&rx)};
        WD_TEST_CHECK(poll(fds, 2, 1) >= 0);
        WD_TEST_CHECK(wd_secure_control_dispatch_step(&tx, wd_now_ns(), receive_control, &unexpected) >= 0);
        short wake;
        WD_TEST_CHECK(!wd_secure_server_loop_turn(loop, -1, 1, &wake, loop_generation, loop_receive, NULL, lt));
        WD_TEST_CHECK(!wake);
    }
    WD_TEST_CHECK(lt->received == 1 && !unexpected.received);
    wd_secure_control_negotiation_clear(&initial);
    frame = dispatch_frame(WD_MSG_CLIENT_HELLO, &hello, sizeof(hello));
    WD_TEST_CHECK(wd_secure_control_dispatch_queue(&tx, frame, wd_now_ns()) == -EPROTO);
    wd_buffer_release(frame);
    const struct wd_client_stats_payload stats = {0};
    frame                                      = dispatch_frame(WD_MSG_CLIENT_STATS, &stats, sizeof(stats));
    WD_TEST_CHECK(wd_secure_control_dispatch_queue(&tx, frame, wd_now_ns()) == -EPROTO);
    wd_buffer_release(frame);
    negotiation_probe(client, server);
    service_config(client, server);
    const struct wd_security_pin* pin = lt->pin;
    bind_on_listener(&loop->admission, client, pin, lt->port, WD_SECURITY_CHANNEL_INPUT);
    bind_on_listener(&loop->admission, client, pin, lt->port, WD_SECURITY_CHANNEL_SELECTION);
    bind_on_listener(&loop->admission, client, pin, lt->port, WD_SECURITY_CHANNEL_VIDEO);
    bind_on_listener(&loop->admission, client, pin, lt->port, WD_SECURITY_CHANNEL_AUDIO);
    const struct wd_link_probe_payload ping = {.session_id = 1, .connection_token = 7, .sequence = 3, .timestamp_ns = 99};
    dispatch_exchange(&rx, &tx, WD_MSG_LINK_PROBE_PING, &ping, sizeof(ping), 0);
    WD_TEST_CHECK(wd_security_session_current(server) == sh && wd_security_session_current(client) == ch);
    dispatch_exchange(&tx, &rx, WD_MSG_LINK_PROBE_PONG, &ping, sizeof(ping), -EPROTO);
    WD_TEST_CHECK(!wd_security_session_current(server));
    WD_TEST_CHECK(wd_secure_control_dispatch_pollfd(&rx).fd == -1);
    struct dispatch_test t = {sh, WD_MSG_LINK_PROBE_PONG, &ping, sizeof(ping), 0, 0};
    WD_TEST_CHECK(wd_secure_control_dispatch_step(&rx, wd_now_ns(), receive_control, &t) == -ESTALE);
    WD_TEST_CHECK(!t.received);
}
static void admission(struct wd_security_runtime* server, int root, const struct wd_security_pin* pin) {
    struct wd_net_listener listener;
    wd_net_listener_init(&listener);
    struct wd_endpoint loopback = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    WD_TEST_CHECK(wd_net_listener_open(&listener, 0, 0, &loopback, NULL, NULL));
    struct wd_security_session_registry* r = NULL;
    WD_TEST_CHECK(!wd_security_session_registry_create(&r, NULL, NULL));
    struct wd_secure_admission a;
    WD_TEST_CHECK(!wd_secure_admission_init(&a, listener.listen_fd, server, r));
    int slow[WD_SECURITY_PENDING_PER_SOURCE + 1];
    for (size_t i = 0; i < sizeof(slow) / sizeof(slow[0]); ++i)
        slow[i] = dial(listener.tcp_port);
    admission_turn(&a);
    size_t count = 0;
    for (size_t i = 0; i < WD_SECURITY_PENDING_CONNECTIONS; ++i)
        count += a.slots[i].handle != 0;
    WD_TEST_CHECK(count == WD_SECURITY_PENDING_PER_SOURCE);
    WD_TEST_CHECK(!wd_security_session_current(r));
    WD_TEST_CHECK(!wd_secure_admission_service(&a, NULL, wd_now_ns() + UINT64_C(60000000000)));
    for (size_t i = 0; i < WD_SECURITY_PENDING_CONNECTIONS; ++i)
        WD_TEST_CHECK(!a.slots[i].handle);
    for (size_t i = 0; i < sizeof(slow) / sizeof(slow[0]); ++i)
        close(slow[i]);
    char endpoint[64], trustfile[64];
    snprintf(endpoint, sizeof(endpoint), "127.0.0.1:%u", (unsigned)listener.tcp_port);
    snprintf(trustfile, sizeof(trustfile), "trust-127.0.0.1-%u.pin", (unsigned)listener.tcp_port);
    WD_TEST_CHECK(!wd_security_trust_add(root, endpoint, pin));
    struct wd_security_runtime* client = NULL;
    WD_TEST_CHECK(!wd_security_runtime_client_load(&client, root, endpoint));
    struct wd_security_session_registry* cr = NULL;
    WD_TEST_CHECK(!wd_security_session_registry_create(&cr, NULL, NULL));
    struct wd_endpoint peer = {.sin_family = AF_INET, .sin_port = htons(listener.tcp_port), .sin_addr = loopback.sin_addr};
    int                pass[2];
    WD_TEST_CHECK(!pipe(pass));
    WD_TEST_CHECK(write(pass[1], "password", 8) == 8);
    close(pass[1]);
    struct wd_secure_connect* attempt = NULL;
    struct wd_endpoint        wrong   = peer;
    wrong.sin_port ^= htons(1);
    WD_TEST_CHECK(wd_secure_connect_start(&attempt, client, cr, &wrong, wd_secure_password_fd, &pass[0]) == -EINVAL && !attempt);
    WD_TEST_CHECK(!wd_secure_connect_start(&attempt, client, cr, &peer, wd_secure_password_fd, &pass[0]));
    close(pass[0]);
    struct pollfd cp = wd_secure_connect_pollfd(attempt);
    WD_TEST_CHECK(cp.fd >= 0 && (fcntl(cp.fd, F_GETFL) & O_NONBLOCK) && (fcntl(cp.fd, F_GETFD) & FD_CLOEXEC));
    uint64_t end = wd_now_ns() + UINT64_C(5000000000);
    int      rc  = 0;
    while (rc != 1 && wd_now_ns() < end)
    {
        cp = wd_secure_connect_pollfd(attempt);
        WD_TEST_CHECK(poll(&cp, 1, rc == 2 ? 0 : 1) >= 0);
        rc = wd_secure_connect_step(attempt, cp.revents, wd_now_ns());
        WD_TEST_CHECK(rc >= 0);
        admission_turn(&a);
        wd_security_handle h = wd_security_session_current(r);
        if (h)
        {
            struct wd_tcp_message m;
            int                   sr = wd_security_session_step(r, h, wd_now_ns(), &m);
            WD_TEST_CHECK(sr == 0 || sr == 2);
        }
    }
    WD_TEST_CHECK(rc == 1 && wd_secure_connect_handle(attempt) == wd_security_session_current(cr));
    wd_security_handle ch = wd_secure_connect_handle(attempt);
    WD_TEST_CHECK(ch && wd_security_control_state(wd_security_session_control(cr, ch)) == WD_SECURITY_CONTROL_NEGOTIATING);
    wd_secure_connect_destroy(attempt);
    WD_TEST_CHECK(wd_security_session_current(cr) == ch);
    wd_security_handle current = wd_security_session_current(r);
    WD_TEST_CHECK(current && wd_security_control_state(wd_security_session_control(r, current)) == WD_SECURITY_CONTROL_NEGOTIATING);
    /* A cancelled/expired replacement must not retire the current client. */
    WD_TEST_CHECK(!pipe(pass));
    WD_TEST_CHECK(write(pass[1], "password", 8) == 8);
    close(pass[1]);
    WD_TEST_CHECK(!wd_secure_connect_start(&attempt, client, cr, &peer, wd_secure_password_fd, &pass[0]));
    close(pass[0]);
    WD_TEST_CHECK(wd_secure_connect_step(attempt, 0, wd_secure_connect_deadline(attempt)) == -ETIMEDOUT);
    WD_TEST_CHECK(wd_secure_connect_pollfd(attempt).fd == -1);
    wd_secure_connect_destroy(attempt);
    WD_TEST_CHECK(wd_security_session_current(cr) == ch);
    WD_TEST_CHECK(!pipe(pass));
    WD_TEST_CHECK(write(pass[1], "incorrect", 9) == 9);
    close(pass[1]);
    WD_TEST_CHECK(!wd_secure_connect_start(&attempt, client, cr, &peer, wd_secure_password_fd, &pass[0]));
    close(pass[0]);
    end = wd_now_ns() + UINT64_C(5000000000);
    rc  = 0;
    while (rc >= 0 && rc != 1 && wd_now_ns() < end)
    {
        cp = wd_secure_connect_pollfd(attempt);
        WD_TEST_CHECK(poll(&cp, 1, rc == 2 ? 0 : 1) >= 0);
        rc = wd_secure_connect_step(attempt, cp.revents, wd_now_ns());
        admission_turn(&a);
    }
    WD_TEST_CHECK(rc < 0 && !wd_secure_connect_handle(attempt));
    wd_secure_connect_destroy(attempt);
    WD_TEST_CHECK(wd_security_session_current(cr) == ch && wd_security_session_current(r) == current);
    struct wd_security_pin incorrect_pin = *pin;
    incorrect_pin.bytes[0] ^= 1;
    WD_TEST_CHECK(!wd_security_trust_replace(root, endpoint, pin, &incorrect_pin));
    struct wd_security_runtime* untrusted = NULL;
    WD_TEST_CHECK(!wd_security_runtime_client_load(&untrusted, root, endpoint));
    struct wd_security_auth_metrics before, after;
    wd_security_auth_pool_get_metrics(wd_security_runtime_auth_pool(server), &before);
    WD_TEST_CHECK(!pipe(pass));
    WD_TEST_CHECK(write(pass[1], "password", 8) == 8);
    close(pass[1]);
    WD_TEST_CHECK(!wd_secure_connect_start(&attempt, untrusted, cr, &peer, wd_secure_password_fd, &pass[0]));
    close(pass[0]);
    end = wd_now_ns() + UINT64_C(5000000000);
    rc  = 0;
    while (rc >= 0 && rc != 1 && wd_now_ns() < end)
    {
        cp = wd_secure_connect_pollfd(attempt);
        WD_TEST_CHECK(poll(&cp, 1, rc == 2 ? 0 : 1) >= 0);
        rc = wd_secure_connect_step(attempt, cp.revents, wd_now_ns());
        admission_turn(&a);
    }
    WD_TEST_CHECK(rc < 0 && !wd_secure_connect_handle(attempt));
    wd_secure_connect_destroy(attempt);
    wd_security_runtime_destroy(untrusted);
    wd_security_auth_pool_get_metrics(wd_security_runtime_auth_pool(server), &after);
    WD_TEST_CHECK(before.submitted == after.submitted);
    WD_TEST_CHECK(wd_security_session_current(cr) == ch && wd_security_session_current(r) == current);
    int bad = dial(listener.tcp_port);
    WD_TEST_CHECK(send(bad, "not TLS", 7, 0) == 7);
    for (unsigned i = 0; i < 20; ++i)
        admission_turn(&a);
    WD_TEST_CHECK(wd_security_session_current(r) == current);
    for (size_t i = 0; i < WD_SECURITY_PENDING_CONNECTIONS; ++i)
        WD_TEST_CHECK(!a.slots[i].handle);
    close(bad);
    struct wd_secure_control_dispatch old_client, old_server;
    WD_TEST_CHECK(!wd_secure_control_dispatch_init(&old_client, cr, ch));
    WD_TEST_CHECK(!wd_secure_control_dispatch_init(&old_server, r, current));
    /* The loaded runtime retains its verified pin across reconnects. */
    WD_TEST_CHECK(!pipe(pass));
    WD_TEST_CHECK(write(pass[1], "password", 8) == 8);
    close(pass[1]);
    WD_TEST_CHECK(!wd_secure_connect_start(&attempt, client, cr, &peer, wd_secure_password_fd, &pass[0]));
    close(pass[0]);
    wd_secure_admission_clear(&a);
    struct wd_secure_server_loop loop;
    WD_TEST_CHECK(!wd_secure_server_loop_init(&loop, listener.listen_fd, server, r));
    struct loop_test lt   = {.pin = pin, .port = listener.tcp_port};
    short            wake = 0;
    int              wake_pipe[2];
    WD_TEST_CHECK(!pipe(wake_pipe));
    WD_TEST_CHECK(write(wake_pipe[1], "x", 1) == 1);
    WD_TEST_CHECK(wd_secure_connect_turn(attempt, wake_pipe[0], -1, 0, &wake) == 2 && (wake & POLLIN));
    char byte;
    WD_TEST_CHECK(read(wake_pipe[0], &byte, 1) == 1);
    WD_TEST_CHECK(!wd_secure_connect_handle(attempt));
    wd_secure_connect_destroy(attempt);
    WD_TEST_CHECK(wd_security_session_current(cr) == ch);
    WD_TEST_CHECK(wd_security_session_current(r) == current);
    WD_TEST_CHECK(!pipe(pass));
    WD_TEST_CHECK(write(pass[1], "password", 8) == 8);
    close(pass[1]);
    WD_TEST_CHECK(!wd_secure_connect_start(&attempt, client, cr, &peer, wd_secure_password_fd, &pass[0]));
    close(pass[0]);
    WD_TEST_CHECK(write(wake_pipe[1], "x", 1) == 1);
    WD_TEST_CHECK(!wd_secure_server_loop_turn(&loop, wake_pipe[0], 1, &wake, loop_generation, loop_receive, NULL, &lt));
    WD_TEST_CHECK(wake & POLLIN);
    WD_TEST_CHECK(read(wake_pipe[0], &byte, 1) == 1);
    WD_TEST_CHECK(!lt.generation && !lt.changes);
    WD_TEST_CHECK(!wd_secure_server_loop_turn(&loop, wake_pipe[0], 0, &wake, loop_generation, loop_receive, NULL, &lt));
    WD_TEST_CHECK(lt.generation == current && lt.changes == 1);
    end = wd_now_ns() + UINT64_C(5000000000);
    rc  = 0;
    while (rc != 1 && wd_now_ns() < end)
    {
        rc = wd_secure_connect_turn(attempt, wake_pipe[0], 1, rc, &wake);
        WD_TEST_CHECK(rc >= 0 && !wake);
        WD_TEST_CHECK(!wd_secure_server_loop_turn(&loop, wake_pipe[0], 1, &wake, loop_generation, loop_receive, NULL, &lt));
    }
    WD_TEST_CHECK(lt.generation == wd_security_session_current(r) && lt.generation > current && lt.changes == 2);
    close(wake_pipe[0]);
    close(wake_pipe[1]);
    WD_TEST_CHECK(rc == 1);
    wd_secure_connect_destroy(attempt);
    WD_TEST_CHECK(wd_security_session_current(cr) > ch && wd_security_session_current(r) > current);
    WD_TEST_CHECK(wd_secure_control_dispatch_pollfd(&old_client).fd == -1);
    WD_TEST_CHECK(wd_secure_control_dispatch_pollfd(&old_server).fd == -1);
    const struct wd_client_hello_payload old_hello = {.client_udp_port = 12345};
    struct wd_buffer*                    old_frame = dispatch_frame(WD_MSG_CLIENT_HELLO, &old_hello, sizeof(old_hello));
    WD_TEST_CHECK(wd_secure_control_dispatch_queue(&old_client, old_frame, wd_now_ns()) == -ESTALE);
    wd_buffer_release(old_frame);
    struct dispatch_test old = {current, WD_MSG_CLIENT_HELLO, &old_hello, sizeof(old_hello), 0, 0};
    WD_TEST_CHECK(wd_secure_control_dispatch_step(&old_server, wd_now_ns(), receive_control, &old) == -ESTALE);
    WD_TEST_CHECK(!old.received);
    wd_secure_admission_clear(&a);
    WD_TEST_CHECK(wd_security_session_current(r) > current);
    dispatch_control(cr, r, &loop, &lt);
    WD_TEST_CHECK(!wd_secure_server_loop_turn(&loop, -1, 0, &wake, loop_generation, loop_receive, NULL, &lt));
    WD_TEST_CHECK(!lt.generation && lt.changes == 3 && lt.received == 1);
    wd_secure_server_loop_clear(&loop);
    wd_security_session_registry_destroy(cr);
    wd_security_runtime_destroy(client);
    WD_TEST_CHECK(!unlinkat(root, trustfile, 0));
    wd_security_session_registry_destroy(r);
    wd_net_listener_close(&listener);
}

int main(void) {
    char temp[PATH_MAX];
    wd_test_security_temp(temp, sizeof(temp), "wd-runtime");
    int root = wd_security_storage_open_path(temp, 0);
    WD_TEST_CHECK(root >= 0);
    struct wd_security_runtime *server = NULL, *client = NULL;
    const char*                 endpoint = "192.0.2.1:5000";
    WD_TEST_CHECK(wd_security_runtime_server_load(&server, -1) == -EBADF && !server);
    WD_TEST_CHECK(wd_security_runtime_server_load(&server, root) == -ENOENT && !server);
    WD_TEST_CHECK(wd_security_runtime_client_load(&client, root, endpoint) == -ENOENT && !client);
    WD_TEST_CHECK(!wd_security_identity_init(root));
    WD_TEST_CHECK(wd_security_runtime_server_load(&server, root) == -ENOENT && !server);
    /* Known low-cost test verifier, not a production provisioning default. */
    const char verifier[] = "$argon2id$v=19$m=32,t=3,p=4$MDEyMzQ1Njc4OWFiY2RlZg$bZslpK/t+pHLC4TfFirzMeIMiyNjHAO/7JJGrU2I8uE";
    WD_TEST_CHECK(!wd_security_storage_write(root, "credentials.conf", verifier, sizeof(verifier) - 1, 0));
    EVP_PKEY*              key  = NULL;
    X509*                  cert = NULL;
    struct wd_security_pin pin;
    WD_TEST_CHECK(!wd_security_identity_load(root, &key, &cert));
    WD_TEST_CHECK(!wd_security_certificate_pin(cert, &pin));
    EVP_PKEY_free(key);
    X509_free(cert);
    WD_TEST_CHECK(!wd_security_trust_add(root, endpoint, &pin));
    WD_TEST_CHECK(wd_security_runtime_client_load(&client, root, "192.0.2.1:5001") == -ENOENT && !client);
    WD_TEST_CHECK(!wd_security_runtime_server_load(&server, root));
    WD_TEST_CHECK(!wd_security_runtime_client_load(&client, root, endpoint));
    WD_TEST_CHECK(wd_security_runtime_backend(server) && wd_security_runtime_backend(client));
    WD_TEST_CHECK(!wd_security_runtime_client_pin(server));
    WD_TEST_CHECK(!wd_security_runtime_server_profile(client) && !wd_security_runtime_auth_pool(client));
    WD_TEST_CHECK(!memcmp(wd_security_runtime_client_pin(client)->bytes, pin.bytes, sizeof(pin.bytes)));
    handshake(server, client);
    admission(server, root, &pin);
    struct wd_security_auth_pool* pool   = wd_security_runtime_auth_pool(server);
    uint64_t                      ticket = 0;
    WD_TEST_CHECK(pool && !wd_security_auth_pool_submit(pool, 1, 100, (const unsigned char*)"password", 8, &ticket));
    struct pollfd event = {.fd = wd_security_auth_pool_fd(pool), .events = POLLIN};
    WD_TEST_CHECK(poll(&event, 1, 5000) == 1);
    wd_security_auth_pool_drain(pool);
    enum wd_security_password_result result;
    WD_TEST_CHECK(wd_security_auth_pool_take(pool, ticket, &result) == 1 && result == WD_SECURITY_PASSWORD_MATCH);
    wd_security_runtime_destroy(client);
    client = NULL;
    wd_security_runtime_destroy(server);
    server = NULL;
    WD_TEST_CHECK(!fchmodat(root, "credentials.conf", 0644, 0));
    WD_TEST_CHECK(wd_security_runtime_server_load(&server, root) < 0 && !server);
    WD_TEST_CHECK(!unlinkat(root, "credentials.conf", 0));
    WD_TEST_CHECK(!unlinkat(root, "trust-192.0.2.1-5000.pin", 0));
    int identity = wd_security_storage_open_dir(root, "identity");
    WD_TEST_CHECK(identity >= 0);
    WD_TEST_CHECK(!unlinkat(identity, "server-key.pem", 0) && !unlinkat(identity, "server-cert.pem", 0));
    close(identity);
    WD_TEST_CHECK(!unlinkat(root, "identity", AT_REMOVEDIR));
    close(root);
    WD_TEST_CHECK(!rmdir(temp));
    return 0;
}
