#define _GNU_SOURCE
#include "waydisplay/wd_endpoint.h"
#include "test_temp.h"
#include "waydisplay/wd_config.h"
#include "waydisplay/wd_input.h"
#include "waydisplay/wd_time.h"
#include "wd_security_auxiliary.h"
#include "wd_security_control.h"
#include "wd_security_path.h"
#include "wd_security_path_control.h"
#include "wd_security_path_internal.h"
#include "wd_security_probe.h"
#include "wd_security_probe_internal.h"
#include "wd_security_session.h"
#include "wd_security_storage.h"
#ifdef WD_PERF_SECURE_UDP
#include "secure_udp.h"
#endif
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdatomic.h>
#include <string.h>
#include <unistd.h>
#include <zstd.h>

struct fixture {
    struct wd_security_backend*    backend;
    struct wd_security_auth_pool*  pool;
    struct wd_security_tls_server* profile;
    struct wd_security_pin         pin;
};
struct pair {
    struct wd_security_control *client, *server;
};
static void sockets(int fd[2]) {
    int listener = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    WD_TEST_CHECK(listener >= 0);
    struct wd_endpoint address = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    WD_TEST_CHECK(!bind(listener, (struct sockaddr*)&address, sizeof(address)) && !listen(listener, 1));
    socklen_t length = sizeof(address);
    WD_TEST_CHECK(!getsockname(listener, (struct sockaddr*)&address, &length));
    fd[0] = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    WD_TEST_CHECK(fd[0] >= 0);
    WD_TEST_CHECK(!connect(fd[0], (struct sockaddr*)&address, length));
    fd[1] = accept4(listener, NULL, NULL, SOCK_CLOEXEC);
    WD_TEST_CHECK(fd[1] >= 0);
    close(listener);
    int size = 4096;
    WD_TEST_CHECK(!setsockopt(fd[0], SOL_SOCKET, SO_SNDBUF, &size, sizeof(size)));
    WD_TEST_CHECK(!setsockopt(fd[1], SOL_SOCKET, SO_SNDBUF, &size, sizeof(size)));
}
static struct pair connect_pair(const struct fixture* f, const unsigned char* password, size_t n, const struct wd_security_pin* pin) {
    int fd[2];
    sockets(fd);
    struct pair p   = {0};
    uint64_t    now = wd_now_ns();
    WD_TEST_CHECK(!wd_security_control_connect(&p.client, fd[0], f->backend, pin, password, n, now));
    WD_TEST_CHECK(!wd_security_control_accept(&p.server, fd[1], f->backend, f->profile, f->pool, now));
    return p;
}
static void destroy_pair(struct pair p) {
    wd_security_control_destroy(p.client);
    wd_security_control_destroy(p.server);
}
static void wait_ready(const struct fixture* f, struct pair p) {
    struct pollfd fds[] = {{.fd = wd_security_control_fd(p.client), .events = wd_security_control_events(p.client)},
                           {.fd = wd_security_control_fd(p.server), .events = wd_security_control_events(p.server)},
                           {.fd = wd_security_auth_pool_fd(f->pool), .events = POLLIN}};
    WD_TEST_CHECK(poll(fds, 3, 100) >= 0);
    if (fds[2].revents & POLLIN)
        wd_security_auth_pool_drain(f->pool);
}
static int step(struct wd_security_control* c, struct wd_tcp_message* msg) {
    return wd_security_control_step(c, wd_now_ns(), msg);
}
static void ready(const struct fixture* f, struct pair p) {
    uint64_t end = wd_now_ns() + 5u * WD_NSEC_PER_SEC;
    while (wd_now_ns() < end)
    {
        struct wd_tcp_message m;
        int                   a = step(p.client, &m);
        WD_TEST_CHECK(a == 0 || a == 2);
        int b = step(p.server, &m);
        WD_TEST_CHECK(b == 0 || b == 2);
        if (wd_security_control_state(p.client) == WD_SECURITY_CONTROL_AUTH_READY &&
            wd_security_control_state(p.server) == WD_SECURITY_CONTROL_AUTH_READY)
            return;
        if (a == 0 && b == 0)
            wait_ready(f, p);
    }
    WD_TEST_CHECK(0);
}
static struct wd_buffer* frame(uint16_t type, size_t size) {
    WD_TEST_CHECK(size <= UINT32_MAX);
    struct wd_buffer* b = wd_buffer_alloc(WD_TCP_HEADER_WIRE_SIZE + size);
    WD_TEST_CHECK(b);
    unsigned char* bytes = wd_buffer_data(b);
    WD_TEST_CHECK(wd_tcp_frame_header_encode(bytes, type, (uint32_t)size));
    for (size_t i = 0; i < size; ++i)
        bytes[WD_TCP_HEADER_WIRE_SIZE + i] = (unsigned char)(i * 31u);
    if (type == WD_MSG_CLIENT_HELLO && size == sizeof(struct wd_client_hello_payload))
        bytes[WD_TCP_HEADER_WIRE_SIZE + offsetof(struct wd_client_hello_payload, tile_transport)] = WD_TILE_UDP;
    return b;
}
static void queue(struct wd_security_control* c, struct wd_buffer* b) {
    WD_TEST_CHECK(!wd_security_control_queue(c, b, wd_now_ns()));
}
static void deliver_many(const struct fixture* f, struct pair p, struct wd_security_control* sender, struct wd_security_control* receiver,
                         struct wd_buffer* expected, uint16_t type, int count) {
    uint64_t end = wd_now_ns() + 8u * WD_NSEC_PER_SEC;
    int      got = 0;
    while (wd_now_ns() < end)
    {
        struct wd_tcp_message m;
        int                   a = step(sender, &m);
        WD_TEST_CHECK(a == 0 || a == 2);
        int b = step(receiver, &m);
        WD_TEST_CHECK(b >= 0);
        if (b == 1)
        {
            WD_TEST_CHECK(got < count && m.message_type == type && m.payload_size == wd_buffer_size(expected) - WD_TCP_HEADER_WIRE_SIZE);
            WD_TEST_CHECK(!memcmp(m.payload, wd_buffer_const_data(expected) + WD_TCP_HEADER_WIRE_SIZE, m.payload_size));
            wd_tcp_message_release(&m);
            ++got;
        }
        if (got == count && !wd_security_control_queued(sender) && !wd_security_control_pending_ciphertext(sender))
            return;
        if (a == 0 && b == 0)
            wait_ready(f, p);
    }
    WD_TEST_CHECK(0);
}
static void deliver(const struct fixture* f, struct pair p, struct wd_security_control* sender, struct wd_security_control* receiver,
                    struct wd_buffer* expected, uint16_t type) {
    deliver_many(f, p, sender, receiver, expected, type, 1);
}
struct paths {
    int                      client_fd, main_fd, mtu_fd;
    struct wd_security_path *client, *server, *client_mtu, *server_mtu;
};
static int udp_socket(int df, struct wd_endpoint* address) {
    int fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    WD_TEST_CHECK(fd >= 0);
    *address = (struct wd_endpoint){.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    WD_TEST_CHECK(!bind(fd, (struct sockaddr*)address, sizeof(*address)));
    socklen_t len = sizeof(*address);
    WD_TEST_CHECK(!getsockname(fd, (struct sockaddr*)address, &len));
    int mode = df ? IP_PMTUDISC_DO : IP_PMTUDISC_DONT;
    WD_TEST_CHECK(!setsockopt(fd, IPPROTO_IP, IP_MTU_DISCOVER, &mode, sizeof(mode)));
    return fd;
}
static struct paths path_sockets(struct wd_buffer* hello) {
    struct wd_endpoint addr;
    struct paths       u = {0};
    u.client_fd          = udp_socket(0, &addr);
    struct wd_client_hello_payload h;
    memcpy(&h, wd_buffer_const_data(hello) + WD_TCP_HEADER_WIRE_SIZE, sizeof(h));
    h.client_udp_port = ntohs(addr.sin_port);
    memcpy(wd_buffer_data(hello) + WD_TCP_HEADER_WIRE_SIZE, &h, sizeof(h));
    u.main_fd = udp_socket(0, &addr);
    u.mtu_fd  = udp_socket(1, &addr);
    return u;
}
static struct wd_buffer* tile_config_frame(const struct paths* paths, uint16_t payload, uint64_t epoch) {
    struct wd_endpoint address;
    socklen_t          len = sizeof(address);
    WD_TEST_CHECK(!getsockname(paths->main_fd, (struct sockaddr*)&address, &len));
    const struct wd_server_config_payload cfg = {.session_id         = 1,
                                                 .connection_token   = 7,
                                                 .config_epoch       = epoch,
                                                 .content_epoch      = epoch,
                                                 .server_udp_port    = ntohs(address.sin_port),
                                                 .width              = 800,
                                                 .height             = 608,
                                                 .tile_width         = 16,
                                                 .tile_height        = 16,
                                                 .tiles_x            = 50,
                                                 .tiles_y            = 38,
                                                 .total_tiles        = 1900,
                                                 .pixel_format       = WD_PIXEL_FORMAT_XRGB8888,
                                                 .compression_mode   = WD_COMPRESSION_ZSTD,
                                                 .zstd_level         = 1,
                                                 .udp_payload_target = payload};
    struct wd_buffer*                     b   = frame(WD_MSG_SERVER_CONFIG, sizeof(cfg));
    memcpy(wd_buffer_data(b) + WD_TCP_HEADER_WIRE_SIZE, &cfg, sizeof(cfg));
    return b;
}
static void ack_config(const struct fixture* f, struct pair p, uint64_t epoch) {
    const struct wd_config_applied_payload ack = {.session_id = 1, .connection_token = 7, .config_epoch = epoch};
    struct wd_buffer*                      b   = frame(WD_MSG_CONFIG_APPLIED, sizeof(ack));
    memcpy(wd_buffer_data(b) + WD_TCP_HEADER_WIRE_SIZE, &ack, sizeof(ack));
    queue(p.client, b);
    deliver(f, p, p.client, p.server, b, WD_MSG_CONFIG_APPLIED);
    wd_buffer_release(b);
}
static void path_cleanup(struct paths u) {
    wd_security_path_destroy(u.client);
    wd_security_path_destroy(u.server);
    wd_security_path_destroy(u.client_mtu);
    wd_security_path_destroy(u.server_mtu);
    close(u.client_fd);
    close(u.main_fd);
    close(u.mtu_fd);
}
static void path_control_progress(const struct fixture* f, struct pair p) {
    const uint64_t end = wd_now_ns() + 2u * WD_NSEC_PER_SEC;
    while (wd_now_ns() < end)
    {
        struct wd_tcp_message m;
        int                   a = step(p.server, &m), b = step(p.client, &m);
        WD_TEST_CHECK((a == 0 || a == 2) && (b == 0 || b == 2));
        if (!a && !b && !wd_security_control_queued(p.server) && !wd_security_control_pending_ciphertext(p.server))
            return;
        if (!a && !b)
            wait_ready(f, p);
    }
    WD_TEST_CHECK(0);
}
static void udp_transfer(struct wd_security_path* sender, int receiver, const void* wire, size_t size, void* received,
                         struct wd_endpoint* source) {
    int                fd;
    struct wd_endpoint peer;
    WD_TEST_CHECK(!wd_security_path_peer(sender, &fd, &peer));
    WD_TEST_CHECK(sendto(fd, wire, size, 0, (struct sockaddr*)&peer, sizeof(peer)) == (ssize_t)size);
    struct pollfd pollfd = {.fd = receiver, .events = POLLIN};
    WD_TEST_CHECK(poll(&pollfd, 1, 1000) == 1);
    socklen_t len = sizeof(*source);
    WD_TEST_CHECK(recvfrom(receiver, received, size, 0, (struct sockaddr*)source, &len) == (ssize_t)size);
    WD_TEST_CHECK(wd_endpoint_valid(source, len));
}
static uint64_t path_handshake(const struct fixture* f, struct pair p, struct paths* u, enum wd_security_udp_domain domain, int negative) {
    struct wd_security_path**        server    = domain == WD_SECURITY_UDP_DOMAIN_MAIN ? &u->server : &u->server_mtu;
    struct wd_security_path**        client    = domain == WD_SECURITY_UDP_DOMAIN_MAIN ? &u->client : &u->client_mtu;
    int                              server_fd = domain == WD_SECURITY_UDP_DOMAIN_MAIN ? u->main_fd : u->mtu_fd;
    const enum wd_security_udp_class bulk      = domain == WD_SECURITY_UDP_DOMAIN_MAIN ? WD_SECURITY_UDP_THROUGHPUT : WD_SECURITY_UDP_MTU;
    uint64_t                         now       = wd_now_ns();
    WD_TEST_CHECK(wd_security_path_create(client, p.client, domain, u->client_fd, now) == -EAGAIN);
    if (domain == WD_SECURITY_UDP_DOMAIN_MTU)
        WD_TEST_CHECK(wd_security_path_create(server, p.server, domain, u->main_fd, now) == -EINVAL);
    WD_TEST_CHECK(!wd_security_path_create(server, p.server, domain, server_fd, now));
    uint8_t wire[48], received[48], reply[48], old_reply[48], body[100] = {0}, bulk_wire[132];
    size_t  n = 99;
    WD_TEST_CHECK(wd_security_path_challenge(*server, wire, sizeof(wire), &n, now / WD_NSEC_PER_MSEC) == -EAGAIN && !n);
    WD_TEST_CHECK(wd_security_path_seal_bulk(*server, bulk, body, sizeof(body), NULL, 0, bulk_wire, sizeof(bulk_wire), &n,
                                             now / WD_NSEC_PER_MSEC) == -EACCES &&
                  !n);
    WD_TEST_CHECK(wd_security_control_mark_active(p.server, now) == -EACCES);
    path_control_progress(f, p);
    /* Allow actual TCP delivery; control messages are not application events. */
    uint64_t end = wd_now_ns() + 2u * WD_NSEC_PER_SEC;
    int      rc;
    do
    {
        rc = wd_security_path_create(client, p.client, domain, u->client_fd, wd_now_ns());
        if (rc == -EAGAIN)
        {
            wait_ready(f, p);
            path_control_progress(f, p);
        }
    } while (rc == -EAGAIN && wd_now_ns() < end);
    WD_TEST_CHECK(!rc);
    now = wd_now_ns() / WD_NSEC_PER_MSEC;
    WD_TEST_CHECK(!wd_security_path_challenge(*server, wire, sizeof(wire), &n, now) && n == sizeof(wire));
    struct wd_endpoint source;
    udp_transfer(*server, u->client_fd, wire, n, received, &source);
    if (negative)
    {
        struct wd_endpoint wrong = source;
        wrong.sin_port ^= htons(1u);
        WD_TEST_CHECK(wd_security_path_receive(*client, u->client_fd, &wrong, received, n, reply, sizeof(reply), &n, now) == -EACCES && !n);
        WD_TEST_CHECK(wd_security_path_receive(*client, u->main_fd, &source, received, sizeof(received), reply, sizeof(reply), &n, now) ==
                      -EACCES);
        received[47] ^= 1;
        WD_TEST_CHECK(wd_security_path_receive(*client, u->client_fd, &source, received, sizeof(received), reply, sizeof(reply), &n, now) ==
                      -EBADMSG);
        received[47] ^= 1;
        struct wd_security_path_metrics metrics;
        wd_security_path_get_metrics(*client, &metrics);
        WD_TEST_CHECK(metrics.endpoint_drops == 2 && metrics.rx.total.bad_tags == 1 && !metrics.rx.total.packets);
    }
    WD_TEST_CHECK(!wd_security_path_receive(*client, u->client_fd, &source, received, sizeof(received), reply, sizeof(reply), &n, now) &&
                  n == sizeof(reply));
    if (negative)
    {
        memcpy(old_reply, reply, sizeof(reply));
        WD_TEST_CHECK(wd_security_path_receive(*client, u->client_fd, &source, received, sizeof(received), reply, sizeof(reply), &n, now) ==
                      -EALREADY);
        WD_TEST_CHECK(wd_security_path_challenge(*server, wire, sizeof(wire), &n, now) == -EAGAIN);
        wd_sleep_ms(WD_SECURITY_PATH_RETRY_MS);
        now = wd_now_ns() / WD_NSEC_PER_MSEC;
        WD_TEST_CHECK(!wd_security_path_challenge(*server, wire, sizeof(wire), &n, now));
        udp_transfer(*server, u->client_fd, wire, n, received, &source);
        WD_TEST_CHECK(!wd_security_path_receive(*client, u->client_fd, &source, received, sizeof(received), reply, sizeof(reply), &n, now));
        udp_transfer(*client, server_fd, old_reply, sizeof(old_reply), received, &source);
        WD_TEST_CHECK(wd_security_path_receive(*server, server_fd, &source, received, sizeof(received), NULL, 0, &n, now) == -EACCES);
    }
    udp_transfer(*client, server_fd, reply, sizeof(reply), received, &source);
    struct wd_endpoint wrong = source;
    wrong.sin_addr.s_addr    = htonl(0x7f000002u);
    WD_TEST_CHECK(wd_security_path_receive(*server, server_fd, &wrong, received, sizeof(received), NULL, 0, &n, now) == -EACCES);
    WD_TEST_CHECK(wd_security_path_receive(*server, u->client_fd, &source, received, sizeof(received), NULL, 0, &n, now) == -EACCES);
    WD_TEST_CHECK(!wd_security_path_receive(*server, server_fd, &source, received, sizeof(received), NULL, 0, &n, now) && !n);
    WD_TEST_CHECK(!wd_security_path_ready(*server) && !wd_security_path_ready(*client));
    WD_TEST_CHECK(wd_security_path_receive(*server, server_fd, &source, received, sizeof(received), NULL, 0, &n, now) == -EACCES);
    WD_TEST_CHECK(wd_security_path_seal_bulk(*server, bulk, body, sizeof(body), NULL, 0, bulk_wire, sizeof(bulk_wire), &n, now) == -EACCES);
    WD_TEST_CHECK(!wd_security_path_confirm(*server, wd_now_ns()));
    path_control_progress(f, p);
    while (!wd_security_path_ready(*client) && wd_now_ns() < end)
    {
        wait_ready(f, p);
        path_control_progress(f, p);
    }
    WD_TEST_CHECK(wd_security_path_ready(*server) && wd_security_path_ready(*client));
    /* A validated path is not sufficient to authorize an unsolicited probe. */
    WD_TEST_CHECK(wd_security_path_seal_bulk(*server, bulk, body, sizeof(body), NULL, 0, bulk_wire, sizeof(bulk_wire), &n, now) == -EACCES);
    WD_TEST_CHECK(wd_security_probe_begin(*server, wd_now_ns()) == -EACCES);
    return now;
}
static uint64_t mtu_timeout(const struct fixture* f, struct pair p, struct paths* u) {
    uint64_t start = wd_now_ns();
    WD_TEST_CHECK(!wd_security_path_create(&u->server_mtu, p.server, WD_SECURITY_UDP_DOMAIN_MTU, u->mtu_fd, start));
    path_control_progress(f, p);
    int      rc;
    uint64_t end = wd_now_ns() + 2u * WD_NSEC_PER_SEC;
    do
    {
        rc = wd_security_path_create(&u->client_mtu, p.client, WD_SECURITY_UDP_DOMAIN_MTU, u->client_fd, wd_now_ns());
        if (rc == -EAGAIN)
        {
            wait_ready(f, p);
            path_control_progress(f, p);
        }
    } while (rc == -EAGAIN && wd_now_ns() < end);
    WD_TEST_CHECK(!rc);
    uint64_t now = wd_now_ns() / WD_NSEC_PER_MSEC;
    uint8_t  wire[48];
    size_t   n;
    for (unsigned int i = 0; i < WD_SECURITY_PATH_MAX_ATTEMPTS; ++i)
    {
        WD_TEST_CHECK(!wd_security_path_challenge(u->server_mtu, wire, sizeof(wire), &n, now));
        wd_sleep_ms(WD_SECURITY_PATH_RETRY_MS);
        now = wd_now_ns() / WD_NSEC_PER_MSEC;
    }
    WD_TEST_CHECK(wd_security_path_challenge(u->server_mtu, wire, sizeof(wire), &n, now) == -EAGAIN);
    const uint64_t deadline = wd_security_path_deadline(u->server_mtu);
    WD_TEST_CHECK(wd_security_path_challenge(u->server_mtu, wire, sizeof(wire), &n, deadline) == -ETIMEDOUT && !n);
    WD_TEST_CHECK(wd_security_path_confirm(u->server_mtu, deadline * WD_NSEC_PER_MSEC) == -EACCES);
    WD_TEST_CHECK(!wd_security_path_ready(u->server_mtu) && !wd_security_path_ready(u->client_mtu));
    WD_TEST_CHECK(wd_security_path_ready(u->server) && wd_security_path_ready(u->client));
    WD_TEST_CHECK(wd_security_control_mark_active(p.server, start) == -EACCES);
    const uint64_t client_deadline = wd_security_path_deadline(u->client_mtu);
    return (deadline > client_deadline ? deadline : client_deadline) * WD_NSEC_PER_MSEC;
}
static struct wd_buffer* probe_frame(uint16_t type, const void* payload, size_t size) {
    struct wd_buffer* b = frame(type, size);
    memcpy(wd_buffer_data(b) + WD_TCP_HEADER_WIRE_SIZE, payload, size);
    return b;
}
static void probe_wait(struct wd_security_path* path) {
    const uint64_t deadline = wd_security_probe_deadline_ns(path);
    WD_TEST_CHECK(deadline);
    while (wd_now_ns() < deadline)
        wd_sleep_ms(1);
}
static unsigned int encrypted_probes(const struct fixture* f, struct pair p, struct paths* paths) {
    WD_TEST_CHECK(wd_security_probe_mtu_payload(1500) == 1396u);
    WD_TEST_CHECK(wd_security_probe_mtu_payload(65535) == 65431u);
    WD_TEST_CHECK(wd_security_probe_mtu_payload(UINT32_MAX) == 65431u);
    WD_TEST_CHECK(wd_security_probe_mtu_payload(104) == 0);
    WD_TEST_CHECK(wd_security_probe_mtu_payload(105) == 1);
    uint64_t sent_mask = 0;
    for (uint16_t i = 0; i < wd_security_probe_mtu_count(); ++i)
        if (wd_security_probe_mtu_candidate(i) == 1396u)
            sent_mask |= UINT64_C(1) << i;
    WD_TEST_CHECK(sent_mask && wd_security_probe_clamp_mtu(sent_mask, UINT16_MAX) == 1396u);
    WD_TEST_CHECK(wd_security_probe_clamp_mtu(sent_mask, 1395) == 0u && wd_security_probe_clamp_mtu(0, UINT16_MAX) == 0u);
    struct wd_throughput_probe_result_payload inflated = {.bytes_received = UINT64_MAX, .packets_received = UINT32_MAX};
    wd_security_probe_clamp_throughput(1396, 3, &inflated);
    const uint64_t protected_size = 1396u + WD_UDP_TILE_HEADER_MIN_SIZE + WD_SECURITY_UDP_OVERHEAD_BYTES;
    WD_TEST_CHECK(inflated.packets_received == 3 && inflated.bytes_received == 3u * protected_size);
    inflated.bytes_received = protected_size + 1u;
    wd_security_probe_clamp_throughput(1396, 3, &inflated);
    WD_TEST_CHECK(inflated.packets_received == 1 && inflated.bytes_received == protected_size);
    WD_TEST_CHECK(wd_security_probe_selected_payload(p.server) == WD_NET_MTU_PROBE_PAYLOAD_FLOOR - WD_SECURITY_UDP_OVERHEAD_BYTES);
    const struct wd_mtu_probe_start_payload  mtu   = {.session_id = 1, .connection_token = 7, .probe_count = wd_security_probe_mtu_count()};
    struct wd_buffer*                        start = probe_frame(WD_MSG_MTU_PROBE_START, &mtu, sizeof(mtu));
    const struct wd_mtu_probe_result_payload unsolicited = {.session_id = 1, .connection_token = 7, .max_udp_payload_received = UINT16_MAX};
    struct wd_buffer*                        bad         = probe_frame(WD_MSG_MTU_PROBE_RESULT, &unsolicited, sizeof(unsolicited));
    WD_TEST_CHECK(wd_security_control_queue(p.client, bad, wd_now_ns()) == -EPROTO);
    wd_buffer_release(bad);
    queue(p.server, start);
    deliver(f, p, p.server, p.client, start, WD_MSG_MTU_PROBE_START);
    WD_TEST_CHECK(wd_security_control_queue(p.server, start, wd_now_ns()) == -EPROTO);
    wd_buffer_release(start);
    WD_TEST_CHECK(wd_security_control_mark_active(p.server, wd_now_ns()) == -EACCES);
    WD_TEST_CHECK(!wd_security_probe_begin(paths->server_mtu, wd_now_ns()));
    WD_TEST_CHECK(wd_security_probe_begin(paths->server_mtu, wd_now_ns()) == -EACCES);
    uint8_t                         wire[WD_SECURITY_UDP_DATAGRAM_WIRE_MAX], received[sizeof(wire)];
    struct wd_security_probe_ticket ticket = {0};
    size_t                          n;
    struct wd_buffer*               report = NULL;
    struct wd_endpoint              source;
    WD_TEST_CHECK(wd_security_probe_report(paths->client_mtu, wd_now_ns(), &report) == -EAGAIN && !report);
    /* Inject an authenticated but semantically invalid probe independently
     * of the public sealer, as a hostile authenticated peer could do. */
    uint8_t                           malformed[WD_UDP_TILE_HEADER_MIN_SIZE + 16u] = {0};
    struct wd_udp_tile_packet_decoded mh                                           = {.session_id        = 1,
                                                                                      .connection_token  = 8,
                                                                                      .content_epoch     = 1,
                                                                                      .flags             = WD_UDP_TILE_FLAG_COMPRESSED,
                                                                                      .tile_size         = WD_TILE_64x64,
                                                                                      .tile_id           = WD_UDP_TILE_ID_MTU_PROBE,
                                                                                      .tile_pkt_count    = (uint8_t)mtu.probe_count,
                                                                                      .payload_size      = 16,
                                                                                      .tile_payload_size = 16,
                                                                                      .tile_generation   = 1};
    WD_TEST_CHECK(wd_udp_tile_packet_encode_header(malformed, sizeof(malformed), &mh));
    WD_TEST_CHECK(!wd_security_path_probe_seal(paths->server_mtu, malformed, sizeof(malformed), wire, sizeof(wire), &n,
                                               wd_now_ns() / WD_NSEC_PER_MSEC));
    udp_transfer(paths->server_mtu, paths->client_fd, wire, n, received, &source);
    WD_TEST_CHECK(wd_security_probe_receive(paths->client_mtu, paths->client_fd, &source, received, n, wd_now_ns()) == -EPROTO);
    memcpy(received, wire, n);
    WD_TEST_CHECK(wd_security_probe_receive(paths->client_mtu, paths->client_fd, &source, received, n, wd_now_ns()) == -EALREADY);
    for (uint16_t i = 0; i < mtu.probe_count; ++i)
    {
        WD_TEST_CHECK(!wd_security_probe_seal(paths->server_mtu, WD_TILE_64x64, 1, wire, sizeof(wire), &n, &ticket, wd_now_ns()));
        const uint16_t payload = wd_security_probe_mtu_candidate(i);
        WD_TEST_CHECK(n == (size_t)payload + WD_UDP_TILE_HEADER_MAX_SIZE + WD_SECURITY_UDP_OVERHEAD_BYTES);
        struct wd_security_udp_packet packet;
        WD_TEST_CHECK(!wd_security_udp_peek(wire, n, &packet) && packet.packet_class == WD_SECURITY_UDP_MTU &&
                      packet.number == (uint64_t)i + 2u);
        if (payload == 1396u || payload == wd_security_probe_mtu_payload(9000u))
        {
            udp_transfer(paths->server_mtu, paths->client_fd, wire, n, received, &source);
            if (payload == 1396u)
            {
                WD_TEST_CHECK(n + WD_IPV4_HEADER_BYTES + WD_UDP_HEADER_BYTES == 1500u);
                struct wd_endpoint wrong = source;
                wrong.sin_port ^= htons(1u);
                WD_TEST_CHECK(wd_security_probe_receive(paths->client_mtu, paths->client_fd, &wrong, received, n, wd_now_ns()) == -EACCES);
                WD_TEST_CHECK(wd_security_probe_receive(paths->client_mtu, paths->main_fd, &source, received, n, wd_now_ns()) == -EACCES);
                received[n - 1u] ^= 1u;
                WD_TEST_CHECK(wd_security_probe_receive(paths->client_mtu, paths->client_fd, &source, received, n, wd_now_ns()) ==
                              -EBADMSG);
                memcpy(received, wire, n);
                WD_TEST_CHECK(!wd_security_probe_receive(paths->client_mtu, paths->client_fd, &source, received, n, wd_now_ns()));
                memcpy(received, wire, n);
                WD_TEST_CHECK(wd_security_probe_receive(paths->client_mtu, paths->client_fd, &source, received, n, wd_now_ns()) ==
                              -EALREADY);
            }
            /* The jumbo send succeeded but is deliberately lost at the receiver. */
            WD_TEST_CHECK(!wd_security_probe_complete(&ticket, (ssize_t)n));
        }
        else
        {
            WD_TEST_CHECK(!wd_security_probe_complete(&ticket, -EMSGSIZE));
        }
        WD_TEST_CHECK(wd_security_probe_complete(&ticket, (ssize_t)n) == -EINVAL);
    }
    WD_TEST_CHECK(wd_security_probe_seal(paths->server_mtu, WD_TILE_64x64, 1, wire, sizeof(wire), &n, &ticket, wd_now_ns()) == -ENODATA);
    WD_TEST_CHECK(!wd_security_probe_finish(paths->server_mtu));
    probe_wait(paths->client_mtu);
    WD_TEST_CHECK(!wd_security_probe_report(paths->client_mtu, wd_now_ns(), &report));
    queue(p.client, report);
    deliver(f, p, p.client, p.server, report, WD_MSG_MTU_PROBE_RESULT);
    WD_TEST_CHECK(wd_security_control_queue(p.client, report, wd_now_ns()) == -EPROTO);
    wd_buffer_release(report);
    report = NULL;
    WD_TEST_CHECK(wd_security_probe_selected_payload(p.server) == 1396u && wd_security_probe_selected_payload(p.client) == 1396u);
    struct wd_security_probe_timing timing;
    wd_security_probe_mtu_timing(p.client, &timing);
    WD_TEST_CHECK(timing.samples == 1 && timing.variance_ns2 == 0.0 && timing.mean_ns >= 0.0);
    wd_security_probe_mtu_timing(p.server, &timing);
    WD_TEST_CHECK(timing.samples == 0);
    WD_TEST_CHECK(!wd_security_path_ready(paths->server_mtu) && !wd_security_path_ready(paths->client_mtu));
    wd_security_path_destroy(paths->server_mtu);
    paths->server_mtu = NULL;
    wd_security_path_destroy(paths->client_mtu);
    paths->client_mtu                                         = NULL;
    const struct wd_throughput_probe_start_payload throughput = {.session_id       = 1,
                                                                 .connection_token = 7,
                                                                 .probe_count      = UINT8_MAX,
                                                                 .payload_size     = 1396,
                                                                 .duration_ms      = WD_THROUGHPUT_PROBE_DURATION_MS};
    struct wd_throughput_probe_start_payload       oversized  = throughput;
    oversized.payload_size++;
    bad = probe_frame(WD_MSG_THROUGHPUT_PROBE_START, &oversized, sizeof(oversized));
    WD_TEST_CHECK(wd_security_control_queue(p.server, bad, wd_now_ns()) == -EPROTO);
    wd_buffer_release(bad);
    start = probe_frame(WD_MSG_THROUGHPUT_PROBE_START, &throughput, sizeof(throughput));
    queue(p.server, start);
    deliver(f, p, p.server, p.client, start, WD_MSG_THROUGHPUT_PROBE_START);
    wd_buffer_release(start);
    WD_TEST_CHECK(!wd_security_probe_begin(paths->server, wd_now_ns()));
    /* Repeating legacy fragment IDs must not collapse distinct crypto numbers. */
    const unsigned int attempts       = UINT8_MAX + 6u;
    unsigned int       received_count = 0;
    size_t             packet_size    = 0;
    for (unsigned int i = 0; i < attempts; ++i)
    {
        WD_TEST_CHECK(!wd_security_probe_seal(paths->server, WD_TILE_64x64, 1, wire, sizeof(wire), &n, &ticket, wd_now_ns()));
        packet_size = n;
        WD_TEST_CHECK(n == 1396u + WD_UDP_TILE_HEADER_MIN_SIZE + WD_SECURITY_UDP_OVERHEAD_BYTES);
        struct wd_security_udp_packet packet;
        WD_TEST_CHECK(!wd_security_udp_peek(wire, n, &packet) && packet.number == 2u + i &&
                      packet.packet_class == WD_SECURITY_UDP_THROUGHPUT);
        if (i == 1u)
        {
            WD_TEST_CHECK(!wd_security_probe_complete(&ticket, -ECANCELED));
            continue;
        }
        udp_transfer(paths->server, paths->client_fd, wire, n, received, &source);
        if (i + 1u < attempts)
            WD_TEST_CHECK(!wd_security_probe_complete(&ticket, (ssize_t)n));
        if (i == 2u)
            continue; /* simulated packet loss */
        WD_TEST_CHECK(!wd_security_probe_receive(paths->client, paths->client_fd, &source, received, n, wd_now_ns()));
        ++received_count;
        if (i == 0u)
        {
            memcpy(received, wire, n);
            WD_TEST_CHECK(wd_security_probe_receive(paths->client, paths->client_fd, &source, received, n, wd_now_ns()) == -EALREADY);
        }
    }
    struct wd_security_probe_ticket extra = {0};
    WD_TEST_CHECK(wd_security_probe_seal(paths->server, WD_TILE_64x64, 1, wire, sizeof(wire), &n, &extra,
                                         wd_security_probe_deadline_ns(paths->server)) == -ETIMEDOUT);
    probe_wait(paths->client);
    WD_TEST_CHECK(!wd_security_probe_report(paths->client, wd_now_ns(), &report));
    struct wd_throughput_probe_result_payload r;
    memcpy(&r, wd_buffer_const_data(report) + WD_TCP_HEADER_WIRE_SIZE, sizeof(r));
    WD_TEST_CHECK(r.packets_received == received_count && r.bytes_received == (uint64_t)received_count * packet_size);
    /* Receiver-side validation rejects wrong tokens, independent of queue validation. */
    struct wd_throughput_probe_result_payload invalid = r;
    invalid.connection_token++;
    WD_TEST_CHECK(wd_security_probe_control_check(p.server, WD_MSG_THROUGHPUT_PROBE_RESULT, &invalid, wd_now_ns(), 0) == -EPROTO);
    queue(p.client, report);
    /* Let the valid report reach the server before the final send completion.
     * It must be retained without dispatching or closing the control stream. */
    uint64_t end      = wd_now_ns() + WD_NSEC_PER_SEC;
    int      deferred = 0;
    while (wd_now_ns() < end)
    {
        struct wd_tcp_message message;
        int                   a = step(p.client, &message);
        WD_TEST_CHECK(a == 0 || a == 2);
        int b = step(p.server, &message);
        WD_TEST_CHECK(b == 0 || b == 2);
        const struct wd_security_probe_round* round = wd_security_control_probe_round_const(p.server, WD_SECURITY_UDP_DOMAIN_MAIN);
        if (round->stopping && !round->finished && round->outstanding == 1)
        {
            deferred = 1;
            break;
        }
        if (!a && !b)
            wait_ready(f, p);
    }
    WD_TEST_CHECK(deferred && wd_security_control_mark_active(p.server, wd_now_ns()) == -EACCES);
    WD_TEST_CHECK(wd_security_probe_finish(paths->server) == -EAGAIN);
    WD_TEST_CHECK(wd_security_probe_seal(paths->server, WD_TILE_64x64, 1, wire, sizeof(wire), &n, &extra, wd_now_ns()) == -EACCES);
    WD_TEST_CHECK(!wd_security_probe_complete(&ticket, (ssize_t)packet_size));
    WD_TEST_CHECK(!wd_security_probe_finish(paths->server));
    deliver(f, p, p.client, p.server, report, WD_MSG_THROUGHPUT_PROBE_RESULT);
    WD_TEST_CHECK(wd_security_probe_control_check(p.server, WD_MSG_THROUGHPUT_PROBE_RESULT, &r, wd_now_ns(), 0) == -EPROTO);
    WD_TEST_CHECK(wd_security_control_queue(p.client, report, wd_now_ns()) == -EPROTO);
    wd_buffer_release(report);
    const uint64_t expected_rate = r.bytes_received * 1000u / WD_THROUGHPUT_PROBE_DURATION_MS * WD_UDP_THROUGHPUT_SAFETY_PERCENT / 100u;
    WD_TEST_CHECK(wd_security_probe_selected_rate(p.server) == expected_rate);
    struct wd_security_probe_metrics tx_metrics, rx_metrics;
    wd_security_probe_get_metrics(p.server, WD_SECURITY_UDP_DOMAIN_MAIN, &tx_metrics);
    wd_security_probe_get_metrics(p.client, WD_SECURITY_UDP_DOMAIN_MAIN, &rx_metrics);
    WD_TEST_CHECK(tx_metrics.finished && rx_metrics.finished && !tx_metrics.outstanding);
    WD_TEST_CHECK(tx_metrics.packets == attempts - 1u && tx_metrics.wire_bytes == tx_metrics.packets * packet_size);
    WD_TEST_CHECK(rx_metrics.packets == received_count && rx_metrics.selected_rate == expected_rate &&
                  tx_metrics.selected_rate == expected_rate);
    WD_TEST_CHECK(tx_metrics.duration_ns > 0 && rx_metrics.duration_ns > 0);
    return attempts;
}
static void valid(const struct fixture* f) {
    const unsigned char password[] = "password";
    struct pair         p          = connect_pair(f, password, sizeof(password) - 1u, &f->pin);
    struct wd_buffer*   hello      = frame(WD_MSG_CLIENT_HELLO, sizeof(struct wd_client_hello_payload));
    struct paths        paths      = path_sockets(hello);
    unsigned char       sid[WD_SECURITY_SID_BYTES], peer_sid[WD_SECURITY_SID_BYTES];
    WD_TEST_CHECK(wd_security_control_queue(p.client, hello, wd_now_ns()) == -EACCES);
    WD_TEST_CHECK(wd_security_control_admit(p.server, wd_now_ns()) == -EACCES);
    WD_TEST_CHECK(wd_security_control_sid(p.server, sid) == -EACCES);
    ready(f, p);
    WD_TEST_CHECK(!wd_security_control_sid(p.client, sid) && !wd_security_control_sid(p.server, peer_sid));
    WD_TEST_CHECK(!memcmp(sid, peer_sid, sizeof(sid)));
    WD_TEST_CHECK(!wd_security_control_keys(p.server) && !wd_security_control_keys(p.client));
    WD_TEST_CHECK(wd_security_control_queue(p.client, hello, wd_now_ns()) == -EACCES);
    WD_TEST_CHECK(!wd_security_control_admit(p.client, wd_now_ns()));
    struct wd_buffer* config = tile_config_frame(&paths, 1396, 1);
    WD_TEST_CHECK(wd_security_control_queue(p.server, config, wd_now_ns()) == -EACCES);
    queue(p.client, hello);
    /* Server has authenticated but not committed admission; even pipelined
     * encrypted hello must stay behind the application boundary. */
    for (unsigned int i = 0; i < 10; ++i)
    {
        struct wd_tcp_message m;
        int                   a = step(p.client, &m);
        WD_TEST_CHECK(a == 0 || a == 2);
        int b = step(p.server, &m);
        WD_TEST_CHECK(b == 0 || b == 2);
    }
    WD_TEST_CHECK(wd_security_control_state(p.server) == WD_SECURITY_CONTROL_AUTH_READY);
    WD_TEST_CHECK(!wd_security_control_admit(p.server, wd_now_ns()));
    struct wd_security_keys* sk = wd_security_control_keys(p.server);
    WD_TEST_CHECK(sk && wd_security_control_keys(p.client));
    WD_TEST_CHECK(wd_security_control_mark_active(p.server, wd_now_ns()) == -EACCES);
    WD_TEST_CHECK(wd_security_control_queue(p.server, config, wd_now_ns()) == -EPROTO);
    deliver(f, p, p.client, p.server, hello, WD_MSG_CLIENT_HELLO);
    WD_TEST_CHECK(wd_security_control_queue(p.client, hello, wd_now_ns()) == -EPROTO);
    struct wd_buffer* other = tile_config_frame(&paths, WD_TCP_TILE_PAYLOAD_MAX, 1);
    wd_buffer_data(other)[WD_TCP_HEADER_WIRE_SIZE + offsetof(struct wd_server_config_payload, tile_transport)] = WD_TILE_TCP;
    WD_TEST_CHECK(wd_security_control_queue(p.server, other, wd_now_ns()) == -EPROTO);
    wd_buffer_release(other);
    queue(p.server, config);
    deliver(f, p, p.server, p.client, config, WD_MSG_SERVER_CONFIG);
    const struct wd_mtu_probe_start_payload premature = {
        .session_id = 1, .connection_token = 7, .probe_count = wd_security_probe_mtu_count()};
    struct wd_buffer* premature_frame = probe_frame(WD_MSG_MTU_PROBE_START, &premature, sizeof(premature));
    WD_TEST_CHECK(wd_security_control_queue(p.server, premature_frame, wd_now_ns()) == -EPROTO);
    wd_buffer_release(premature_frame);
    (void)path_handshake(f, p, &paths, WD_SECURITY_UDP_DOMAIN_MAIN, 1);
    (void)path_handshake(f, p, &paths, WD_SECURITY_UDP_DOMAIN_MTU, 0);
    const unsigned int probes   = encrypted_probes(f, p, &paths);
    uint64_t           bulk_now = wd_now_ns() / WD_NSEC_PER_MSEC;
    wd_security_control_pause_negotiation_read(p.server);
    WD_TEST_CHECK(!wd_security_control_mark_active(p.client, wd_now_ns()));
    const struct wd_config_applied_payload applied = {.session_id = 1, .connection_token = 7, .config_epoch = 1};
    struct wd_buffer*                      early   = probe_frame(WD_MSG_CONFIG_APPLIED, &applied, sizeof(applied));
    queue(p.client, early);
    for (unsigned int i = 0; i < 8; ++i)
    {
        struct wd_tcp_message message;
        const int             client_progress = step(p.client, &message);
        const int             server_progress = step(p.server, &message);
        WD_TEST_CHECK((client_progress == 0 || client_progress == 2) && (server_progress == 0 || server_progress == 2));
    }
    WD_TEST_CHECK(wd_security_control_state(p.server) == WD_SECURITY_CONTROL_NEGOTIATING);
    WD_TEST_CHECK(!wd_security_control_mark_active(p.server, wd_now_ns()));
    /* The server must wait for CONFIG_APPLIED processing before sending tiles. */
    uint8_t                        body[100] = {0}, wire[1500], received[1500], saved[1500];
    size_t                         n;
    struct wd_endpoint             source;
    struct wd_security_tile_packet packet;
    struct wd_buffer*              encoded = wd_buffer_alloc(4096 + 7u);
    WD_TEST_CHECK(encoded);
    for (size_t i = 0; i < wd_buffer_size(encoded); ++i)
        wd_buffer_data(encoded)[i] = (uint8_t)(i * 17u);
    const struct wd_security_tile tile = {
        .content_epoch = 1, .generation = 13, .input_sequence = 45, .tile_id = 3, .tile_size = WD_TILE_32x32};
    WD_TEST_CHECK(wd_security_tile_seal(paths.server, &tile, encoded, 7, 4096, 0, wire, sizeof(wire), &n, bulk_now) == -EACCES);
    deliver(f, p, p.client, p.server, early, WD_MSG_CONFIG_APPLIED);
    wd_buffer_release(early);
    bulk_now = wd_now_ns() / WD_NSEC_PER_MSEC;
    WD_TEST_CHECK(wd_security_control_tile_config(p.server) && wd_security_control_tile_config(p.client));
    WD_TEST_CHECK(wd_security_path_seal_bulk(paths.server, WD_SECURITY_UDP_THROUGHPUT, body, sizeof(body), NULL, 0, wire, sizeof(wire), &n,
                                             bulk_now) == -EACCES);
    WD_TEST_CHECK(wd_security_tile_seal(paths.server, &tile, encoded, 8, 4096, 0, wire, sizeof(wire), &n, bulk_now) == -EINVAL);
    WD_TEST_CHECK(wd_security_tile_seal(paths.server, &tile, encoded, 7, 4096, 3, wire, sizeof(wire), &n, bulk_now) == -EPROTO);
    WD_TEST_CHECK(wd_security_tile_seal(paths.server, &tile, encoded, 7, 4096, 0, wire, 1471, &n, bulk_now) == -ENOSPC);
    WD_TEST_CHECK(!wd_security_tile_seal(paths.server, &tile, encoded, 7, 4096, 0, wire, sizeof(wire), &n, bulk_now));
    WD_TEST_CHECK(n == 1472);
    memcpy(saved, wire, n);
    const size_t first_size = n;
    udp_transfer(paths.server, paths.client_fd, wire, n, received, &source);
    struct wd_endpoint wrong = source;
    wrong.sin_port ^= htons(1u);
    WD_TEST_CHECK(wd_security_tile_open(paths.client, paths.client_fd, &wrong, received, n, &packet, bulk_now) == -EACCES &&
                  !packet.plaintext);
    received[n - 1] ^= 1;
    WD_TEST_CHECK(wd_security_tile_open(paths.client, paths.client_fd, &source, received, n, &packet, bulk_now) == -EBADMSG &&
                  !packet.plaintext);
    memcpy(received, saved, n);
    WD_TEST_CHECK(!wd_security_tile_open(paths.client, paths.client_fd, &source, received, n, &packet, bulk_now));
    WD_TEST_CHECK(packet.security.number == 2u + probes && packet.header.input_sequence == 45 && packet.header.tile_pkt_count == 3 &&
                  packet.header.payload_size == 1396 && packet.header.tile_generation == 13 &&
                  !memcmp(packet.plaintext + packet.header.header_size, wd_buffer_const_data(encoded) + 7, 1396));
    memcpy(received, saved, n);
    WD_TEST_CHECK(wd_security_tile_open(paths.client, paths.client_fd, &source, received, n, &packet, bulk_now) == -EALREADY &&
                  !packet.plaintext);
    /* Lose fragment 1; fragment 2 can arrive independently. A logical repair
     * of fragment 0 has different ciphertext and packet number. */
    WD_TEST_CHECK(!wd_security_tile_seal(paths.server, &tile, encoded, 7, 4096, 1, wire, sizeof(wire), &n, bulk_now));
    WD_TEST_CHECK(!wd_security_tile_seal(paths.server, &tile, encoded, 7, 4096, 2, wire, sizeof(wire), &n, bulk_now));
    udp_transfer(paths.server, paths.client_fd, wire, n, received, &source);
    WD_TEST_CHECK(!wd_security_tile_open(paths.client, paths.client_fd, &source, received, n, &packet, bulk_now));
    WD_TEST_CHECK(packet.header.tile_pkt_id == 2 && !packet.header.input_sequence && packet.header.payload_size == 1304 &&
                  !memcmp(packet.plaintext + packet.header.header_size, wd_buffer_const_data(encoded) + 7 + 2792, 1304));
    struct wd_buffer* repair =
        frame(WD_MSG_TILE_REPAIR_REQUEST, sizeof(struct wd_tile_repair_request_payload_header) + sizeof(struct wd_tile_repair_entry));
    struct wd_tile_repair_request_payload_header rh    = {.session_id = 1, .connection_token = 7, .content_epoch = 1, .request_count = 1};
    struct wd_tile_repair_entry                  entry = {.tile_id = 6, .requested_generation = 13};
    uint8_t*                                     rp    = wd_buffer_data(repair) + WD_TCP_HEADER_WIRE_SIZE;
    memcpy(rp, &rh, sizeof(rh));
    memcpy(rp + sizeof(rh), &entry, sizeof(entry));
    rh.request_count = 2;
    memcpy(rp, &rh, sizeof(rh));
    WD_TEST_CHECK(wd_security_control_queue(p.client, repair, wd_now_ns()) == -EPROTO);
    rh.request_count = 1;
    rh.content_epoch = 2;
    memcpy(rp, &rh, sizeof(rh));
    WD_TEST_CHECK(wd_security_control_queue(p.client, repair, wd_now_ns()) == -ESTALE);
    rh.content_epoch = 1;
    memcpy(rp, &rh, sizeof(rh));
    entry.tile_id = 1900;
    memcpy(rp + sizeof(rh), &entry, sizeof(entry));
    WD_TEST_CHECK(wd_security_control_queue(p.client, repair, wd_now_ns()) == -EPROTO);
    entry.tile_id = 6;
    memcpy(rp + sizeof(rh), &entry, sizeof(entry));
    queue(p.client, repair);
    deliver(f, p, p.client, p.server, repair, WD_MSG_TILE_REPAIR_REQUEST);
    wd_buffer_release(repair);
    WD_TEST_CHECK(!wd_security_tile_seal(paths.server, &tile, encoded, 7, 4096, 0, wire, sizeof(wire), &n, bulk_now));
    WD_TEST_CHECK(n == first_size && memcmp(wire, saved, n));
    udp_transfer(paths.server, paths.client_fd, wire, n, received, &source);
    WD_TEST_CHECK(!wd_security_tile_open(paths.client, paths.client_fd, &source, received, n, &packet, bulk_now));
    WD_TEST_CHECK(packet.security.number == 5u + probes && packet.header.tile_generation == 13);
    /* A hostile authenticated sender can bypass the builder, not the receiver. */
    WD_TEST_CHECK(
        !wd_security_path_seal_bulk(paths.server, WD_SECURITY_UDP_TILE, body, sizeof(body), NULL, 0, wire, sizeof(wire), &n, bulk_now));
    udp_transfer(paths.server, paths.client_fd, wire, n, received, &source);
    WD_TEST_CHECK(wd_security_tile_open(paths.client, paths.client_fd, &source, received, n, &packet, bulk_now) == -EPROTO &&
                  !packet.plaintext);
    memcpy(received, wire, n);
    WD_TEST_CHECK(wd_security_tile_open(paths.client, paths.client_fd, &source, received, n, &packet, bulk_now) == -EALREADY);
    WD_TEST_CHECK(!wd_security_path_replay_grow(paths.client, 1000000u));
    /* Resize must pause new sends and reject authenticated old-content packets
     * after the new config is acknowledged, without resetting crypto counters. */
    WD_TEST_CHECK(!wd_security_tile_seal(paths.server, &tile, encoded, 7, 4096, 1, wire, sizeof(wire), &n, bulk_now));
    struct wd_buffer* update = tile_config_frame(&paths, 1396, 2);
    queue(p.server, update);
    size_t ignored;
    WD_TEST_CHECK(wd_security_tile_seal(paths.server, &tile, encoded, 7, 4096, 0, received, sizeof(received), &ignored, bulk_now) ==
                  -EACCES);
    deliver(f, p, p.server, p.client, update, WD_MSG_SERVER_CONFIG);
    WD_TEST_CHECK(!wd_security_control_tile_config(p.server) && !wd_security_control_tile_config(p.client));
    ack_config(f, p, 2);
    bulk_now = wd_now_ns() / WD_NSEC_PER_MSEC;
    WD_TEST_CHECK(wd_security_tile_seal(paths.server, &tile, encoded, 7, 4096, 0, received, sizeof(received), &ignored, bulk_now) ==
                  -ESTALE);
    udp_transfer(paths.server, paths.client_fd, wire, n, received, &source);
    WD_TEST_CHECK(wd_security_tile_open(paths.client, paths.client_fd, &source, received, n, &packet, bulk_now) == -ESTALE &&
                  !packet.plaintext);
    struct wd_security_tile next = tile;
    next.content_epoch           = 2;
    WD_TEST_CHECK(!wd_security_tile_seal(paths.server, &next, encoded, 7, 4096, 0, wire, sizeof(wire), &n, bulk_now));
    udp_transfer(paths.server, paths.client_fd, wire, n, received, &source);
    WD_TEST_CHECK(!wd_security_tile_open(paths.client, paths.client_fd, &source, received, n, &packet, bulk_now) &&
                  packet.security.number == 8u + probes);
    WD_TEST_CHECK(wd_security_control_queue(p.server, update, wd_now_ns()) == -EPROTO);
    /* Stream ownership changes without SERVER_CONFIG; future authenticated
     * fragments are candidates, not authority to advance the client floor. */
    WD_TEST_CHECK(!wd_security_control_advance_tile_content(p.server, 3));
    WD_TEST_CHECK(wd_security_control_advance_tile_content(p.server, 2) == -ESTALE);
    WD_TEST_CHECK(wd_security_tile_seal(paths.server, &next, encoded, 7, 4096, 0, wire, sizeof(wire), &n, bulk_now) == -ESTALE);
    next.content_epoch = 3;
    WD_TEST_CHECK(!wd_security_tile_seal(paths.server, &next, encoded, 7, 4096, 0, wire, sizeof(wire), &n, bulk_now));
    udp_transfer(paths.server, paths.client_fd, wire, n, received, &source);
    WD_TEST_CHECK(!wd_security_tile_open(paths.client, paths.client_fd, &source, received, n, &packet, bulk_now));
    WD_TEST_CHECK(packet.header.content_epoch == 3 && wd_security_control_tile_content_epoch(p.client) == 2);
    WD_TEST_CHECK(!wd_security_control_advance_tile_content(p.client, packet.header.content_epoch));
    WD_TEST_CHECK(wd_security_control_tile_content_epoch(p.client) == 3);
    /* A compressed short tile may use a single fragment; reserved probe IDs
     * and impossible encoded sizes must fail before consuming a nonce. */
    next.tile_size      = WD_TILE_16x16;
    next.compressed     = true;
    next.input_sequence = 0;
    next.tile_id        = WD_UDP_TILE_ID_MTU_PROBE;
    WD_TEST_CHECK(wd_security_tile_seal(paths.server, &next, encoded, 7, 64, 0, wire, sizeof(wire), &n, bulk_now) == -EPROTO);
    next.tile_id = 6;
    WD_TEST_CHECK(wd_security_tile_seal(paths.server, &next, encoded, 7, 4096, 0, wire, sizeof(wire), &n, bulk_now) == -EPROTO);
    WD_TEST_CHECK(!wd_security_tile_seal(paths.server, &next, encoded, 7, 64, 0, wire, sizeof(wire), &n, bulk_now));
    udp_transfer(paths.server, paths.client_fd, wire, n, received, &source);
    WD_TEST_CHECK(!wd_security_tile_open(paths.client, paths.client_fd, &source, received, n, &packet, bulk_now) &&
                  wd_udp_tile_packet_is_compressed(&packet.header) && packet.header.tile_pkt_count == 1 &&
                  packet.security.number == 10u + probes);
    /* Rekey on the real control socket while sending tiles on the validated
     * UDP path. Pause control immediately after READY so new UDP precedes
     * ACTIVATE; do not reset the existing content or configuration epoch. */
    uint8_t late[1500];
    size_t  late_size;
    bulk_now = wd_now_ns() / WD_NSEC_PER_MSEC;
    WD_TEST_CHECK(!wd_security_tile_seal(paths.server, &next, encoded, 7, 64, 0, late, sizeof(late), &late_size, bulk_now));
    WD_TEST_CHECK(!wd_security_path_request_rekey(paths.server, WD_SECURITY_UDP_SEAL));
    struct wd_security_udp_packet epoch_packet;
    uint64_t                      rekey_end = wd_now_ns() + 2u * WD_NSEC_PER_SEC;
    do
    {
        struct wd_tcp_message m;
        int                   a = step(p.server, &m);
        WD_TEST_CHECK(a == 0 || a == 2);
        bulk_now = wd_now_ns() / WD_NSEC_PER_MSEC;
        WD_TEST_CHECK(!wd_security_tile_seal(paths.server, &next, encoded, 7, 64, 0, wire, sizeof(wire), &n, bulk_now));
        WD_TEST_CHECK(!wd_security_udp_peek(wire, n, &epoch_packet));
        if (epoch_packet.epoch == 1)
            break;
        int b = step(p.client, &m);
        WD_TEST_CHECK(b == 0 || b == 2);
        if (!a && !b)
            wait_ready(f, p);
    } while (wd_now_ns() < rekey_end);
    WD_TEST_CHECK(epoch_packet.epoch == 1 && epoch_packet.number == 0 && !wd_security_control_queued(p.server));
    memcpy(saved, wire, n);
    udp_transfer(paths.server, paths.client_fd, wire, n, received, &source);
    WD_TEST_CHECK(!wd_security_tile_open(paths.client, paths.client_fd, &source, received, n, &packet, bulk_now));
    WD_TEST_CHECK(packet.security.epoch == 1 && packet.security.number == 0 && packet.header.content_epoch == 3);
    struct wd_security_path_metrics tx_metrics, rx_metrics;
    wd_security_path_get_metrics(paths.server, &tx_metrics);
    wd_security_path_get_metrics(paths.client, &rx_metrics);
    WD_TEST_CHECK(tx_metrics.tx.rotations == 1 && tx_metrics.tx.current_epoch == 1 && tx_metrics.tx.total.packets > 1);
    WD_TEST_CHECK(rx_metrics.rx.rotations == 1 && rx_metrics.rx.current_epoch == 1 && rx_metrics.rx.total.packets > 1);
    udp_transfer(paths.server, paths.client_fd, late, late_size, received, &source);
    WD_TEST_CHECK(!wd_security_tile_open(paths.client, paths.client_fd, &source, received, late_size, &packet, bulk_now) &&
                  packet.security.epoch == 0);
    /* A following ordinary control message proves ACTIVATE was processed in
     * order, and neither rekey control frame reaches application dispatch. */
    struct wd_buffer* rekey_stats = frame(WD_MSG_CLIENT_STATS, sizeof(struct wd_client_stats_payload));
    for (unsigned int i = 0; i < 100; ++i)
    {
        struct wd_tcp_message m;
        int                   a = step(p.server, &m), b = step(p.client, &m);
        WD_TEST_CHECK((a == 0 || a == 2) && (b == 0 || b == 2));
        if (!a && !b)
            break;
    }
    queue(p.client, rekey_stats);
    deliver(f, p, p.client, p.server, rekey_stats, WD_MSG_CLIENT_STATS);
    wd_buffer_release(rekey_stats);
    memcpy(received, saved, n);
    WD_TEST_CHECK(wd_security_tile_open(paths.client, paths.client_fd, &source, received, n, &packet, bulk_now) == -EALREADY);
    struct wd_security_path_metrics later;
    wd_security_path_get_metrics(paths.client, &later);
    WD_TEST_CHECK(later.rx.total.packets == rx_metrics.rx.total.packets + 1 &&
                  later.rx.total.duplicate_drops == rx_metrics.rx.total.duplicate_drops + 1);
    WD_TEST_CHECK(wd_security_control_tile_content_epoch(p.client) == 3 && wd_security_control_tile_content_epoch(p.server) == 3);
    wd_buffer_release(update);
    wd_buffer_release(encoded);
    struct wd_buffer* stats = frame(WD_MSG_CLIENT_STATS, sizeof(struct wd_client_stats_payload));
    WD_TEST_CHECK(wd_security_control_queue(p.server, stats, wd_now_ns()) == -EPROTO);
    queue(p.client, stats);
    deliver(f, p, p.client, p.server, stats, WD_MSG_CLIENT_STATS);
    struct wd_buffer* input = frame(WD_MSG_KEYBOARD_KEY, sizeof(struct wd_keyboard_event_payload));
    WD_TEST_CHECK(wd_security_control_queue(p.client, input, wd_now_ns()) == -EPROTO);
    wd_buffer_release(input);
    wd_buffer_release(stats);
    /* Backpressure: several bounded summaries cannot fit into the BIO + socket
     * send buffers while the receiver is paused. Retain the exact suffix. */
    struct wd_buffer* summary = frame(WD_MSG_TILE_GENERATION_SUMMARY, sizeof(struct wd_tile_summary_payload_header) +
                                                                          WD_GENERATION_BATCH * sizeof(struct wd_tile_generation_entry));
    int               frames  = 0;
    while (frames < 128)
    {
        queue(p.server, summary);
        ++frames;
        for (unsigned int i = 0; i < 200 && wd_security_control_queued(p.server); ++i)
        {
            struct wd_tcp_message m;
            int                   a = step(p.server, &m);
            WD_TEST_CHECK(a == 0 || a == 2);
            if (!a)
                break;
        }
        if (wd_security_control_queued(p.server))
            break;
    }
    WD_TEST_CHECK(wd_security_control_queued(p.server));
    WD_TEST_CHECK(wd_security_control_pending_ciphertext(p.server) <= WD_SECURITY_TLS_PENDING_BYTES / 2u + WD_SECURITY_TCP_IO_CHUNK_BYTES);
    WD_TEST_CHECK(wd_security_control_queue(p.server, config, wd_now_ns()) == -EAGAIN);
    deliver_many(f, p, p.server, p.client, summary, WD_MSG_TILE_GENERATION_SUMMARY, frames);
    wd_buffer_release(summary);
    wd_buffer_release(config);
    wd_buffer_release(hello);
    struct wd_security_udp_material material;
    WD_TEST_CHECK(!wd_security_keys_udp(sk, WD_SECURITY_UDP_DOMAIN_MAIN, WD_SECURITY_DIRECTION_SERVER_TO_CLIENT, 0, &material));
    wd_security_udp_material_clear(&material);
    wd_security_control_close(p.client);
    struct wd_tcp_message m;
    uint64_t              end = wd_now_ns() + WD_NSEC_PER_SEC;
    int                   rc  = 0;
    while (rc >= 0 && wd_now_ns() < end)
        rc = step(p.server, &m);
    WD_TEST_CHECK(rc < 0 && wd_security_control_fd(p.server) == -1);
    WD_TEST_CHECK(wd_security_keys_udp(sk, WD_SECURITY_UDP_DOMAIN_MAIN, WD_SECURITY_DIRECTION_SERVER_TO_CLIENT, 0, &material) == -EACCES);
    WD_TEST_CHECK(wd_security_control_state(p.server) == WD_SECURITY_CONTROL_CLOSED);
    WD_TEST_CHECK(!wd_security_path_ready(paths.server));
    struct wd_security_tcp_metrics closed_tcp;
    wd_security_control_get_metrics(p.server, &closed_tcp);
    WD_TEST_CHECK(closed_tcp.terminal_error < 0 && closed_tcp.tls.verified_channel == WD_SECURITY_CHANNEL_CONTROL);
    WD_TEST_CHECK(closed_tcp.socket_sent_bytes > closed_tcp.tls.plaintext_written && closed_tcp.tls.plaintext_written > 0);
    wd_security_path_get_metrics(paths.server, &later);
    WD_TEST_CHECK(later.tx.current_epoch == 1 && later.tx.rotations == 1 && later.tx.total.packets == tx_metrics.tx.total.packets);
    path_cleanup(paths);
    destroy_pair(p);
}
static void rejected(const struct fixture* f, const unsigned char* password, size_t n, const struct wd_security_pin* pin,
                     int expect_auth_fail) {
    struct wd_security_auth_metrics before, after;
    wd_security_auth_pool_get_metrics(f->pool, &before);
    struct pair p   = connect_pair(f, password, n, pin);
    uint64_t    end = wd_now_ns() + 5u * WD_NSEC_PER_SEC;
    int         a = 0, b = 0;
    while (wd_now_ns() < end && a >= 0)
    {
        struct wd_tcp_message m;
        a = step(p.client, &m);
        if (b >= 0)
            b = step(p.server, &m);
        WD_TEST_CHECK(a != 1 && b != 1 && !wd_security_control_keys(p.client) && !wd_security_control_keys(p.server));
        if (a == 0 && b == 0)
            wait_ready(f, p);
    }
    WD_TEST_CHECK(a < 0);
    if (expect_auth_fail)
        WD_TEST_CHECK(a == -EACCES);
    destroy_pair(p);
    wd_security_auth_pool_get_metrics(f->pool, &after);
    /* A wrong pin must fail before a password is even submitted. */
    if (!expect_auth_fail)
        WD_TEST_CHECK(after.submitted == before.submitted && after.rate_limited == before.rate_limited);
}
/* Exercise server receive checks independently of the client's local queue
 * validation. This client deliberately writes otherwise forbidden plaintext
 * inside valid TLS records, not corrupt ciphertext. */
static void raw_flush(int fd, struct wd_security_tls* tls) {
    unsigned char bytes[4096];
    while (wd_security_tls_output_pending(tls))
    {
        ssize_t n = wd_security_tls_drain(tls, bytes, sizeof(bytes));
        WD_TEST_CHECK(n > 0 && wd_send_all(fd, bytes, (size_t)n));
    }
}
static void raw_feed(int fd, struct wd_security_tls* tls) {
    unsigned char bytes[4096];
    size_t        space = wd_security_tls_input_space(tls);
    if (!space)
        return;
    if (space > sizeof(bytes))
        space = sizeof(bytes);
    ssize_t n = recv(fd, bytes, space, MSG_DONTWAIT);
    if (n < 0)
    {
        WD_TEST_CHECK(errno == EAGAIN || errno == EINTR);
        return;
    }
    WD_TEST_CHECK(n > 0 && wd_security_tls_feed(tls, bytes, (size_t)n) == n);
}
static void raw_write(int fd, struct wd_security_tls* tls, struct wd_buffer* b) {
    WD_TEST_CHECK(wd_security_tls_write(tls, wd_buffer_const_data(b), wd_buffer_size(b)) == (ssize_t)wd_buffer_size(b));
    raw_flush(fd, tls);
    wd_buffer_release(b);
}
static void injected(const struct fixture* f, int authenticate, struct wd_buffer* forbidden) {
    struct wd_security_auth_metrics before, after;
    wd_security_auth_pool_get_metrics(f->pool, &before);
    int fd[2];
    sockets(fd);
    struct wd_security_control* server = NULL;
    struct wd_security_tls*     tls    = NULL;
    uint64_t                    now = wd_now_ns(), end = now + 5u * WD_NSEC_PER_SEC;
    WD_TEST_CHECK(!wd_security_control_accept(&server, fd[1], f->backend, f->profile, f->pool, now));
    WD_TEST_CHECK(!wd_security_tls_connect(&tls, WD_SECURITY_CHANNEL_CONTROL, &f->pin, now / WD_NSEC_PER_MSEC));
    int                   rc = -EAGAIN;
    struct wd_tcp_message m;
    while (wd_now_ns() < end && (rc != 1 || wd_security_control_state(server) == WD_SECURITY_CONTROL_HANDSHAKE))
    {
        if (rc != 1)
            rc = wd_security_tls_handshake(tls, wd_now_ns() / WD_NSEC_PER_MSEC);
        WD_TEST_CHECK(rc == -EAGAIN || rc == 1);
        raw_flush(fd[0], tls);
        int r = step(server, &m);
        WD_TEST_CHECK(r == 0 || r == 2);
        raw_feed(fd[0], tls);
        if (!r && rc != 1)
            wd_sleep_ms(1);
    }
    WD_TEST_CHECK(rc == 1 && wd_security_control_state(server) == WD_SECURITY_CONTROL_AUTHENTICATING);
    struct wd_security_auth* auth = NULL;
    if (authenticate)
    {
        const unsigned char password[] = "password";
        WD_TEST_CHECK(!wd_security_auth_client_create(&auth, tls, password, sizeof(password) - 1u, wd_now_ns() / WD_NSEC_PER_MSEC));
        rc = -EAGAIN;
        while (wd_now_ns() < end && rc != 1)
        {
            rc = wd_security_auth_step(auth, wd_now_ns() / WD_NSEC_PER_MSEC);
            WD_TEST_CHECK(rc >= 0 || rc == -EAGAIN);
            raw_flush(fd[0], tls);
            int r = step(server, &m);
            WD_TEST_CHECK(r == 0 || r == 2);
            raw_feed(fd[0], tls);
            if (!r && rc == -EAGAIN)
            {
                struct pollfd p = {.fd = wd_security_auth_pool_fd(f->pool), .events = POLLIN};
                WD_TEST_CHECK(poll(&p, 1, 5) >= 0);
                if (p.revents & POLLIN)
                    wd_security_auth_pool_drain(f->pool);
            }
        }
        WD_TEST_CHECK(rc == 1 && wd_security_control_state(server) == WD_SECURITY_CONTROL_AUTH_READY);
        WD_TEST_CHECK(!wd_security_control_admit(server, wd_now_ns()));
        raw_write(fd[0], tls, frame(WD_MSG_CLIENT_HELLO, sizeof(struct wd_client_hello_payload)));
        rc = 0;
        while (rc != 1 && wd_now_ns() < end)
        {
            rc = step(server, &m);
            WD_TEST_CHECK(rc >= 0);
        }
        WD_TEST_CHECK(rc == 1 && m.message_type == WD_MSG_CLIENT_HELLO);
        wd_tcp_message_release(&m);
        /* Even a validly authenticated client cannot send another hello. */
    }
    raw_write(fd[0], tls, forbidden);
    rc = 0;
    while (rc >= 0 && wd_now_ns() < end)
    {
        rc = step(server, &m);
        WD_TEST_CHECK(rc != 1 && !m.buffer);
    }
    WD_TEST_CHECK(rc == -EPROTO && wd_security_control_fd(server) == -1 && !wd_security_control_keys(server));
    wd_security_auth_destroy(auth);
    wd_security_tls_destroy(tls);
    close(fd[0]);
    wd_security_control_destroy(server);
    wd_security_auth_pool_get_metrics(f->pool, &after);
    WD_TEST_CHECK(after.submitted == before.submitted + (unsigned int)authenticate);
}
static void forbidden_dispatch(const struct fixture* original, const struct wd_security_credential* credential) {
    struct fixture f = *original;
    WD_TEST_CHECK(!wd_security_auth_pool_create(&f.pool, f.backend, credential));
    injected(&f, 0, frame(WD_MSG_CLIENT_HELLO, sizeof(struct wd_client_hello_payload)));
    const struct wd_launch_command_payload launch = {.session_id = 1, .connection_token = 7, .command = "test"};
    struct wd_buffer*                      b      = frame(WD_MSG_LAUNCH_COMMAND, sizeof(launch));
    memcpy(wd_buffer_data(b) + WD_TCP_HEADER_WIRE_SIZE, &launch, sizeof(launch));
    injected(&f, 0, b);
    const struct wd_display_resize_payload resize = {.session_id = 1, .connection_token = 7, .width = 800, .height = 600};
    b                                             = frame(WD_MSG_DISPLAY_RESIZE, sizeof(resize));
    memcpy(wd_buffer_data(b) + WD_TCP_HEADER_WIRE_SIZE, &resize, sizeof(resize));
    injected(&f, 0, b);
    injected(&f, 1, frame(WD_MSG_CLIENT_HELLO, sizeof(struct wd_client_hello_payload)));
    /* A second AUTH_REQUEST after successful admission is a protocol error,
     * even with the correct password on the original TLS connection. */
    const unsigned char duplicate[] = {'W', 'D', 'S', 'C', 1, 0, 1, 0, 10, 0, 0, 0, 8, 0, 'p', 'a', 's', 's', 'w', 'o', 'r', 'd'};
    b                               = wd_buffer_alloc(sizeof(duplicate));
    WD_TEST_CHECK(b);
    memcpy(wd_buffer_data(b), duplicate, sizeof(duplicate));
    injected(&f, 1, b);
    wd_security_auth_pool_destroy(f.pool);
}
static void plaintext_and_deadline(const struct fixture* f) {
    int fd[2];
    sockets(fd);
    struct wd_security_control* c = NULL;
    WD_TEST_CHECK(!wd_security_control_accept(&c, fd[1], f->backend, f->profile, f->pool, wd_now_ns()));
    struct wd_buffer* b = frame(WD_MSG_CLIENT_HELLO, sizeof(struct wd_client_hello_payload));
    WD_TEST_CHECK(send(fd[0], wd_buffer_const_data(b), wd_buffer_size(b), MSG_NOSIGNAL) == (ssize_t)wd_buffer_size(b));
    wd_buffer_release(b);
    struct wd_tcp_message m;
    WD_TEST_CHECK(step(c, &m) < 0 && wd_security_control_fd(c) == -1);
    close(fd[0]);
    wd_security_control_destroy(c);
    sockets(fd);
    WD_TEST_CHECK(!wd_security_control_accept(&c, fd[1], f->backend, f->profile, f->pool, wd_now_ns()));
    WD_TEST_CHECK(wd_security_control_step(c, wd_security_control_deadline_ns(c), &m) == -ETIMEDOUT);
    close(fd[0]);
    wd_security_control_destroy(c);
}
struct aux_pair {
    struct wd_security_auxiliary *client, *server;
};
static struct aux_pair aux_connect(const struct fixture* f, struct pair p, enum wd_security_channel_class ch, uint64_t token) {
    int fd[2];
    sockets(fd);
    struct aux_pair a = {0};
    WD_TEST_CHECK(!wd_security_auxiliary_connect(&a.client, fd[0], ch, &f->pin, wd_security_control_keys(p.client), 1, token, wd_now_ns()));
    WD_TEST_CHECK(!wd_security_auxiliary_accept(&a.server, fd[1], f->profile, wd_security_control_keys(p.server), 1, 7, wd_now_ns()));
    return a;
}
static void aux_destroy(struct aux_pair a) {
    wd_security_auxiliary_destroy(a.client);
    wd_security_auxiliary_destroy(a.server);
}
static void aux_wait(struct aux_pair a) {
    struct pollfd fds[] = {{.fd = wd_security_auxiliary_fd(a.client), .events = wd_security_auxiliary_events(a.client)},
                           {.fd = wd_security_auxiliary_fd(a.server), .events = wd_security_auxiliary_events(a.server)}};
    WD_TEST_CHECK(poll(fds, 2, 20) >= 0);
}
static int aux_step(struct wd_security_auxiliary* a, struct wd_tcp_message* m) {
    return wd_security_auxiliary_step(a, wd_now_ns(), m);
}
static void aux_candidate(struct aux_pair a) {
    uint64_t end = wd_now_ns() + 5u * WD_NSEC_PER_SEC;
    while (wd_now_ns() < end)
    {
        struct wd_tcp_message m;
        int                   c = aux_step(a.client, &m);
        WD_TEST_CHECK(c == 0 || c == 2);
        int s = aux_step(a.server, &m);
        WD_TEST_CHECK(s == 0 || s == 2);
        if (wd_security_auxiliary_state(a.server) == WD_SECURITY_AUX_CANDIDATE)
            return;
        if (!c && !s)
            aux_wait(a);
    }
    WD_TEST_CHECK(0);
}
static void aux_finish(struct aux_pair a) {
    WD_TEST_CHECK(!wd_security_auxiliary_admit(a.server, wd_now_ns()));
    uint64_t end = wd_now_ns() + 5u * WD_NSEC_PER_SEC;
    while (wd_now_ns() < end)
    {
        struct wd_tcp_message m;
        int                   c = aux_step(a.client, &m);
        WD_TEST_CHECK(c == 0 || c == 2);
        int s = aux_step(a.server, &m);
        WD_TEST_CHECK(s == 0 || s == 2);
        if (wd_security_auxiliary_state(a.client) == WD_SECURITY_AUX_CANDIDATE)
        {
            WD_TEST_CHECK(!wd_security_auxiliary_admit(a.client, wd_now_ns()));
            c = 2;
        }
        if (wd_security_auxiliary_state(a.client) == WD_SECURITY_AUX_READY &&
            wd_security_auxiliary_state(a.server) == WD_SECURITY_AUX_READY)
            return;
        if (!c && !s)
            aux_wait(a);
    }
    WD_TEST_CHECK(0);
}
static void aux_deliver(struct aux_pair a, struct wd_security_auxiliary* sender, struct wd_security_auxiliary* receiver,
                        struct wd_buffer* expected, uint16_t type) {
    uint64_t end = wd_now_ns() + 8u * WD_NSEC_PER_SEC;
    int      got = 0;
    while (wd_now_ns() < end)
    {
        struct wd_tcp_message m;
        int                   c = aux_step(sender, &m);
        WD_TEST_CHECK(c == 0 || c == 2);
        int s = aux_step(receiver, &m);
        WD_TEST_CHECK(s >= 0);
        if (s == 1)
        {
            WD_TEST_CHECK(!got && m.message_type == type && m.payload_size == wd_buffer_size(expected) - WD_TCP_HEADER_WIRE_SIZE);
            WD_TEST_CHECK(!m.payload_size || !memcmp(m.payload, wd_buffer_const_data(expected) + WD_TCP_HEADER_WIRE_SIZE, m.payload_size));
            WD_TEST_CHECK(wd_security_auxiliary_current(receiver));
            wd_tcp_message_release(&m);
            got = 1;
        }
        if (got && !wd_security_auxiliary_queued(sender) && !wd_security_auxiliary_pending_ciphertext(sender))
            return;
        if (!c && !s)
            aux_wait(a);
    }
    WD_TEST_CHECK(0);
}
static struct wd_buffer* keyboard_frame(void) {
    struct wd_buffer*                b   = frame(WD_MSG_KEYBOARD_KEY, sizeof(struct wd_keyboard_event_payload));
    struct wd_keyboard_event_payload key = {
        .session_id = 1, .connection_token = 7, .client_timestamp_ns = 1, .input_sequence = 1, .evdev_key_code = 30, .pressed = 1};
    memcpy(wd_buffer_data(b) + WD_TCP_HEADER_WIRE_SIZE, &key, sizeof(key));
    return b;
}
/* A peer may deliberately bypass the local send API. Prove that the
 * authenticated receiver independently rejects invalid hello and input. */
static void aux_injected(const struct fixture* f, struct pair p, int bad_hello) {
    int fd[2];
    sockets(fd);
    struct wd_security_auxiliary* server  = NULL;
    struct wd_security_tls*       tls     = NULL;
    struct wd_security_binding*   binding = NULL;
    uint64_t                      now = wd_now_ns(), end = now + 5u * WD_NSEC_PER_SEC;
    WD_TEST_CHECK(!wd_security_auxiliary_accept(&server, fd[1], f->profile, wd_security_control_keys(p.server), 1, 7, now));
    WD_TEST_CHECK(!wd_security_tls_connect(&tls, WD_SECURITY_CHANNEL_SELECTION, &f->pin, now / WD_NSEC_PER_MSEC));
    int                   rc = -EAGAIN;
    struct wd_tcp_message m;
    while (wd_now_ns() < end && rc != 1)
    {
        rc = wd_security_tls_handshake(tls, wd_now_ns() / WD_NSEC_PER_MSEC);
        WD_TEST_CHECK(rc == -EAGAIN || rc == 1);
        raw_flush(fd[0], tls);
        int s = aux_step(server, &m);
        WD_TEST_CHECK(s == 0 || s == 2);
        raw_feed(fd[0], tls);
    }
    WD_TEST_CHECK(rc == 1);
    WD_TEST_CHECK(!wd_security_binding_create(&binding, wd_security_control_keys(p.client), tls, wd_now_ns() / WD_NSEC_PER_MSEC));
    rc = -EAGAIN;
    while (wd_now_ns() < end && rc != 1)
    {
        rc = wd_security_binding_step(binding, wd_now_ns() / WD_NSEC_PER_MSEC);
        WD_TEST_CHECK(rc >= 0 || rc == -EAGAIN);
        if (rc == 2)
            WD_TEST_CHECK(!wd_security_binding_commit(binding, wd_now_ns() / WD_NSEC_PER_MSEC));
        raw_flush(fd[0], tls);
        int s = aux_step(server, &m);
        WD_TEST_CHECK(s == 0 || s == 2);
        if (wd_security_auxiliary_state(server) == WD_SECURITY_AUX_CANDIDATE)
            WD_TEST_CHECK(!wd_security_auxiliary_admit(server, wd_now_ns()));
        raw_feed(fd[0], tls);
    }
    WD_TEST_CHECK(rc == 1 && wd_security_auxiliary_state(server) == WD_SECURITY_AUX_HELLO);
    struct wd_buffer* hello = frame(WD_MSG_SELECTION_CHANNEL_HELLO, sizeof(struct wd_selection_channel_hello_payload));
    struct wd_selection_channel_hello_payload payload = {.session_id = 1, .connection_token = bad_hello ? 8u : 7u};
    memcpy(wd_buffer_data(hello) + WD_TCP_HEADER_WIRE_SIZE, &payload, sizeof(payload));
    raw_write(fd[0], tls, hello);
    if (!bad_hello)
    {
        while (wd_now_ns() < end && wd_security_auxiliary_state(server) != WD_SECURITY_AUX_READY)
        {
            rc = aux_step(server, &m);
            WD_TEST_CHECK(rc == 0 || rc == 2);
        }
        WD_TEST_CHECK(wd_security_auxiliary_current(server));
        /* Valid keyboard event on the wrong cryptographically bound channel. */
        raw_write(fd[0], tls, keyboard_frame());
    }
    rc = 0;
    while (wd_now_ns() < end && rc >= 0)
    {
        rc = aux_step(server, &m);
        WD_TEST_CHECK(rc != 1);
    }
    WD_TEST_CHECK(rc == -EPROTO && wd_security_auxiliary_fd(server) == -1);
    WD_TEST_CHECK(wd_security_control_state(p.server) == WD_SECURITY_CONTROL_ACTIVE);
    wd_security_binding_destroy(binding);
    wd_security_tls_destroy(tls);
    close(fd[0]);
    wd_security_auxiliary_destroy(server);
}
static void auxiliary(const struct fixture* f) {
    const unsigned char password[] = "password";
    struct pair         p          = connect_pair(f, password, sizeof(password) - 1u, &f->pin);
    ready(f, p);
    WD_TEST_CHECK(!wd_security_control_admit(p.client, wd_now_ns()) && !wd_security_control_admit(p.server, wd_now_ns()));
    struct wd_buffer* hello  = frame(WD_MSG_CLIENT_HELLO, sizeof(struct wd_client_hello_payload));
    struct paths      paths  = path_sockets(hello);
    struct wd_buffer* config = tile_config_frame(&paths, wd_security_probe_fallback_payload(), 1);
    queue(p.client, hello);
    deliver(f, p, p.client, p.server, hello, WD_MSG_CLIENT_HELLO);
    queue(p.server, config);
    deliver(f, p, p.server, p.client, config, WD_MSG_SERVER_CONFIG);
    wd_buffer_release(hello);
    wd_buffer_release(config);
    struct wd_security_keys* ck = wd_security_control_keys(p.client);
    struct wd_security_keys* sk = wd_security_control_keys(p.server);
    WD_TEST_CHECK(ck && sk);
    for (enum wd_security_channel_class ch = WD_SECURITY_CHANNEL_INPUT; ch <= WD_SECURITY_CHANNEL_SELECTION; ++ch)
    {
        WD_TEST_CHECK(!wd_security_keys_allow(ck, ch, 1) && !wd_security_keys_allow(sk, ch, 1));
    }
    /* A socket with an expired handshake deadline must not consume an
     * auxiliary binding or disturb the control owner. */
    struct aux_pair       expired = aux_connect(f, p, WD_SECURITY_CHANNEL_INPUT, 7);
    struct wd_tcp_message timeout_message;
    WD_TEST_CHECK(wd_security_auxiliary_step(expired.server, wd_security_auxiliary_deadline_ns(expired.server), &timeout_message) ==
                  -ETIMEDOUT);
    aux_destroy(expired);
    struct aux_pair   input     = aux_connect(f, p, WD_SECURITY_CHANNEL_INPUT, 7);
    struct aux_pair   selection = aux_connect(f, p, WD_SECURITY_CHANNEL_SELECTION, 7);
    struct wd_buffer* key       = keyboard_frame();
    WD_TEST_CHECK(wd_security_auxiliary_queue(input.client, key, wd_now_ns()) == -EACCES);
    aux_candidate(input);
    aux_candidate(selection);
    WD_TEST_CHECK(wd_security_auxiliary_queue(input.client, key, wd_now_ns()) == -EACCES);
    aux_finish(input);
    aux_finish(selection);
    WD_TEST_CHECK(!wd_security_auxiliary_current(input.client) && !wd_security_auxiliary_current(input.server));
    WD_TEST_CHECK(wd_security_auxiliary_queue(input.client, key, wd_now_ns()) == -EACCES);
    (void)path_handshake(f, p, &paths, WD_SECURITY_UDP_DOMAIN_MAIN, 0);
    uint64_t fallback = mtu_timeout(f, p, &paths);
    WD_TEST_CHECK(!wd_security_control_mark_active(p.client, fallback) && !wd_security_control_mark_active(p.server, fallback));
    WD_TEST_CHECK(wd_security_auxiliary_current(input.client) && wd_security_auxiliary_current(input.server));
    WD_TEST_CHECK(wd_security_auxiliary_queue(input.server, key, wd_now_ns()) == -EPROTO);
    WD_TEST_CHECK(wd_security_auxiliary_queue(selection.client, key, wd_now_ns()) == -EPROTO);
    WD_TEST_CHECK(!wd_security_auxiliary_queue(input.client, key, wd_now_ns()));
    aux_deliver(input, input.client, input.server, key, WD_MSG_KEYBOARD_KEY);
    struct wd_pointer_event_payload pointer = {.session_id          = 1,
                                               .connection_token    = 7,
                                               .client_timestamp_ns = 2,
                                               .input_sequence      = 2,
                                               .event_type          = WD_POINTER_EVENT_BUTTON,
                                               .button              = WD_INPUT_BUTTON_MIDDLE,
                                               .button_state        = WD_POINTER_BUTTON_PRESSED};
    struct wd_buffer*               mouse   = frame(WD_MSG_POINTER_EVENT, sizeof(pointer));
    memcpy(wd_buffer_data(mouse) + WD_TCP_HEADER_WIRE_SIZE, &pointer, sizeof(pointer));
    WD_TEST_CHECK(!wd_security_auxiliary_queue(input.client, mouse, wd_now_ns()));
    aux_deliver(input, input.client, input.server, mouse, WD_MSG_POINTER_EVENT);
    wd_buffer_release(mouse);
    struct wd_buffer* paste = frame(WD_MSG_PRIMARY_PASTE, sizeof(pointer));
    memcpy(wd_buffer_data(paste) + WD_TCP_HEADER_WIRE_SIZE, &pointer, sizeof(pointer));
    WD_TEST_CHECK(!wd_security_auxiliary_queue(selection.client, paste, wd_now_ns()));
    aux_deliver(selection, selection.client, selection.server, paste, WD_MSG_PRIMARY_PASTE);
    pointer.button_state = WD_POINTER_BUTTON_RELEASED;
    memcpy(wd_buffer_data(paste) + WD_TCP_HEADER_WIRE_SIZE, &pointer, sizeof(pointer));
    WD_TEST_CHECK(wd_security_auxiliary_queue(selection.client, paste, wd_now_ns()) == -EPROTO);
    wd_buffer_release(paste);
    /* Slow selection receiver does not affect input. A full-size clipboard
     * frame remains queued with its exact suffix while input progresses. */
    struct wd_buffer* clip = frame(WD_MSG_CLIPBOARD_SET, sizeof(struct wd_selection_payload_header) + WD_SELECTION_MAX_TEXT_BYTES);
    struct wd_selection_payload_header h = {
        .session_id = 1, .connection_token = 7, .mime_type = WD_SELECTION_MIME_TEXT_UTF8, .data_size = WD_SELECTION_MAX_TEXT_BYTES};
    memcpy(wd_buffer_data(clip) + WD_TCP_HEADER_WIRE_SIZE, &h, sizeof(h));
    WD_TEST_CHECK(wd_security_auxiliary_queue(input.client, clip, wd_now_ns()) == -EPROTO);
    WD_TEST_CHECK(!wd_security_auxiliary_queue(selection.server, clip, wd_now_ns()));
    for (unsigned int i = 0; i < 200; ++i)
    {
        struct wd_tcp_message m;
        int                   rc = aux_step(selection.server, &m);
        WD_TEST_CHECK(rc == 0 || rc == 2);
        if (!rc)
            break;
    }
    WD_TEST_CHECK(wd_security_auxiliary_queued(selection.server));
    WD_TEST_CHECK(wd_security_auxiliary_pending_ciphertext(selection.server) <=
                  WD_SECURITY_TLS_PENDING_BYTES / 2u + WD_SECURITY_TCP_IO_CHUNK_BYTES);
    WD_TEST_CHECK(!wd_security_auxiliary_queue(input.client, key, wd_now_ns()));
    aux_deliver(input, input.client, input.server, key, WD_MSG_KEYBOARD_KEY);
    aux_deliver(selection, selection.server, selection.client, clip, WD_MSG_CLIPBOARD_SET);
    /* Validate reverse direction, payload shape and old correlation tuple. */
    h.data_size--;
    memcpy(wd_buffer_data(clip) + WD_TCP_HEADER_WIRE_SIZE, &h, sizeof(h));
    WD_TEST_CHECK(wd_security_auxiliary_queue(selection.client, clip, wd_now_ns()) == -EPROTO);
    h.data_size++;
    h.connection_token++;
    memcpy(wd_buffer_data(clip) + WD_TCP_HEADER_WIRE_SIZE, &h, sizeof(h));
    WD_TEST_CHECK(wd_security_auxiliary_queue(selection.client, clip, wd_now_ns()) == -EPROTO);
    h.connection_token--;
    memcpy(wd_buffer_data(clip) + WD_TCP_HEADER_WIRE_SIZE, &h, sizeof(h));
    WD_TEST_CHECK(!wd_security_auxiliary_queue(selection.client, clip, wd_now_ns()));
    aux_deliver(selection, selection.client, selection.server, clip, WD_MSG_CLIPBOARD_SET);
    struct wd_buffer* request = frame(WD_MSG_CLIPBOARD_REQUEST, 0);
    WD_TEST_CHECK(wd_security_auxiliary_queue(selection.server, request, wd_now_ns()) == -EPROTO);
    WD_TEST_CHECK(!wd_security_auxiliary_queue(selection.client, request, wd_now_ns()));
    aux_deliver(selection, selection.client, selection.server, request, WD_MSG_CLIPBOARD_REQUEST);
    wd_buffer_release(request);
    /* A verified candidate cannot supersede an existing binding until its
     * explicit commit; a newer candidate then invalidates an older one. */
    struct aux_pair older = aux_connect(f, p, WD_SECURITY_CHANNEL_SELECTION, 7);
    aux_candidate(older);
    WD_TEST_CHECK(wd_security_auxiliary_current(selection.server));
    struct aux_pair newer = aux_connect(f, p, WD_SECURITY_CHANNEL_SELECTION, 7);
    aux_candidate(newer);
    WD_TEST_CHECK(wd_security_auxiliary_instance(newer.server) > wd_security_auxiliary_instance(older.server));
    aux_finish(newer);
    WD_TEST_CHECK(!wd_security_auxiliary_current(selection.server) && !wd_security_auxiliary_current(selection.client));
    WD_TEST_CHECK(wd_security_auxiliary_admit(older.server, wd_now_ns()) == -ESTALE);
    struct wd_tcp_message m;
    WD_TEST_CHECK(aux_step(selection.server, &m) < 0 && wd_security_auxiliary_fd(selection.server) == -1);
    WD_TEST_CHECK(wd_security_auxiliary_current(input.server));
    WD_TEST_CHECK(!wd_security_auxiliary_queue(newer.client, clip, wd_now_ns()));
    aux_deliver(newer, newer.client, newer.server, clip, WD_MSG_CLIPBOARD_SET);
    aux_injected(f, p, 1);
    WD_TEST_CHECK(wd_security_auxiliary_current(input.server));
    aux_injected(f, p, 0);
    WD_TEST_CHECK(wd_security_auxiliary_current(input.server));
    aux_destroy(newer);
    newer = aux_connect(f, p, WD_SECURITY_CHANNEL_SELECTION, 7);
    aux_candidate(newer);
    aux_finish(newer);
    /* Closing control revokes queued auxiliary work before another socket send. */
    WD_TEST_CHECK(!wd_security_auxiliary_queue(newer.server, clip, wd_now_ns()));
    wd_security_control_close(p.server);
    WD_TEST_CHECK(!wd_security_auxiliary_current(newer.server) && !wd_security_auxiliary_current(input.server));
    WD_TEST_CHECK(aux_step(newer.server, &m) == -EACCES && !wd_security_auxiliary_queued(newer.server));
    WD_TEST_CHECK(aux_step(input.server, &m) == -EACCES);
    wd_buffer_release(clip);
    wd_buffer_release(key);
    aux_destroy(older);
    aux_destroy(newer);
    aux_destroy(selection);
    aux_destroy(input);
    path_cleanup(paths);
    destroy_pair(p);
}
static void video_release(void* context, uint8_t* bytes, size_t size) {
    unsigned int* count = context;
    WD_TEST_CHECK(bytes && size);
    ++*count;
    free(bytes);
}
static struct wd_server_config_payload audio_negotiated(void) {
    return (struct wd_server_config_payload){.session_id          = 1,
                                             .connection_token    = 7,
                                             .capabilities        = WD_SERVER_CAP_AUDIO_STREAM,
                                             .media_clock_id      = 42,
                                             .audio_codec         = WD_AUDIO_CODEC_OPUS,
                                             .audio_transport     = WD_AUDIO_TRANSPORT_TCP,
                                             .audio_sample_rate   = WD_AUDIO_SAMPLE_RATE_DEFAULT,
                                             .audio_channels      = 2,
                                             .audio_frame_samples = WD_AUDIO_FRAME_SAMPLES_DEFAULT,
                                             .audio_bitrate       = WD_AUDIO_BITRATE_DEFAULT};
}
static struct wd_buffer* audio_config_frame(uint64_t epoch) {
    struct wd_audio_config_payload h = {.session_id          = 1,
                                        .connection_token    = 7,
                                        .audio_epoch         = epoch,
                                        .media_clock_id      = 42,
                                        .codec               = WD_AUDIO_CODEC_OPUS,
                                        .sample_rate         = WD_AUDIO_SAMPLE_RATE_DEFAULT,
                                        .channels            = 2,
                                        .frame_samples       = WD_AUDIO_FRAME_SAMPLES_DEFAULT,
                                        .codec_delay_samples = 120,
                                        .target_bitrate      = WD_AUDIO_BITRATE_DEFAULT};
    struct wd_buffer*              b = frame(WD_MSG_AUDIO_CONFIG, sizeof(h));
    memcpy(wd_buffer_data(b) + WD_TCP_HEADER_WIRE_SIZE, &h, sizeof(h));
    return b;
}
static struct wd_buffer* audio_packet_frame(uint64_t epoch, uint64_t sequence, uint64_t pts, uint16_t flags, uint32_t data_size) {
    struct wd_audio_packet_payload_header h = {.session_id       = 1,
                                               .connection_token = 7,
                                               .audio_epoch      = epoch,
                                               .media_clock_id   = 42,
                                               .sequence         = sequence,
                                               .pts_samples      = pts,
                                               .duration_samples = data_size ? WD_AUDIO_FRAME_SAMPLES_DEFAULT : 0,
                                               .flags            = flags,
                                               .data_size        = data_size};
    struct wd_buffer*                     b = frame(WD_MSG_AUDIO_PACKET, sizeof(h) + data_size);
    memcpy(wd_buffer_data(b) + WD_TCP_HEADER_WIRE_SIZE, &h, sizeof(h));
    return b;
}
/* An authenticated peer can bypass the sender's validation. Exercise the
 * actual receiving media owner with incorrect codec or epoch from raw server TLS. */
static void media_injected(const struct fixture* f, struct pair p, enum wd_security_channel_class channel) {
    int fd[2];
    sockets(fd);
    struct wd_security_auxiliary* client  = NULL;
    struct wd_security_tls*       tls     = NULL;
    struct wd_security_binding*   binding = NULL;
    uint64_t                      now = wd_now_ns(), end = now + 5u * WD_NSEC_PER_SEC;
    WD_TEST_CHECK(!wd_security_auxiliary_connect(&client, fd[0], channel, &f->pin, wd_security_control_keys(p.client), 1, 7, now));
    if (channel == WD_SECURITY_CHANNEL_AUDIO)
    {
        const struct wd_server_config_payload negotiated = audio_negotiated();
        WD_TEST_CHECK(!wd_security_auxiliary_set_audio_config(client, &negotiated));
    }
    else
        WD_TEST_CHECK(!wd_security_auxiliary_set_video_codec(client, WD_VIDEO_CODEC_H265));
    WD_TEST_CHECK(!wd_security_tls_accept(&tls, f->profile, now / WD_NSEC_PER_MSEC));
    int                   rc = -EAGAIN;
    struct wd_tcp_message m;
    while (wd_now_ns() < end && rc != 1)
    {
        int c = aux_step(client, &m);
        WD_TEST_CHECK(c == 0 || c == 2);
        raw_feed(fd[1], tls);
        rc = wd_security_tls_handshake(tls, wd_now_ns() / WD_NSEC_PER_MSEC);
        WD_TEST_CHECK(rc == -EAGAIN || rc == 1);
        raw_flush(fd[1], tls);
    }
    WD_TEST_CHECK(rc == 1 && wd_security_tls_channel(tls) == channel);
    WD_TEST_CHECK(!wd_security_binding_create(&binding, wd_security_control_keys(p.server), tls, wd_now_ns() / WD_NSEC_PER_MSEC));
    rc = -EAGAIN;
    while (wd_now_ns() < end && rc != 1)
    {
        int c = aux_step(client, &m);
        WD_TEST_CHECK(c == 0 || c == 2);
        if (wd_security_auxiliary_state(client) == WD_SECURITY_AUX_CANDIDATE)
            WD_TEST_CHECK(!wd_security_auxiliary_admit(client, wd_now_ns()));
        raw_feed(fd[1], tls);
        rc = wd_security_binding_step(binding, wd_now_ns() / WD_NSEC_PER_MSEC);
        WD_TEST_CHECK(rc >= 0 || rc == -EAGAIN);
        if (rc == 2)
            WD_TEST_CHECK(!wd_security_binding_commit(binding, wd_now_ns() / WD_NSEC_PER_MSEC));
        raw_flush(fd[1], tls);
    }
    WD_TEST_CHECK(rc == 1);
    unsigned char hello[WD_TCP_HEADER_WIRE_SIZE + sizeof(struct wd_video_channel_hello_payload)];
    size_t        received = 0;
    while (wd_now_ns() < end && received < sizeof(hello))
    {
        int c = aux_step(client, &m);
        WD_TEST_CHECK(c == 0 || c == 2);
        if (wd_security_auxiliary_state(client) == WD_SECURITY_AUX_CANDIDATE)
            WD_TEST_CHECK(!wd_security_auxiliary_admit(client, wd_now_ns()));
        raw_feed(fd[1], tls);
        ssize_t n = wd_security_tls_read(tls, hello + received, sizeof(hello) - received);
        WD_TEST_CHECK(n > 0 || n == -EAGAIN);
        if (n > 0)
            received += (size_t)n;
    }
    WD_TEST_CHECK(received == sizeof(hello) && wd_security_auxiliary_current(client));
    struct wd_tcp_header wire;
    WD_TEST_CHECK(wd_tcp_header_decode(hello, &wire) &&
                  wire.message_type == (channel == WD_SECURITY_CHANNEL_AUDIO ? WD_MSG_AUDIO_CHANNEL_HELLO : WD_MSG_VIDEO_CHANNEL_HELLO));
    struct wd_video_frame_payload_header h = {.session_id       = 1,
                                              .connection_token = 7,
                                              .content_epoch    = 2,
                                              .codec            = WD_VIDEO_CODEC_H264,
                                              .flags            = WD_VIDEO_FRAME_END_OF_STREAM,
                                              .width            = 800,
                                              .height           = 600,
                                              .coded_width      = 800,
                                              .coded_height     = 600};
    struct wd_buffer*                    wrong;
    if (channel == WD_SECURITY_CHANNEL_AUDIO)
    {
        raw_write(fd[1], tls, audio_config_frame(4));
        rc = 0;
        while (wd_now_ns() < end && rc != 1)
        {
            rc = aux_step(client, &m);
            WD_TEST_CHECK(rc >= 0);
        }
        WD_TEST_CHECK(rc == 1 && m.message_type == WD_MSG_AUDIO_CONFIG);
        wd_tcp_message_release(&m);
        /* The wire sender bypasses local validation and uses an old epoch. */
        wrong = audio_packet_frame(3, 1, 0, 0, 32);
    }
    else
    {
        wrong = frame(WD_MSG_VIDEO_FRAME, sizeof(h));
        memcpy(wd_buffer_data(wrong) + WD_TCP_HEADER_WIRE_SIZE, &h, sizeof(h));
    }
    raw_write(fd[1], tls, wrong);
    rc = 0;
    while (wd_now_ns() < end && rc >= 0)
    {
        rc = aux_step(client, &m);
        WD_TEST_CHECK(rc != 1);
    }
    WD_TEST_CHECK(rc == -EPROTO && wd_security_auxiliary_fd(client) == -1);
    WD_TEST_CHECK(wd_security_control_state(p.client) == WD_SECURITY_CONTROL_ACTIVE);
    wd_security_binding_destroy(binding);
    wd_security_tls_destroy(tls);
    close(fd[1]);
    wd_security_auxiliary_destroy(client);
}
static struct aux_pair audio_connect(const struct fixture* f, struct pair p) {
    struct aux_pair                 a          = aux_connect(f, p, WD_SECURITY_CHANNEL_AUDIO, 7);
    struct wd_server_config_payload negotiated = audio_negotiated();
    negotiated.audio_codec                     = 0;
    WD_TEST_CHECK(wd_security_auxiliary_set_audio_config(a.client, &negotiated) == -EINVAL);
    negotiated = audio_negotiated();
    WD_TEST_CHECK(!wd_security_auxiliary_set_audio_config(a.client, &negotiated));
    WD_TEST_CHECK(!wd_security_auxiliary_set_audio_config(a.server, &negotiated));
    WD_TEST_CHECK(wd_security_auxiliary_set_audio_config(a.server, &negotiated) == -EINVAL);
    aux_candidate(a);
    aux_finish(a);
    return a;
}
static struct aux_pair audio(const struct fixture* f, struct pair p, struct aux_pair input, struct aux_pair a) {
    struct wd_buffer* config = audio_config_frame(1);
    struct wd_buffer* data   = audio_packet_frame(1, 1, 0, 0, 32);
    WD_TEST_CHECK(wd_security_auxiliary_queue(a.server, data, wd_now_ns()) == -EPROTO);
    WD_TEST_CHECK(wd_security_auxiliary_queue(a.client, config, wd_now_ns()) == -EPROTO);
    WD_TEST_CHECK(wd_security_auxiliary_queue(input.server, config, wd_now_ns()) == -EPROTO);
    struct wd_audio_config_payload ac;
    memcpy(&ac, wd_buffer_const_data(config) + WD_TCP_HEADER_WIRE_SIZE, sizeof(ac));
    ac.media_clock_id++;
    memcpy(wd_buffer_data(config) + WD_TCP_HEADER_WIRE_SIZE, &ac, sizeof(ac));
    WD_TEST_CHECK(wd_security_auxiliary_queue(a.server, config, wd_now_ns()) == -EPROTO);
    ac.media_clock_id--;
    memcpy(wd_buffer_data(config) + WD_TCP_HEADER_WIRE_SIZE, &ac, sizeof(ac));
    WD_TEST_CHECK(!wd_security_auxiliary_queue(a.server, config, wd_now_ns()));
    WD_TEST_CHECK(wd_security_auxiliary_cancel_audio(a.server) == -EBUSY);
    WD_TEST_CHECK(wd_security_auxiliary_queue(a.server, data, wd_now_ns()) == -EAGAIN);
    aux_deliver(a, a.server, a.client, config, WD_MSG_AUDIO_CONFIG);
    struct wd_audio_packet_payload_header h;
    memcpy(&h, wd_buffer_const_data(data) + WD_TCP_HEADER_WIRE_SIZE, sizeof(h));
    h.audio_epoch++;
    memcpy(wd_buffer_data(data) + WD_TCP_HEADER_WIRE_SIZE, &h, sizeof(h));
    WD_TEST_CHECK(wd_security_auxiliary_queue(a.server, data, wd_now_ns()) == -EPROTO);
    h.audio_epoch--;
    h.pts_samples = UINT64_MAX;
    memcpy(wd_buffer_data(data) + WD_TCP_HEADER_WIRE_SIZE, &h, sizeof(h));
    WD_TEST_CHECK(wd_security_auxiliary_queue(a.server, data, wd_now_ns()) == -EPROTO);
    h.pts_samples      = 0;
    h.duration_samples = 120;
    memcpy(wd_buffer_data(data) + WD_TCP_HEADER_WIRE_SIZE, &h, sizeof(h));
    WD_TEST_CHECK(wd_security_auxiliary_queue(a.server, data, wd_now_ns()) == -EPROTO);
    h.duration_samples = WD_AUDIO_FRAME_SAMPLES_DEFAULT;
    h.connection_token++;
    memcpy(wd_buffer_data(data) + WD_TCP_HEADER_WIRE_SIZE, &h, sizeof(h));
    WD_TEST_CHECK(wd_security_auxiliary_queue(a.server, data, wd_now_ns()) == -EPROTO);
    h.connection_token--;
    memcpy(wd_buffer_data(data) + WD_TCP_HEADER_WIRE_SIZE, &h, sizeof(h));
    WD_TEST_CHECK(!wd_security_auxiliary_queue(a.server, data, wd_now_ns()));
    WD_TEST_CHECK(wd_security_auxiliary_cancel_audio(a.server) == 1);
    wd_buffer_release(data);
    /* Maximum-sized packet crosses a TLS record boundary. The receiver is
     * deliberately unserviced until input has progressed independently. */
    data = audio_packet_frame(1, 2, WD_AUDIO_FRAME_SAMPLES_DEFAULT, WD_AUDIO_PACKET_DISCONTINUITY, WD_AUDIO_PACKET_MAX_PAYLOAD_BYTES);
    unsigned int   released = 0;
    size_t         size     = wd_buffer_size(data);
    unsigned char* bytes    = malloc(size);
    WD_TEST_CHECK(bytes);
    memcpy(bytes, wd_buffer_const_data(data), size);
    struct wd_buffer* owned = wd_buffer_wrap(bytes, size, video_release, &released);
    WD_TEST_CHECK(owned);
    WD_TEST_CHECK(!wd_security_auxiliary_queue(a.server, owned, wd_now_ns()));
    wd_buffer_release(owned);
    WD_TEST_CHECK(!released);
    struct wd_tcp_message m;
    WD_TEST_CHECK(aux_step(a.server, &m) == 2 && wd_security_auxiliary_queued(a.server));
    WD_TEST_CHECK(wd_security_auxiliary_cancel_audio(a.server) == -EBUSY && !released);
    struct wd_buffer* key = keyboard_frame();
    WD_TEST_CHECK(!wd_security_auxiliary_queue(input.client, key, wd_now_ns()));
    aux_deliver(input, input.client, input.server, key, WD_MSG_KEYBOARD_KEY);
    wd_buffer_release(key);
    aux_deliver(a, a.server, a.client, data, WD_MSG_AUDIO_PACKET);
    WD_TEST_CHECK(released == 1);
    /* Fill socket/BIO capacity with bounded test traffic, without servicing
     * the receiver. The production owner still holds only one plaintext slot. */
    struct wd_buffer* burst[64] = {0};
    size_t            count     = 0;
    while (count < sizeof(burst) / sizeof(burst[0]))
    {
        burst[count] =
            audio_packet_frame(1, 3u + count, (2u + count) * WD_AUDIO_FRAME_SAMPLES_DEFAULT, 0, WD_AUDIO_PACKET_MAX_PAYLOAD_BYTES);
        WD_TEST_CHECK(!wd_security_auxiliary_queue(a.server, burst[count++], wd_now_ns()));
        for (unsigned int i = 0; i < 64; ++i)
        {
            int rc = aux_step(a.server, &m);
            WD_TEST_CHECK(rc == 0 || rc == 2);
            if (!rc || !wd_security_auxiliary_queued(a.server))
                break;
        }
        if (wd_security_auxiliary_queued(a.server))
            break;
    }
    WD_TEST_CHECK(wd_security_auxiliary_queued(a.server));
    WD_TEST_CHECK(wd_security_auxiliary_pending_ciphertext(a.server) <=
                  WD_SECURITY_TLS_PENDING_BYTES / 2u + WD_SECURITY_TCP_IO_CHUNK_BYTES);
    key = keyboard_frame();
    WD_TEST_CHECK(!wd_security_auxiliary_queue(input.client, key, wd_now_ns()));
    aux_deliver(input, input.client, input.server, key, WD_MSG_KEYBOARD_KEY);
    wd_buffer_release(key);
    size_t   received = 0;
    uint64_t deadline = wd_now_ns() + 8u * WD_NSEC_PER_SEC;
    while (wd_now_ns() < deadline && (received < count || wd_security_auxiliary_pending_ciphertext(a.server)))
    {
        int sr = aux_step(a.server, &m);
        WD_TEST_CHECK(sr == 0 || sr == 2);
        int cr = aux_step(a.client, &m);
        WD_TEST_CHECK(cr >= 0);
        if (cr == 1)
        {
            WD_TEST_CHECK(received < count && m.message_type == WD_MSG_AUDIO_PACKET &&
                          m.payload_size == wd_buffer_size(burst[received]) - WD_TCP_HEADER_WIRE_SIZE &&
                          !memcmp(m.payload, wd_buffer_const_data(burst[received]) + WD_TCP_HEADER_WIRE_SIZE, m.payload_size));
            wd_tcp_message_release(&m);
            ++received;
        }
        if (!sr && !cr)
            aux_wait(a);
    }
    WD_TEST_CHECK(received == count && !wd_security_auxiliary_queued(a.server) && !wd_security_auxiliary_pending_ciphertext(a.server));
    for (size_t i = 0; i < count; ++i)
        wd_buffer_release(burst[i]);
    struct wd_buffer* eos =
        audio_packet_frame(1, 3u + count, (2u + count) * WD_AUDIO_FRAME_SAMPLES_DEFAULT, WD_AUDIO_PACKET_END_OF_STREAM, 0);
    WD_TEST_CHECK(!wd_security_auxiliary_queue(a.server, eos, wd_now_ns()));
    WD_TEST_CHECK(wd_security_auxiliary_cancel_audio(a.server) == -EBUSY);
    aux_deliver(a, a.server, a.client, eos, WD_MSG_AUDIO_PACKET);
    wd_buffer_release(eos);
    wd_buffer_release(config);
    wd_buffer_release(data);
    /* Replacement starts with no configured epoch, even if the legacy
     * session and clock are unchanged. The previous channel is revoked. */
    struct aux_pair replacement = audio_connect(f, p);
    WD_TEST_CHECK(!wd_security_auxiliary_current(a.server) && wd_security_auxiliary_current(input.server));
    WD_TEST_CHECK(aux_step(a.server, &m) == -EACCES);
    aux_destroy(a);
    data = audio_packet_frame(1, 4, 0, 0, 32);
    WD_TEST_CHECK(wd_security_auxiliary_queue(replacement.server, data, wd_now_ns()) == -EPROTO);
    wd_buffer_release(data);
    media_injected(f, p, WD_SECURITY_CHANNEL_AUDIO);
    WD_TEST_CHECK(!wd_security_auxiliary_current(replacement.server) && wd_security_auxiliary_current(input.server));
    aux_destroy(replacement);
    replacement = audio_connect(f, p);
    config      = audio_config_frame(2);
    WD_TEST_CHECK(!wd_security_auxiliary_queue(replacement.server, config, wd_now_ns()));
    aux_deliver(replacement, replacement.server, replacement.client, config, WD_MSG_AUDIO_CONFIG);
    wd_buffer_release(config);
    data = audio_packet_frame(2, 1, 0, 0, 32);
    WD_TEST_CHECK(!wd_security_auxiliary_queue(replacement.server, data, wd_now_ns()));
    wd_buffer_release(data);
    return replacement;
}
static void video(const struct fixture* f) {
    const unsigned char password[] = "password";
    struct pair         p          = connect_pair(f, password, sizeof(password) - 1u, &f->pin);
    ready(f, p);
    WD_TEST_CHECK(!wd_security_control_admit(p.client, wd_now_ns()) && !wd_security_control_admit(p.server, wd_now_ns()));
    struct wd_buffer* hello  = frame(WD_MSG_CLIENT_HELLO, sizeof(struct wd_client_hello_payload));
    struct paths      paths  = path_sockets(hello);
    struct wd_buffer* config = tile_config_frame(&paths, wd_security_probe_fallback_payload(), 1);
    queue(p.client, hello);
    deliver(f, p, p.client, p.server, hello, WD_MSG_CLIENT_HELLO);
    queue(p.server, config);
    deliver(f, p, p.server, p.client, config, WD_MSG_SERVER_CONFIG);
    wd_buffer_release(hello);
    wd_buffer_release(config);
    struct wd_security_keys *ck = wd_security_control_keys(p.client), *sk = wd_security_control_keys(p.server);
    WD_TEST_CHECK(!wd_security_keys_allow(ck, WD_SECURITY_CHANNEL_VIDEO, 1) && !wd_security_keys_allow(sk, WD_SECURITY_CHANNEL_VIDEO, 1));
    WD_TEST_CHECK(!wd_security_keys_allow(ck, WD_SECURITY_CHANNEL_INPUT, 1) && !wd_security_keys_allow(sk, WD_SECURITY_CHANNEL_INPUT, 1));
    WD_TEST_CHECK(!wd_security_keys_allow(ck, WD_SECURITY_CHANNEL_AUDIO, 1) && !wd_security_keys_allow(sk, WD_SECURITY_CHANNEL_AUDIO, 1));
    struct aux_pair   a            = audio_connect(f, p);
    struct wd_buffer* audio_config = audio_config_frame(1);
    WD_TEST_CHECK(wd_security_auxiliary_queue(a.server, audio_config, wd_now_ns()) == -EACCES);
    wd_buffer_release(audio_config);
    struct aux_pair v = aux_connect(f, p, WD_SECURITY_CHANNEL_VIDEO, 7);
    WD_TEST_CHECK(wd_security_auxiliary_set_video_codec(v.client, WD_VIDEO_CODEC_MASK) == -EINVAL);
    WD_TEST_CHECK(!wd_security_auxiliary_set_video_codec(v.client, WD_VIDEO_CODEC_H265));
    WD_TEST_CHECK(!wd_security_auxiliary_set_video_codec(v.server, WD_VIDEO_CODEC_H265));
    WD_TEST_CHECK(wd_security_auxiliary_set_video_codec(v.server, WD_VIDEO_CODEC_H264) == -EINVAL);
    aux_candidate(v);
    aux_finish(v);
    struct aux_pair input = aux_connect(f, p, WD_SECURITY_CHANNEL_INPUT, 7);
    aux_candidate(input);
    aux_finish(input);
    struct wd_video_frame_payload_header h        = {.session_id       = 1,
                                                     .connection_token = 7,
                                                     .content_epoch    = 1,
                                                     .codec            = WD_VIDEO_CODEC_H265,
                                                     .flags            = WD_VIDEO_FRAME_KEYFRAME | WD_VIDEO_FRAME_CONFIG,
                                                     .frame_id         = 1,
                                                     .width            = 800,
                                                     .height           = 600,
                                                     .coded_width      = 800,
                                                     .coded_height     = 608,
                                                     .data_size        = 1024u * 1024u};
    unsigned int                         released = 0;
    uint8_t*                             data     = malloc(h.data_size + 13u);
    WD_TEST_CHECK(data);
    for (size_t i = 0; i < h.data_size + 13u; ++i)
        data[i] = (uint8_t)(i * 17u);
    struct wd_buffer* packet = wd_buffer_wrap(data, h.data_size + 13u, video_release, &released);
    WD_TEST_CHECK(packet);
    WD_TEST_CHECK(wd_security_auxiliary_queue_video(v.server, &h, packet, 13u, wd_now_ns()) == -EACCES);
    (void)path_handshake(f, p, &paths, WD_SECURITY_UDP_DOMAIN_MAIN, 0);
    WD_TEST_CHECK(!wd_security_control_mark_active(p.client, wd_now_ns()) && !wd_security_control_mark_active(p.server, wd_now_ns()));
    a = audio(f, p, input, a);
    WD_TEST_CHECK(wd_security_auxiliary_queue_video(v.client, &h, packet, 13u, wd_now_ns()) == -EACCES);
    WD_TEST_CHECK(wd_security_auxiliary_queue_video(input.server, &h, packet, 13u, wd_now_ns()) == -EACCES);
    h.codec = WD_VIDEO_CODEC_H264;
    WD_TEST_CHECK(wd_security_auxiliary_queue_video(v.server, &h, packet, 13u, wd_now_ns()) == -EPROTO);
    h.codec = WD_VIDEO_CODEC_H265;
    h.connection_token++;
    WD_TEST_CHECK(wd_security_auxiliary_queue_video(v.server, &h, packet, 13u, wd_now_ns()) == -EPROTO);
    h.connection_token--;
    h.coded_width = WD_MAX_VIDEO_CODED_WIDTH + 1u;
    WD_TEST_CHECK(wd_security_auxiliary_queue_video(v.server, &h, packet, 13u, wd_now_ns()) == -EPROTO);
    h.coded_width = 800;
    WD_TEST_CHECK(wd_security_auxiliary_queue_video(v.server, &h, packet, 14u, wd_now_ns()) == -EPROTO);
    WD_TEST_CHECK(!wd_security_auxiliary_queue_video(v.server, &h, packet, 13u, wd_now_ns()));
    WD_TEST_CHECK(wd_security_auxiliary_cancel_video(v.server) == 1 && !wd_security_auxiliary_queued(v.server) && !released);
    WD_TEST_CHECK(!wd_security_auxiliary_queue_video(v.server, &h, packet, 13u, wd_now_ns()));
    struct wd_buffer* expected = frame(WD_MSG_VIDEO_FRAME, sizeof(h) + h.data_size);
    memcpy(wd_buffer_data(expected) + WD_TCP_HEADER_WIRE_SIZE, &h, sizeof(h));
    memcpy(wd_buffer_data(expected) + WD_TCP_HEADER_WIRE_SIZE + sizeof(h), data + 13u, h.data_size);
    wd_buffer_release(packet);
    WD_TEST_CHECK(!released);
    WD_TEST_CHECK(wd_security_auxiliary_queue(v.server, expected, wd_now_ns()) == -EAGAIN);
    /* Stop servicing the video receiver; the sender must retain its exact
     * packet and cannot cancel the committed prefix. Input stays independent. */
    for (unsigned int i = 0; i < 256; ++i)
    {
        struct wd_tcp_message m;
        int                   rc = aux_step(v.server, &m);
        WD_TEST_CHECK(rc == 0 || rc == 2);
        if (!rc)
            break;
    }
    WD_TEST_CHECK(wd_security_auxiliary_queued(v.server) && !released);
    WD_TEST_CHECK(wd_security_auxiliary_cancel_video(v.server) == -EBUSY);
    WD_TEST_CHECK(wd_security_auxiliary_pending_ciphertext(v.server) <=
                  WD_SECURITY_TLS_PENDING_BYTES / 2u + WD_SECURITY_TCP_IO_CHUNK_BYTES);
    struct wd_buffer* key = keyboard_frame();
    WD_TEST_CHECK(!wd_security_auxiliary_queue(input.client, key, wd_now_ns()));
    aux_deliver(input, input.client, input.server, key, WD_MSG_KEYBOARD_KEY);
    wd_buffer_release(key);
    aux_deliver(v, v.server, v.client, expected, WD_MSG_VIDEO_FRAME);
    WD_TEST_CHECK(released == 1 && wd_security_auxiliary_cancel_video(v.server) == 0);
    /* Control frame preserves ordering on the same TLS stream. */
    h.content_epoch++;
    h.flags               = WD_VIDEO_FRAME_END_OF_STREAM | WD_VIDEO_FRAME_RESIZE;
    h.data_size           = 0;
    h.frame_id            = 0;
    h.coded_height        = h.height;
    struct wd_buffer* eos = frame(WD_MSG_VIDEO_FRAME, sizeof(h));
    memcpy(wd_buffer_data(eos) + WD_TCP_HEADER_WIRE_SIZE, &h, sizeof(h));
    WD_TEST_CHECK(!wd_security_auxiliary_queue_video(v.server, &h, NULL, 0, wd_now_ns()));
    aux_deliver(v, v.server, v.client, eos, WD_MSG_VIDEO_FRAME);
    /* An independent replacement with the same codec gets a new binding. */
    struct aux_pair replacement = aux_connect(f, p, WD_SECURITY_CHANNEL_VIDEO, 7);
    WD_TEST_CHECK(!wd_security_auxiliary_set_video_codec(replacement.client, WD_VIDEO_CODEC_H265));
    WD_TEST_CHECK(!wd_security_auxiliary_set_video_codec(replacement.server, WD_VIDEO_CODEC_H265));
    aux_candidate(replacement);
    WD_TEST_CHECK(wd_security_auxiliary_current(v.server));
    aux_finish(replacement);
    WD_TEST_CHECK(!wd_security_auxiliary_current(v.server));
    WD_TEST_CHECK(wd_security_auxiliary_current(input.server));
    media_injected(f, p, WD_SECURITY_CHANNEL_VIDEO);
    WD_TEST_CHECK(!wd_security_auxiliary_current(replacement.server) && wd_security_auxiliary_current(input.server));
    aux_destroy(replacement);
    replacement = aux_connect(f, p, WD_SECURITY_CHANNEL_VIDEO, 7);
    WD_TEST_CHECK(!wd_security_auxiliary_set_video_codec(replacement.client, WD_VIDEO_CODEC_H265));
    WD_TEST_CHECK(!wd_security_auxiliary_set_video_codec(replacement.server, WD_VIDEO_CODEC_H265));
    aux_candidate(replacement);
    aux_finish(replacement);
    WD_TEST_CHECK(!wd_security_auxiliary_queue(replacement.server, expected, wd_now_ns()));
    wd_security_control_close(p.server);
    struct wd_tcp_message m;
    WD_TEST_CHECK(aux_step(replacement.server, &m) == -EACCES && !wd_security_auxiliary_queued(replacement.server));
    WD_TEST_CHECK(aux_step(a.server, &m) == -EACCES && !wd_security_auxiliary_queued(a.server));
    aux_destroy(a);
    wd_buffer_release(expected);
    wd_buffer_release(eos);
    aux_destroy(replacement);
    aux_destroy(v);
    aux_destroy(input);
    WD_TEST_CHECK(!wd_security_path_ready(paths.server));
    path_cleanup(paths);
    destroy_pair(p);
}
struct retirement_log {
    unsigned int controls, input, pending, paths, selection;
};
static void retired(void* context, wd_security_handle handle, enum wd_security_owner_kind kind, enum wd_security_channel_class channel,
                    int committed) {
    struct retirement_log* log = context;
    WD_TEST_CHECK(handle);
    if (!committed)
    {
        ++log->pending;
        return;
    }
    if (kind == WD_SECURITY_OWNER_CONTROL)
        ++log->controls;
    if (kind == WD_SECURITY_OWNER_PATH)
        ++log->paths;
    if (kind == WD_SECURITY_OWNER_AUXILIARY && channel == WD_SECURITY_CHANNEL_INPUT)
        ++log->input;
    if (kind == WD_SECURITY_OWNER_AUXILIARY && channel == WD_SECURITY_CHANNEL_SELECTION)
        ++log->selection;
}
struct registry_pair {
    struct wd_security_session_registry *client, *server;
    wd_security_handle                   c, s;
};
static struct registry_pair track_pair(struct registry_pair r, struct pair p) {
    WD_TEST_CHECK(!wd_security_session_track_control(r.client, p.client, &r.c));
    WD_TEST_CHECK(!wd_security_session_track_control(r.server, p.server, &r.s));
    return r;
}
static struct registry_pair bind_registered(const struct fixture* f, struct registry_pair r, struct pair p,
                                            enum wd_security_channel_class ch) {
    struct aux_pair      a = aux_connect(f, p, ch, 7);
    struct registry_pair h = r;
    WD_TEST_CHECK(!wd_security_session_track_auxiliary(r.client, r.c, a.client, &h.c));
    WD_TEST_CHECK(!wd_security_session_track_auxiliary(r.server, r.s, a.server, &h.s));
    aux_candidate(a);
    WD_TEST_CHECK(!wd_security_session_commit(r.server, h.s, wd_now_ns()));
    uint64_t end = wd_now_ns() + 5u * WD_NSEC_PER_SEC;
    while (wd_now_ns() < end)
    {
        struct wd_tcp_message m;
        int                   c      = wd_security_session_step(r.client, h.c, wd_now_ns(), &m);
        int                   server = wd_security_session_step(r.server, h.s, wd_now_ns(), &m);
        WD_TEST_CHECK((c == 0 || c == 2) && (server == 0 || server == 2));
        if (wd_security_auxiliary_state(a.client) == WD_SECURITY_AUX_CANDIDATE)
        {
            WD_TEST_CHECK(!wd_security_session_commit(r.client, h.c, wd_now_ns()));
            c = 2;
        }
        if (wd_security_auxiliary_state(a.client) == WD_SECURITY_AUX_READY &&
            wd_security_auxiliary_state(a.server) == WD_SECURITY_AUX_READY)
            return h;
        if (!c && !server)
            aux_wait(a);
    }
    WD_TEST_CHECK(0);
    return h;
}
static struct registry_pair bootstrap_registered(const struct fixture* f, struct registry_pair r, struct pair p, struct paths* paths,
                                                 struct registry_pair* input, struct registry_pair* selection) {
    struct wd_buffer*  hello = frame(WD_MSG_CLIENT_HELLO, sizeof(struct wd_client_hello_payload));
    struct wd_endpoint address;
    socklen_t          length = sizeof(address);
    WD_TEST_CHECK(!getsockname(paths->client_fd, (struct sockaddr*)&address, &length));
    struct wd_client_hello_payload payload;
    memcpy(&payload, wd_buffer_const_data(hello) + WD_TCP_HEADER_WIRE_SIZE, sizeof(payload));
    payload.client_udp_port = ntohs(address.sin_port);
    memcpy(wd_buffer_data(hello) + WD_TCP_HEADER_WIRE_SIZE, &payload, sizeof(payload));
    struct wd_buffer* cfg = tile_config_frame(paths, wd_security_probe_fallback_payload(), 1);
    queue(p.client, hello);
    deliver(f, p, p.client, p.server, hello, WD_MSG_CLIENT_HELLO);
    queue(p.server, cfg);
    deliver(f, p, p.server, p.client, cfg, WD_MSG_SERVER_CONFIG);
    wd_buffer_release(hello);
    wd_buffer_release(cfg);
    for (enum wd_security_channel_class ch = WD_SECURITY_CHANNEL_INPUT; ch <= WD_SECURITY_CHANNEL_SELECTION; ++ch)
    {
        WD_TEST_CHECK(!wd_security_keys_allow(wd_security_control_keys(p.client), ch, 1));
        WD_TEST_CHECK(!wd_security_keys_allow(wd_security_control_keys(p.server), ch, 1));
    }
    paths->client = paths->server = NULL;
    (void)path_handshake(f, p, paths, WD_SECURITY_UDP_DOMAIN_MAIN, 0);
    struct registry_pair h = r;
    WD_TEST_CHECK(!wd_security_session_track_path(r.client, r.c, paths->client, &h.c));
    WD_TEST_CHECK(!wd_security_session_track_path(r.server, r.s, paths->server, &h.s));
    WD_TEST_CHECK(wd_security_session_mark_active(r.server, r.s, wd_now_ns()) == -EACCES);
    *input = bind_registered(f, r, p, WD_SECURITY_CHANNEL_INPUT);
    WD_TEST_CHECK(wd_security_session_mark_active(r.server, r.s, wd_now_ns()) == -EACCES);
    *selection = bind_registered(f, r, p, WD_SECURITY_CHANNEL_SELECTION);
    WD_TEST_CHECK(!wd_security_session_mark_active(r.server, r.s, wd_now_ns()));
    WD_TEST_CHECK(!wd_security_session_mark_active(r.client, r.c, wd_now_ns()));
    WD_TEST_CHECK(wd_security_session_dispatchable(r.server, input->s));
    ack_config(f, p, 1);
    return h;
}
/* Exhaust the pending registry with silent/partial TCP handshakes while
 * a fully activated session is still carrying input and encrypted tiles.
 * The registry is not the production listener: per-source accept limits
 * remain a separate admission responsibility. */
static void pending_handshake_pressure(const struct fixture* original, const struct wd_security_credential* credential) {
    struct fixture f = *original;
    WD_TEST_CHECK(!wd_security_auth_pool_create(&f.pool, f.backend, credential));
    struct retirement_log client_log = {0}, server_log = {0};
    struct registry_pair  r = {0};
    WD_TEST_CHECK(!wd_security_session_registry_create(&r.client, retired, &client_log));
    WD_TEST_CHECK(!wd_security_session_registry_create(&r.server, retired, &server_log));
    const unsigned char pw[] = "password";
    struct pair         p    = connect_pair(&f, pw, sizeof(pw) - 1u, &f.pin);
    r                        = track_pair(r, p);
    ready(&f, p);
    WD_TEST_CHECK(!wd_security_session_commit(r.client, r.c, wd_now_ns()));
    WD_TEST_CHECK(!wd_security_session_commit(r.server, r.s, wd_now_ns()));
    struct wd_buffer* dummy = frame(WD_MSG_CLIENT_HELLO, sizeof(struct wd_client_hello_payload));
    struct paths      paths = path_sockets(dummy);
    wd_buffer_release(dummy);
    struct registry_pair            input, selection;
    struct registry_pair            path = bootstrap_registered(&f, r, p, &paths, &input, &selection);
    struct wd_security_auth_metrics before, after;
    wd_security_auth_pool_get_metrics(f.pool, &before);
    wd_security_handle handles[WD_SECURITY_PENDING_CONNECTIONS];
    int                peers[WD_SECURITY_PENDING_CONNECTIONS];
    uint64_t           deadlines[WD_SECURITY_PENDING_CONNECTIONS];
    for (size_t i = 0; i < WD_SECURITY_PENDING_CONNECTIONS; ++i)
    {
        int fd[2];
        sockets(fd);
        peers[i]                              = fd[0];
        struct wd_security_control* candidate = NULL;
        uint64_t                    now       = wd_now_ns();
        WD_TEST_CHECK(!wd_security_control_accept(&candidate, fd[1], f.backend, f.profile, f.pool, now));
        WD_TEST_CHECK(!wd_security_session_track_control(r.server, candidate, &handles[i]));
        deadlines[i] = wd_security_control_deadline_ns(candidate);
        if (i & 1u)
        {
            const unsigned char prefix[] = {0x16, 0x03, 0x01};
            WD_TEST_CHECK(wd_send_all(fd[0], prefix, sizeof(prefix)));
        }
        struct wd_tcp_message m;
        int                   rc = wd_security_session_step(r.server, handles[i], now, &m);
        WD_TEST_CHECK(rc == 0 || rc == 2);
        WD_TEST_CHECK(wd_security_control_deadline_ns(candidate) == deadlines[i]);
        WD_TEST_CHECK(wd_security_session_commit(r.server, handles[i], now) == -EACCES);
        WD_TEST_CHECK(!wd_security_session_dispatchable(r.server, handles[i]));
    }
    struct pair        overflow        = connect_pair(&f, pw, sizeof(pw) - 1u, &f.pin);
    wd_security_handle rejected_handle = 1;
    WD_TEST_CHECK(wd_security_session_track_control(r.server, overflow.server, &rejected_handle) == -ENOSPC && !rejected_handle);
    destroy_pair(overflow);
    struct wd_security_session_metrics metrics;
    wd_security_session_get_metrics(r.server, &metrics);
    WD_TEST_CHECK(metrics.pending == WD_SECURITY_PENDING_CONNECTIONS && metrics.active_control == 1 && metrics.capacity_rejections == 1);
    struct aux_pair   active_input = {.client = wd_security_session_auxiliary(r.client, input.c),
                                      .server = wd_security_session_auxiliary(r.server, input.s)};
    struct wd_buffer* key          = keyboard_frame();
    WD_TEST_CHECK(!wd_security_auxiliary_queue(active_input.client, key, wd_now_ns()));
    aux_deliver(active_input, active_input.client, active_input.server, key, WD_MSG_KEYBOARD_KEY);
    wd_buffer_release(key);
    WD_TEST_CHECK(wd_security_session_dispatchable(r.server, input.s) && wd_security_session_dispatchable(r.server, path.s));
    /* Prove actual data-plane progress, not just a live handle. */
    struct wd_buffer* encoded = wd_buffer_alloc(4096);
    WD_TEST_CHECK(encoded);
    memset(wd_buffer_data(encoded), 0x57, 4096);
    const struct wd_security_tile  tile = {.content_epoch = 1, .generation = 1, .tile_id = 1, .tile_size = WD_TILE_32x32};
    unsigned char                  wire[1500], received[1500];
    size_t                         n;
    struct wd_endpoint             source;
    struct wd_security_tile_packet packet;
    uint64_t                       now_ms = wd_now_ns() / WD_NSEC_PER_MSEC;
    WD_TEST_CHECK(!wd_security_tile_seal(paths.server, &tile, encoded, 0, 4096, 0, wire, sizeof(wire), &n, now_ms));
    udp_transfer(paths.server, paths.client_fd, wire, n, received, &source);
    WD_TEST_CHECK(!wd_security_tile_open(paths.client, paths.client_fd, &source, received, n, &packet, now_ms));
    WD_TEST_CHECK(packet.header.tile_generation == 1 && packet.header.payload_size == wd_security_probe_fallback_payload());
    WD_TEST_CHECK(!memcmp(packet.plaintext + packet.header.header_size, wd_buffer_const_data(encoded), packet.header.payload_size));
    wd_buffer_release(encoded);
    for (size_t i = 0; i < WD_SECURITY_PENDING_CONNECTIONS; ++i)
    {
        struct wd_tcp_message m;
        WD_TEST_CHECK(wd_security_session_step(r.server, handles[i], deadlines[i], &m) == -ETIMEDOUT);
        WD_TEST_CHECK(!wd_security_session_live(r.server, handles[i]));
        close(peers[i]);
    }
    wd_security_auth_pool_get_metrics(f.pool, &after);
    WD_TEST_CHECK(after.submitted == before.submitted && after.occupied == before.occupied);
    wd_security_session_get_metrics(r.server, &metrics);
    WD_TEST_CHECK(!metrics.pending && metrics.pending_retirements == WD_SECURITY_PENDING_CONNECTIONS && metrics.active_control == 1);
    WD_TEST_CHECK(wd_security_session_current(r.server) == r.s && !server_log.controls && !server_log.input);
    /* Capacity recovers after the stalled candidates expire. A successfully
     * authenticated candidate that misses its admission deadline still may
     * not evict the active session. */
    struct pair          fresh     = connect_pair(&f, pw, sizeof(pw) - 1u, &f.pin);
    struct registry_pair candidate = track_pair(r, fresh);
    ready(&f, fresh);
    WD_TEST_CHECK(wd_security_session_commit(r.server, candidate.s, wd_security_control_deadline_ns(fresh.server)) == -ETIMEDOUT);
    WD_TEST_CHECK(!wd_security_session_live(r.server, candidate.s));
    WD_TEST_CHECK(!wd_security_session_retire(r.client, candidate.c));
    WD_TEST_CHECK(wd_security_session_current(r.server) == r.s && !server_log.controls && !server_log.input);
    rejected(&f, (const unsigned char*)"wrong", 5, &f.pin, 1);
    WD_TEST_CHECK(wd_security_session_current(r.server) == r.s);
    wd_security_session_registry_destroy(r.client);
    wd_security_session_registry_destroy(r.server);
    close(paths.client_fd);
    close(paths.main_fd);
    close(paths.mtu_fd);
    wd_security_auth_pool_destroy(f.pool);
}

static void reconnect(const struct fixture* original, const struct wd_security_credential* credential) {
    /* Isolate the authentication rate budget from the other test scenarios. */
    struct fixture f = *original;
    WD_TEST_CHECK(!wd_security_auth_pool_create(&f.pool, f.backend, credential));
    struct retirement_log client_log = {0}, server_log = {0};
    struct registry_pair  registry = {0};
    WD_TEST_CHECK(!wd_security_session_registry_create(&registry.client, retired, &client_log));
    WD_TEST_CHECK(!wd_security_session_registry_create(&registry.server, retired, &server_log));
    struct wd_security_io* io = NULL;
    WD_TEST_CHECK(!wd_security_io_create(&io, 4));
    const unsigned char  pw[] = "password", bad[] = "wrong";
    struct pair          p   = connect_pair(&f, pw, sizeof(pw) - 1u, &f.pin);
    struct registry_pair old = track_pair(registry, p);
    WD_TEST_CHECK(wd_security_session_commit(old.server, old.s, wd_now_ns()) == -EACCES);
    ready(&f, p);
    WD_TEST_CHECK(!wd_security_session_commit(old.client, old.c, wd_now_ns()));
    WD_TEST_CHECK(!wd_security_session_commit(old.server, old.s, wd_now_ns()));
    unsigned char old_sid[WD_SECURITY_SID_BYTES], new_sid[WD_SECURITY_SID_BYTES];
    WD_TEST_CHECK(!wd_security_control_sid(p.server, old_sid));
    struct wd_security_udp_material old_key, new_key;
    WD_TEST_CHECK(!wd_security_keys_udp(wd_security_control_keys(p.server), WD_SECURITY_UDP_DOMAIN_MAIN,
                                        WD_SECURITY_DIRECTION_SERVER_TO_CLIENT, 0, &old_key));
    struct wd_buffer* dummy = frame(WD_MSG_CLIENT_HELLO, sizeof(struct wd_client_hello_payload));
    struct paths      paths = path_sockets(dummy);
    wd_buffer_release(dummy);
    struct registry_pair input, selection;
    struct registry_pair path      = bootstrap_registered(&f, old, p, &paths, &input, &selection);
    struct wd_buffer*    tile_data = wd_buffer_alloc(4096);
    WD_TEST_CHECK(tile_data);
    memset(wd_buffer_data(tile_data), 0x57, 4096);
    const struct wd_security_tile tile = {.content_epoch = 1, .generation = 1, .tile_id = 1, .tile_size = WD_TILE_32x32};
    uint8_t                       old_wire[1500], received[1500];
    size_t                        old_size;
    WD_TEST_CHECK(!wd_security_tile_seal(paths.server, &tile, tile_data, 0, 4096, 0, old_wire, sizeof(old_wire), &old_size,
                                         wd_now_ns() / WD_NSEC_PER_MSEC));
    unsigned int      released = 0;
    struct wd_buffer* retained = wd_buffer_wrap(malloc(old_size), old_size, video_release, &released);
    WD_TEST_CHECK(retained);
    memcpy(wd_buffer_data(retained), old_wire, old_size);
    uint64_t old_cookie, aux_cookie, completed_cookie;
    WD_TEST_CHECK(!wd_security_io_begin(io, old.server, 0, path.s, retained, &old_cookie));
    WD_TEST_CHECK(!wd_security_io_begin(io, old.server, 1, input.s, retained, &aux_cookie));
    WD_TEST_CHECK(wd_security_io_begin(io, old.server, 1, input.s, retained, &completed_cookie) == -EBUSY);
    wd_buffer_release(retained);
    WD_TEST_CHECK(!released && wd_security_io_destroy(io) == -EBUSY);
    /* Wrong credentials cannot trigger replacement or release held input. */
    struct pair          wrong  = connect_pair(&f, bad, sizeof(bad) - 1u, &f.pin);
    struct registry_pair reject = track_pair(registry, wrong);
    uint64_t             end    = wd_now_ns() + 5u * WD_NSEC_PER_SEC;
    while (wd_now_ns() < end && (wd_security_session_live(reject.client, reject.c) || wd_security_session_live(reject.server, reject.s)))
    {
        struct wd_tcp_message m;
        int                   c      = wd_security_session_step(reject.client, reject.c, wd_now_ns(), &m);
        int                   server = wd_security_session_step(reject.server, reject.s, wd_now_ns(), &m);
        WD_TEST_CHECK(c != 1 && server != 1);
        if (c <= 0 && server <= 0)
        {
            wd_security_auth_pool_drain(f.pool);
            wd_sleep_ms(1);
        }
    }
    WD_TEST_CHECK(!wd_security_session_live(reject.client, reject.c) && !wd_security_session_live(reject.server, reject.s));
    WD_TEST_CHECK(wd_security_session_current(old.server) == old.s && !server_log.controls && !server_log.input);
    WD_TEST_CHECK(wd_security_session_dispatchable(old.server, input.s));
    /* Keep an uncommitted old-session auxiliary candidate too. */
    struct aux_pair      abandoned   = aux_connect(&f, p, WD_SECURITY_CHANNEL_SELECTION, 7);
    struct registry_pair pending_aux = old;
    WD_TEST_CHECK(!wd_security_session_track_auxiliary(old.client, old.c, abandoned.client, &pending_aux.c));
    WD_TEST_CHECK(!wd_security_session_track_auxiliary(old.server, old.s, abandoned.server, &pending_aux.s));
    struct pair          slow  = connect_pair(&f, pw, sizeof(pw) - 1u, &f.pin);
    struct registry_pair older = track_pair(registry, slow);
    ready(&f, slow);
    struct pair          replacement = connect_pair(&f, pw, sizeof(pw) - 1u, &f.pin);
    struct registry_pair newer       = track_pair(registry, replacement);
    ready(&f, replacement);
    WD_TEST_CHECK(wd_security_session_current(old.server) == old.s);
    WD_TEST_CHECK(!wd_security_session_commit(newer.server, newer.s, wd_now_ns()));
    WD_TEST_CHECK(!wd_security_session_commit(newer.client, newer.c, wd_now_ns()));
    WD_TEST_CHECK(server_log.controls == 1 && server_log.input == 1 && server_log.paths == 1 && server_log.selection == 1);
    WD_TEST_CHECK(!wd_security_session_live(old.server, old.s) && !wd_security_session_live(old.server, path.s));
    WD_TEST_CHECK(!wd_security_session_live(old.server, pending_aux.s) && !wd_security_session_dispatchable(old.server, input.s));
    WD_TEST_CHECK(wd_security_session_commit(older.server, older.s, wd_now_ns()) == -ESTALE);
    WD_TEST_CHECK(wd_security_session_commit(older.client, older.c, wd_now_ns()) == -ESTALE);
    struct wd_security_session_metrics registry_metrics;
    wd_security_session_get_metrics(registry.server, &registry_metrics);
    WD_TEST_CHECK(registry_metrics.control_admissions == 2 && registry_metrics.control_replacements == 1 &&
                  registry_metrics.stale_rejections == 1);
    WD_TEST_CHECK(wd_security_session_current(newer.server) == newer.s);
    WD_TEST_CHECK(!wd_security_control_sid(replacement.server, new_sid) && memcmp(old_sid, new_sid, sizeof(old_sid)));
    WD_TEST_CHECK(!wd_security_keys_udp(wd_security_control_keys(replacement.server), WD_SECURITY_UDP_DOMAIN_MAIN,
                                        WD_SECURITY_DIRECTION_SERVER_TO_CLIENT, 0, &new_key) &&
                  memcmp(&old_key, &new_key, sizeof(old_key)));
    wd_security_udp_material_clear(&old_key);
    wd_security_udp_material_clear(&new_key);
    wd_security_handle owner;
    struct wd_buffer*  buffer = NULL;
    WD_TEST_CHECK(!wd_security_io_complete(io, newer.server, old_cookie, &owner, &buffer) && !owner && !buffer && !released);
    WD_TEST_CHECK(!wd_security_io_complete(io, newer.server, aux_cookie, &owner, &buffer) && released == 1);
    WD_TEST_CHECK(released == 1);
    struct registry_pair new_input, new_selection;
    struct registry_pair new_path = bootstrap_registered(&f, newer, replacement, &paths, &new_input, &new_selection);
    /* Identical socket endpoints and logical generation, but old AEAD fails. */
    struct wd_endpoint             source;
    struct wd_security_tile_packet packet;
    udp_transfer(paths.server, paths.client_fd, old_wire, old_size, received, &source);
    WD_TEST_CHECK(wd_security_tile_open(paths.client, paths.client_fd, &source, received, old_size, &packet,
                                        wd_now_ns() / WD_NSEC_PER_MSEC) == -EBADMSG);
    size_t n;
    WD_TEST_CHECK(
        !wd_security_tile_seal(paths.server, &tile, tile_data, 0, 4096, 0, received, sizeof(received), &n, wd_now_ns() / WD_NSEC_PER_MSEC));
    WD_TEST_CHECK(n == old_size && memcmp(received, old_wire, n));
    WD_TEST_CHECK(!wd_security_io_begin(io, newer.server, 0, new_path.s, tile_data, &completed_cookie));
    WD_TEST_CHECK(completed_cookie != old_cookie);
    WD_TEST_CHECK(wd_security_io_complete(io, newer.server, old_cookie, &owner, &buffer) == -ESTALE && !buffer);
    WD_TEST_CHECK(wd_security_io_complete(io, newer.server, completed_cookie, &owner, &buffer) == 1 && owner == new_path.s &&
                  buffer == tile_data);
    wd_buffer_release(buffer);
    /* Selection replacement stays independent; mandatory input loss tears
     * down the entire committed session and retires pending I/O. */
    struct registry_pair replacement_selection = bind_registered(&f, newer, replacement, WD_SECURITY_CHANNEL_SELECTION);
    WD_TEST_CHECK(!wd_security_session_live(newer.server, new_selection.s) &&
                  wd_security_session_dispatchable(newer.server, replacement_selection.s));
    WD_TEST_CHECK(wd_security_session_current(newer.server) == newer.s && server_log.controls == 1);
    WD_TEST_CHECK(!wd_security_io_begin(io, newer.server, 2, new_input.s, tile_data, &aux_cookie));
    WD_TEST_CHECK(!wd_security_session_retire(newer.client, new_input.c));
    end = wd_now_ns() + 2u * WD_NSEC_PER_SEC;
    while (wd_security_session_live(newer.server, new_input.s) && wd_now_ns() < end)
    {
        struct wd_tcp_message m;
        int                   rc = wd_security_session_step(newer.server, new_input.s, wd_now_ns(), &m);
        WD_TEST_CHECK(rc != 1);
        if (!rc)
            wd_sleep_ms(1);
    }
    WD_TEST_CHECK(!wd_security_session_current(newer.server) && server_log.controls == 2 && server_log.input == 2);
    WD_TEST_CHECK(!wd_security_io_complete(io, newer.server, aux_cookie, &owner, &buffer) && !buffer);
    wd_buffer_release(tile_data);
    WD_TEST_CHECK(!wd_security_io_destroy(io));
    wd_security_session_registry_destroy(registry.client);
    wd_security_session_registry_destroy(registry.server);
    close(paths.client_fd);
    close(paths.main_fd);
    close(paths.mtu_fd);
    wd_security_auth_pool_destroy(f.pool);
}
static void completion_registry_lifetime(const struct fixture* f) {
    struct retirement_log                log   = {0};
    struct wd_security_session_registry *first = NULL, *second = NULL;
    struct wd_security_io*               io = NULL;
    WD_TEST_CHECK(!wd_security_session_registry_create(&first, retired, &log));
    WD_TEST_CHECK(!wd_security_io_create(&io, 2));
    const unsigned char pw[] = "password";
    struct pair         p    = connect_pair(f, pw, sizeof(pw) - 1u, &f->pin);
    wd_security_handle  a, b;
    WD_TEST_CHECK(!wd_security_session_track_control(first, p.client, &a));
    struct wd_buffer* data = wd_buffer_alloc(8);
    WD_TEST_CHECK(data);
    uint64_t cookie;
    WD_TEST_CHECK(!wd_security_io_begin(io, first, 0, a, data, &cookie));
    WD_TEST_CHECK(wd_security_session_track_control(first, p.client, &b) == -EALREADY && !b);
    wd_security_session_registry_destroy(first);
    wd_security_control_destroy(p.server);
    WD_TEST_CHECK(!wd_security_session_registry_create(&second, retired, &log));
    p = connect_pair(f, pw, sizeof(pw) - 1u, &f->pin);
    WD_TEST_CHECK(!wd_security_session_track_control(second, p.client, &b) && a == b);
    wd_security_handle owner;
    struct wd_buffer*  buffer = NULL;
    WD_TEST_CHECK(!wd_security_io_complete(io, second, cookie, &owner, &buffer) && !owner && !buffer);
    WD_TEST_CHECK(!wd_security_io_begin(io, second, 1, b, data, &cookie));
    /* Fill pending capacity with fresh TLS candidates, never admission. */
    struct wd_security_control* peers[WD_SECURITY_PENDING_CONNECTIONS];
    for (size_t i = 0; i < WD_SECURITY_PENDING_CONNECTIONS; ++i)
    {
        struct pair candidate = connect_pair(f, pw, sizeof(pw) - 1u, &f->pin);
        peers[i]              = candidate.server;
        wd_security_handle h;
        int                rc = wd_security_session_track_control(second, candidate.client, &h);
        if (i + 1u == WD_SECURITY_PENDING_CONNECTIONS)
        {
            WD_TEST_CHECK(rc == -ENOSPC && !h);
            wd_security_control_destroy(candidate.client);
        }
        else
            WD_TEST_CHECK(!rc && h);
    }
    wd_security_session_registry_destroy(second);
    for (size_t i = 0; i < WD_SECURITY_PENDING_CONNECTIONS; ++i)
        wd_security_control_destroy(peers[i]);
    wd_security_control_destroy(p.server);
    WD_TEST_CHECK(!wd_security_io_complete(io, NULL, cookie, &owner, &buffer) && !buffer);
    WD_TEST_CHECK(!wd_security_io_destroy(io));
    wd_buffer_release(data);
    WD_TEST_CHECK(log.pending == WD_SECURITY_PENDING_CONNECTIONS + 1u && !log.controls && !log.input);
}
/* Patch 42: deterministic network impairment on genuine TLS/UDP loopback
 * sockets. Deliberately withheld datagrams never reach the receive owner;
 * reordered/duplicated datagrams still traverse sendto/recvfrom and AEAD.
 * The existing input/registry fixtures exercise live session replacement. */
#define LOSS_PACKET_COUNT      96u
#define LOSS_DATAGRAM_CAPACITY 256u
struct loss_datagram {
    uint8_t  wire[LOSS_DATAGRAM_CAPACITY];
    size_t   size;
    uint64_t sequence;
};
static void loss_send_tile(struct paths* paths, const struct wd_buffer* encoded, uint64_t generation, struct loss_datagram* out) {
    const struct wd_security_tile tile = {
        .content_epoch = 1, .generation = generation, .tile_id = 1, .tile_size = WD_TILE_32x32, .compressed = true};
    const uint64_t now = wd_now_ns() / WD_NSEC_PER_MSEC;
    WD_TEST_CHECK(!wd_security_tile_seal(paths->server, &tile, encoded, 0, wd_buffer_size(encoded), 0, out->wire, sizeof(out->wire),
                                         &out->size, now));
    struct wd_security_udp_packet meta;
    WD_TEST_CHECK(!wd_security_udp_peek(out->wire, out->size, &meta));
    out->sequence = meta.number;
}
static int loss_receive_tile(struct paths* paths, const struct loss_datagram* in, uint64_t now_ms, struct wd_security_tile_packet* packet) {
    uint8_t            rx[LOSS_DATAGRAM_CAPACITY];
    struct wd_endpoint source;
    udp_transfer(paths->server, paths->client_fd, in->wire, in->size, rx, &source);
    int rc = wd_security_tile_open(paths->client, paths->client_fd, &source, rx, in->size, packet, now_ms);
    if (!rc)
    {
        uint8_t      raw[4096];
        const size_t size = ZSTD_decompress(raw, sizeof(raw), packet->plaintext + packet->header.header_size, packet->header.payload_size);
        WD_TEST_CHECK(size == sizeof(raw));
        for (size_t j = 0; j < sizeof(raw); ++j)
            WD_TEST_CHECK(raw[j] == 0x57);
        packet->plaintext = NULL; /* receive storage belonged to this helper */
    }
    return rc;
}
static void loss_reorder_and_reconnect(const struct fixture* original, const struct wd_security_credential* credential) {
    /* Independent authentication capacity prevents other test order from
     * affecting this regression, including after a reconnect. */
    struct fixture f = *original;
    WD_TEST_CHECK(!wd_security_auth_pool_create(&f.pool, f.backend, credential));
    struct retirement_log client_log = {0}, server_log = {0};
    struct registry_pair  registry = {0};
    WD_TEST_CHECK(!wd_security_session_registry_create(&registry.client, retired, &client_log));
    WD_TEST_CHECK(!wd_security_session_registry_create(&registry.server, retired, &server_log));
    const unsigned char  password[]    = "password";
    struct pair          original_pair = connect_pair(&f, password, sizeof(password) - 1u, &f.pin);
    struct registry_pair old           = track_pair(registry, original_pair);
    ready(&f, original_pair);
    WD_TEST_CHECK(!wd_security_session_commit(old.client, old.c, wd_now_ns()));
    WD_TEST_CHECK(!wd_security_session_commit(old.server, old.s, wd_now_ns()));
    struct wd_buffer* dummy = frame(WD_MSG_CLIENT_HELLO, sizeof(struct wd_client_hello_payload));
    struct paths      paths = path_sockets(dummy);
    wd_buffer_release(dummy);
    struct registry_pair input, selection;
    struct registry_pair old_path = bootstrap_registered(&f, old, original_pair, &paths, &input, &selection);
    uint8_t              raw_tile[4096], compressed[LOSS_DATAGRAM_CAPACITY];
    memset(raw_tile, 0x57, sizeof(raw_tile));
    const size_t encoded_size = ZSTD_compress(compressed, sizeof(compressed), raw_tile, sizeof(raw_tile), 1);
    WD_TEST_CHECK(!ZSTD_isError(encoded_size) && encoded_size > 0 && encoded_size < 128);
    struct wd_buffer* encoded = wd_buffer_alloc(encoded_size);
    WD_TEST_CHECK(encoded);
    memcpy(wd_buffer_data(encoded), compressed, encoded_size);
    struct loss_datagram packets[LOSS_PACKET_COUNT];
    for (unsigned int i = 0; i < LOSS_PACKET_COUNT; ++i)
    {
        loss_send_tile(&paths, encoded, (uint64_t)i + 1u, &packets[i]);
        if (i)
            WD_TEST_CHECK(packets[i].sequence == packets[i - 1u].sequence + 1u);
        struct wd_security_udp_packet meta;
        WD_TEST_CHECK(!wd_security_udp_peek(packets[i].wire, packets[i].size, &meta) && meta.epoch == 0);
    }
    struct wd_security_path_metrics before, after;
    wd_security_path_get_metrics(paths.client, &before);
    /* A 16-packet burst is never sent. Every other packet arrives in
     * reverse order, with a large but in-window authenticated jump. */
    unsigned int delivered = 0;
    for (unsigned int i = LOSS_PACKET_COUNT; i-- > 0;)
    {
        if (i >= 20u && i < 36u)
            continue;
        struct wd_security_tile_packet packet;
        WD_TEST_CHECK(!loss_receive_tile(&paths, &packets[i], wd_now_ns() / WD_NSEC_PER_MSEC, &packet));
        WD_TEST_CHECK(packet.security.epoch == 0 && packet.security.number == packets[i].sequence);
        WD_TEST_CHECK(packet.header.tile_generation == (uint64_t)i + 1u && packet.header.content_epoch == 1);
        WD_TEST_CHECK(packet.header.payload_size == encoded_size && packet.size == packet.header.header_size + encoded_size);
        ++delivered;
    }
    WD_TEST_CHECK(delivered == LOSS_PACKET_COUNT - 16u);
    struct wd_security_tile_packet packet;
    WD_TEST_CHECK(loss_receive_tile(&paths, &packets[LOSS_PACKET_COUNT - 1u], wd_now_ns() / WD_NSEC_PER_MSEC, &packet) == -EALREADY);
    /* Invalid tags may not consume a missing sequence or expose plaintext. */
    uint8_t            corrupted[LOSS_DATAGRAM_CAPACITY];
    struct wd_endpoint source;
    udp_transfer(paths.server, paths.client_fd, packets[21].wire, packets[21].size, corrupted, &source);
    corrupted[packets[21].size - 1u] ^= 1u;
    WD_TEST_CHECK(wd_security_tile_open(paths.client, paths.client_fd, &source, corrupted, packets[21].size, &packet,
                                        wd_now_ns() / WD_NSEC_PER_MSEC) == -EBADMSG);
    WD_TEST_CHECK(!packet.plaintext && !packet.size);
    /* A late packet inside the same epoch is still accepted. */
    WD_TEST_CHECK(!loss_receive_tile(&paths, &packets[20], wd_now_ns() / WD_NSEC_PER_MSEC, &packet));
    WD_TEST_CHECK(packet.security.number == packets[20].sequence);
    wd_security_path_get_metrics(paths.client, &after);
    WD_TEST_CHECK(after.rx.total.packets == before.rx.total.packets + delivered + 1u);
    WD_TEST_CHECK(after.rx.total.duplicate_drops == before.rx.total.duplicate_drops + 1u);
    WD_TEST_CHECK(after.rx.total.bad_tags == before.rx.total.bad_tags + 1u);
    /* Control remains usable while an entire UDP burst was lost. */
    struct aux_pair   live_input = {.client = wd_security_session_auxiliary(old.client, input.c),
                                    .server = wd_security_session_auxiliary(old.server, input.s)};
    struct wd_buffer* key        = keyboard_frame();
    WD_TEST_CHECK(!wd_security_auxiliary_queue(live_input.client, key, wd_now_ns()));
    aux_deliver(live_input, live_input.client, live_input.server, key, WD_MSG_KEYBOARD_KEY);
    wd_buffer_release(key);
    /* Two endpoints independently initiate the same directional rotation:
     * the sender PREPARE and receiver REQUEST can cross on authenticated TLS.
     * No rekey control message is delivered as an application message. */
    WD_TEST_CHECK(!wd_security_path_request_rekey(paths.server, WD_SECURITY_UDP_SEAL));
    WD_TEST_CHECK(!wd_security_path_request_rekey(paths.client, WD_SECURITY_UDP_OPEN));
    int                  rotated = 0, early_epoch = 0;
    struct loss_datagram early_packet;
    const uint64_t       limit = wd_now_ns() + 5u * WD_NSEC_PER_SEC;
    while (wd_now_ns() < limit)
    {
        struct wd_tcp_message message;
        int                   s = step(original_pair.server, &message);
        WD_TEST_CHECK(s == 0 || s == 2);
        struct wd_security_path_metrics tx, rx;
        wd_security_path_get_metrics(paths.server, &tx);
        wd_security_path_get_metrics(paths.client, &rx);
        if (!early_epoch && tx.tx.current_epoch == 1 && rx.rx.current_epoch == 0)
        {
            /* READY was sent but ACTIVATE has not reached the receiver.
             * Authenticated future-epoch UDP may promote immediately. */
            loss_send_tile(&paths, encoded, 999, &early_packet);
            struct wd_security_udp_packet meta;
            WD_TEST_CHECK(!wd_security_udp_peek(early_packet.wire, early_packet.size, &meta));
            WD_TEST_CHECK(meta.epoch == 1 && meta.number == 0);
            WD_TEST_CHECK(!loss_receive_tile(&paths, &early_packet, wd_now_ns() / WD_NSEC_PER_MSEC, &packet));
            WD_TEST_CHECK(packet.security.epoch == 1 && packet.security.number == 0);
            early_epoch = 1;
        }
        int c = step(original_pair.client, &message);
        WD_TEST_CHECK(c == 0 || c == 2);
        wd_security_path_get_metrics(paths.server, &tx);
        wd_security_path_get_metrics(paths.client, &rx);
        if (tx.tx.current_epoch == 1 && rx.rx.current_epoch == 1 && !wd_security_control_queued(original_pair.server) &&
            !wd_security_control_queued(original_pair.client) && !wd_security_control_pending_ciphertext(original_pair.server) &&
            !wd_security_control_pending_ciphertext(original_pair.client))
        {
            WD_TEST_CHECK(tx.tx.rotations == 1 && rx.rx.rotations == 1);
            rotated = 1;
            break;
        }
        if (!s && !c)
            wait_ready(&f, original_pair);
    }
    WD_TEST_CHECK(rotated && early_epoch && wd_security_control_state(original_pair.server) == WD_SECURITY_CONTROL_ACTIVE);
    key = keyboard_frame();
    WD_TEST_CHECK(!wd_security_auxiliary_queue(live_input.client, key, wd_now_ns()));
    aux_deliver(live_input, live_input.client, live_input.server, key, WD_MSG_KEYBOARD_KEY);
    wd_buffer_release(key);
    /* Previously lost ciphertext can arrive after promotion for at most one
     * grace period, without resetting the new epoch's replay history. */
    const uint64_t grace_start = wd_now_ns() / WD_NSEC_PER_MSEC;
    WD_TEST_CHECK(!loss_receive_tile(&paths, &packets[22], grace_start, &packet));
    WD_TEST_CHECK(packet.security.epoch == 0 && packet.security.number == packets[22].sequence);
    struct loss_datagram current;
    loss_send_tile(&paths, encoded, 1001, &current);
    struct wd_security_udp_packet meta;
    WD_TEST_CHECK(!wd_security_udp_peek(current.wire, current.size, &meta) && meta.epoch == 1 && meta.number == 1);
    WD_TEST_CHECK(!loss_receive_tile(&paths, &current, grace_start, &packet));
    WD_TEST_CHECK(packet.security.epoch == 1 && packet.security.number == 1);
    WD_TEST_CHECK(loss_receive_tile(&paths, &early_packet, grace_start, &packet) == -EALREADY);
    WD_TEST_CHECK(loss_receive_tile(&paths, &current, grace_start, &packet) == -EALREADY);
    const uint64_t past_grace = grace_start + WD_SECURITY_UDP_PREVIOUS_EPOCH_GRACE_MS + 1u;
    WD_TEST_CHECK(loss_receive_tile(&paths, &packets[21], past_grace, &packet) == -EACCES);
    WD_TEST_CHECK(loss_receive_tile(&paths, &packets[22], past_grace, &packet) == -EACCES);
    wd_security_path_get_metrics(paths.client, &after);
    WD_TEST_CHECK(after.rx.current_epoch == 1 && after.rx.rotations == 1);
    WD_TEST_CHECK(after.rx.epoch_drops >= 2u);
    /* Replacement authenticates new TLS, exporter and UDP key material,
     * while reusing the same actual UDP sockets and IP/port tuple. */
    struct pair          replacement = connect_pair(&f, password, sizeof(password) - 1u, &f.pin);
    struct registry_pair newer       = track_pair(registry, replacement);
    ready(&f, replacement);
    WD_TEST_CHECK(!wd_security_session_commit(newer.server, newer.s, wd_now_ns()));
    WD_TEST_CHECK(!wd_security_session_commit(newer.client, newer.c, wd_now_ns()));
    WD_TEST_CHECK(!wd_security_session_live(old.server, old.s) && !wd_security_session_live(old.server, old_path.s) &&
                  !wd_security_session_dispatchable(old.server, input.s));
    WD_TEST_CHECK(server_log.controls == 1 && server_log.input == 1 && server_log.paths == 1);
    struct registry_pair new_input, new_selection;
    struct registry_pair new_path = bootstrap_registered(&f, newer, replacement, &paths, &new_input, &new_selection);
    WD_TEST_CHECK(wd_security_session_dispatchable(newer.server, new_path.s));
    /* Old epoch 0 has a syntactically valid number in the new session, but
     * fails AEAD. Old epoch 1 is not part of the new epoch namespace. */
    WD_TEST_CHECK(loss_receive_tile(&paths, &packets[0], wd_now_ns() / WD_NSEC_PER_MSEC, &packet) == -EBADMSG);
    WD_TEST_CHECK(loss_receive_tile(&paths, &current, wd_now_ns() / WD_NSEC_PER_MSEC, &packet) == -EACCES);
    struct loss_datagram fresh;
    loss_send_tile(&paths, encoded, 2001, &fresh);
    WD_TEST_CHECK(!wd_security_udp_peek(fresh.wire, fresh.size, &meta) && meta.epoch == 0);
    WD_TEST_CHECK(!loss_receive_tile(&paths, &fresh, wd_now_ns() / WD_NSEC_PER_MSEC, &packet));
    WD_TEST_CHECK(packet.header.tile_generation == 2001 && packet.security.number == fresh.sequence);
    struct aux_pair   active_input = {.client = wd_security_session_auxiliary(newer.client, new_input.c),
                                      .server = wd_security_session_auxiliary(newer.server, new_input.s)};
    struct wd_buffer* keyboard     = keyboard_frame();
    WD_TEST_CHECK(!wd_security_auxiliary_queue(active_input.client, keyboard, wd_now_ns()));
    aux_deliver(active_input, active_input.client, active_input.server, keyboard, WD_MSG_KEYBOARD_KEY);
    wd_buffer_release(keyboard);
    wd_buffer_release(encoded);
    wd_security_session_registry_destroy(registry.client);
    wd_security_session_registry_destroy(registry.server);
    close(paths.client_fd);
    close(paths.main_fd);
    close(paths.mtu_fd);
    wd_security_auth_pool_destroy(f.pool);
}

/* Measure serialized loopback service, not NIC saturation. Use separate raw
 * sockets for the offline plaintext comparison; never disable session crypto. */
struct benchmark_totals {
    uint64_t  packets, measured, first, last, seal, transport, open;
    uint64_t* latency;
};
static void benchmark_record(struct benchmark_totals* t, unsigned int warmup, uint64_t start, uint64_t sealed, uint64_t arrived,
                             uint64_t done) {
    if (t->packets++ < warmup)
        return;
    if (!t->measured)
        t->first = start;
    t->last                   = done;
    t->latency[t->measured++] = done - start;
    t->seal += sealed - start;
    t->transport += arrived - sealed;
    t->open += done - arrived;
}
static int benchmark_compare(const void* a, const void* b) {
    const uint64_t x = *(const uint64_t*)a, y = *(const uint64_t*)b;
    return (x > y) - (x < y);
}
static uint64_t benchmark_percentile(const struct benchmark_totals* t, unsigned int percent) {
    return t->latency[(t->measured * percent + 99u) / 100u - 1u];
}
static void benchmark_row(const char* mode, unsigned int repeat, uint16_t payload, size_t wire_size, struct benchmark_totals* t) {
    WD_TEST_CHECK(t->measured && t->last > t->first);
    qsort(t->latency, t->measured, sizeof(*t->latency), benchmark_compare);
    const double count = (double)t->measured, elapsed = (double)(t->last - t->first);
    printf("%s,%u,%u,%zu,%llu,%llu,%.3f,%.3f,%.1f,%.1f,%.1f,%.1f,%.1f,%llu,%llu,%llu\n", mode, repeat, (unsigned int)payload, wire_size,
           (unsigned long long)t->measured, (unsigned long long)(t->packets - t->measured), elapsed / 1e6,
           count * (double)payload * 8.0 / elapsed, count * (double)wire_size * 8.0 / elapsed * 1000.0, count * 1e9 / elapsed,
           (double)t->seal / count, (double)t->transport / count, (double)t->open / count, (unsigned long long)benchmark_percentile(t, 50),
           (unsigned long long)benchmark_percentile(t, 95), (unsigned long long)benchmark_percentile(t, 99));
}
static void benchmark_plain(uint16_t payload, uint64_t packets, unsigned int repeat, unsigned int warmup) {
    struct wd_endpoint peer, local;
    int                tx = udp_socket(0, &local), rx = udp_socket(0, &peer);
    const size_t       n        = WD_UDP_TILE_HEADER_MIN_SIZE + payload;
    uint8_t*           wire     = malloc(n);
    uint8_t*           received = malloc(n);
    WD_TEST_CHECK(wire && received);
    struct benchmark_totals t = {.latency = calloc(packets, sizeof(uint64_t))};
    WD_TEST_CHECK(t.latency);
    for (uint64_t i = 0; i < packets; ++i)
    {
        const uint64_t                          start  = wd_now_ns();
        const struct wd_udp_tile_packet_decoded header = {.session_id        = 1,
                                                          .connection_token  = 7,
                                                          .content_epoch     = 1,
                                                          .flags             = WD_UDP_TILE_FLAG_COMPRESSED,
                                                          .tile_size         = WD_TILE_64x64,
                                                          .tile_id           = WD_UDP_TILE_ID_THROUGHPUT_PROBE,
                                                          .tile_pkt_count    = UINT8_MAX,
                                                          .tile_pkt_id       = (uint8_t)(i % UINT8_MAX),
                                                          .payload_size      = payload,
                                                          .tile_payload_size = payload,
                                                          .tile_generation   = 1};
        WD_TEST_CHECK(wd_udp_tile_packet_encode_header(wire, n, &header));
        memset(wire + WD_UDP_TILE_HEADER_MIN_SIZE, 0x5a, payload);
        const uint64_t sealed = wd_now_ns();
        WD_TEST_CHECK(sendto(tx, wire, n, 0, (struct sockaddr*)&peer, sizeof(peer)) == (ssize_t)n);
        struct pollfd pollfd = {.fd = rx, .events = POLLIN};
        WD_TEST_CHECK(poll(&pollfd, 1, 1000) == 1);
        struct wd_endpoint source;
        socklen_t          length = sizeof(source);
        WD_TEST_CHECK(recvfrom(rx, received, n, 0, (struct sockaddr*)&source, &length) == (ssize_t)n);
        const uint64_t                    arrived = wd_now_ns();
        struct wd_udp_tile_packet_decoded decoded;
        WD_TEST_CHECK(wd_endpoint_valid(&source, length) && source.sin_port == local.sin_port &&
                      source.sin_addr.s_addr == local.sin_addr.s_addr);
        WD_TEST_CHECK(wd_udp_tile_packet_decode(received, n, &decoded) && decoded.tile_pkt_id == header.tile_pkt_id &&
                      decoded.payload_size == payload && decoded.tile_id == header.tile_id && decoded.session_id == header.session_id &&
                      decoded.connection_token == header.connection_token && decoded.tile_generation == header.tile_generation &&
                      decoded.flags == header.flags && decoded.tile_pkt_count == header.tile_pkt_count &&
                      decoded.tile_payload_size == payload);
        const uint64_t done = wd_now_ns();
        benchmark_record(&t, warmup, start, sealed, arrived, done);
    }
    benchmark_row("plaintext", repeat, payload, n, &t);
    free(t.latency);
    free(received);
    free(wire);
    close(tx);
    close(rx);
}
static void benchmark_rekey(const struct fixture* f, struct pair p, struct paths* paths, unsigned int repeat, uint16_t payload,
                            unsigned int rounds) {
    struct wd_buffer* marker = frame(WD_MSG_CLIENT_STATS, sizeof(struct wd_client_stats_payload));
    uint8_t           raw[4096], compressed[128];
    memset(raw, 0x57, sizeof(raw));
    const size_t encoded_size = ZSTD_compress(compressed, sizeof(compressed), raw, sizeof(raw), 1);
    WD_TEST_CHECK(!ZSTD_isError(encoded_size) && encoded_size > 0);
    struct wd_buffer* encoded = wd_buffer_alloc(encoded_size);
    WD_TEST_CHECK(encoded);
    memcpy(wd_buffer_data(encoded), compressed, encoded_size);
    for (unsigned int epoch = 1; epoch <= rounds; ++epoch)
    {
        const uint64_t start = wd_now_ns(), limit = start + 5u * WD_NSEC_PER_SEC;
        WD_TEST_CHECK(!wd_security_path_request_rekey(paths->server, WD_SECURITY_UDP_SEAL));
        int complete = 0;
        while (wd_now_ns() < limit)
        {
            struct wd_tcp_message m;
            int                   a = step(p.server, &m), b = step(p.client, &m);
            WD_TEST_CHECK((a == 0 || a == 2) && (b == 0 || b == 2));
            struct wd_security_path_metrics tx, rx;
            wd_security_path_get_metrics(paths->server, &tx);
            wd_security_path_get_metrics(paths->client, &rx);
            if (tx.tx.current_epoch == epoch && rx.rx.current_epoch == epoch && !wd_security_control_queued(p.server) &&
                !wd_security_control_queued(p.client) && !wd_security_control_pending_ciphertext(p.server) &&
                !wd_security_control_pending_ciphertext(p.client))
            {
                WD_TEST_CHECK(tx.tx.rotations == epoch && rx.rx.rotations == epoch);
                complete = 1;
                break;
            }
            if (!a && !b)
                wait_ready(f, p);
        }
        WD_TEST_CHECK(complete);
        const uint64_t promoted = wd_now_ns();
        /* An ordered control message and fresh authenticated tile verify that
         * the measurement includes usable key installation, not just a KDF. */
        queue(p.client, marker);
        deliver(f, p, p.client, p.server, marker, WD_MSG_CLIENT_STATS);
        const struct wd_security_tile tile = {
            .content_epoch = 1, .generation = epoch, .tile_id = 1, .tile_size = WD_TILE_32x32, .compressed = true};
        uint8_t                        wire[1500], received[1500];
        size_t                         n;
        struct wd_endpoint             source;
        struct wd_security_tile_packet packet;
        WD_TEST_CHECK(!wd_security_tile_seal(paths->server, &tile, encoded, 0, encoded_size, 0, wire, sizeof(wire), &n,
                                             wd_now_ns() / WD_NSEC_PER_MSEC));
        udp_transfer(paths->server, paths->client_fd, wire, n, received, &source);
        WD_TEST_CHECK(
            !wd_security_tile_open(paths->client, paths->client_fd, &source, received, n, &packet, wd_now_ns() / WD_NSEC_PER_MSEC));
        WD_TEST_CHECK(packet.security.epoch == epoch && packet.security.number == 0 && packet.header.payload_size == encoded_size &&
                      !memcmp(packet.plaintext + packet.header.header_size, wd_buffer_const_data(encoded), encoded_size));
        fprintf(stderr, "rekey repeat=%u payload=%u epoch=%u promotion_us=%.3f usable_us=%.3f\n", repeat, (unsigned int)payload, epoch,
                (double)(promoted - start) / 1e3, (double)(wd_now_ns() - start) / 1e3);
    }
    wd_buffer_release(marker);
    wd_buffer_release(encoded);
}
static void benchmark_path_mtu(const struct fixture* f, struct pair p, struct paths* paths) {
    (void)path_handshake(f, p, paths, WD_SECURITY_UDP_DOMAIN_MTU, 0);
    const struct wd_mtu_probe_start_payload mtu = {
        .session_id       = 1,
        .connection_token = 7,
        .probe_count      = wd_security_probe_mtu_count(),
    };
    struct wd_buffer* start = probe_frame(WD_MSG_MTU_PROBE_START, &mtu, sizeof(mtu));
    queue(p.server, start);
    deliver(f, p, p.server, p.client, start, WD_MSG_MTU_PROBE_START);
    wd_buffer_release(start);
    WD_TEST_CHECK(!wd_security_probe_begin(paths->server_mtu, wd_now_ns()));
    uint8_t* wire = malloc(WD_IPV4_UDP_PAYLOAD_MAX);
    uint8_t* data = malloc(WD_IPV4_UDP_PAYLOAD_MAX);
    WD_TEST_CHECK(wire && data);
    for (unsigned int i = 0; i < mtu.probe_count; ++i)
    {
        struct wd_security_probe_ticket ticket = {0};
        size_t                          n;
        WD_TEST_CHECK(
            !wd_security_probe_seal(paths->server_mtu, WD_TILE_64x64, 1, wire, WD_IPV4_UDP_PAYLOAD_MAX, &n, &ticket, wd_now_ns()));
        struct wd_endpoint source;
        udp_transfer(paths->server_mtu, paths->client_fd, wire, n, data, &source);
        WD_TEST_CHECK(!wd_security_probe_complete(&ticket, (ssize_t)n));
        WD_TEST_CHECK(!wd_security_probe_receive(paths->client_mtu, paths->client_fd, &source, data, n, wd_now_ns()));
    }
    free(data);
    free(wire);
    WD_TEST_CHECK(!wd_security_probe_finish(paths->server_mtu));
    struct wd_buffer* report = NULL;
    WD_TEST_CHECK(!wd_security_probe_report(paths->client_mtu, wd_now_ns(), &report));
    queue(p.client, report);
    deliver(f, p, p.client, p.server, report, WD_MSG_MTU_PROBE_RESULT);
    wd_buffer_release(report);
}

static struct pair benchmark_probe_setup(struct fixture* f, const struct wd_security_credential* credential, uint16_t payload,
                                         struct paths* paths) {
    WD_TEST_CHECK(!wd_security_auth_pool_create(&f->pool, f->backend, credential));
    static const unsigned char password[] = "password";
    struct pair                p          = connect_pair(f, password, sizeof(password) - 1u, &f->pin);
    ready(f, p);
    WD_TEST_CHECK(!wd_security_control_admit(p.client, wd_now_ns()) && !wd_security_control_admit(p.server, wd_now_ns()));
    struct wd_buffer* hello  = frame(WD_MSG_CLIENT_HELLO, sizeof(struct wd_client_hello_payload));
    *paths                   = path_sockets(hello);
    struct wd_buffer* config = tile_config_frame(paths, wd_security_probe_fallback_payload(), 1);
    queue(p.client, hello);
    deliver(f, p, p.client, p.server, hello, WD_MSG_CLIENT_HELLO);
    queue(p.server, config);
    deliver(f, p, p.server, p.client, config, WD_MSG_SERVER_CONFIG);
    wd_buffer_release(hello);
    wd_buffer_release(config);
    (void)path_handshake(f, p, paths, WD_SECURITY_UDP_DOMAIN_MAIN, 0);
    if (payload > wd_security_probe_fallback_payload())
        benchmark_path_mtu(f, p, paths);
    WD_TEST_CHECK(payload <= wd_security_probe_selected_payload(p.server));
    return p;
}

static void benchmark_case(const struct fixture* original, const struct wd_security_credential* credential, uint16_t payload,
                           unsigned int repeat, unsigned int packets, unsigned int warmup, unsigned int rekeys) {
    struct fixture f = *original;
    struct paths   paths;
    const uint64_t auth_start = wd_now_ns();
    struct pair    p          = benchmark_probe_setup(&f, credential, payload, &paths);
    fprintf(stderr, "probe setup repeat=%u payload=%u elapsed_us=%.3f\n", repeat, (unsigned int)payload,
            (double)(wd_now_ns() - auth_start) / 1e3);
    const struct wd_throughput_probe_start_payload probe = {.session_id       = 1,
                                                            .connection_token = 7,
                                                            .probe_count      = UINT8_MAX,
                                                            .payload_size     = payload,
                                                            .duration_ms      = WD_THROUGHPUT_PROBE_DURATION_MS};
    struct wd_buffer*                              start = probe_frame(WD_MSG_THROUGHPUT_PROBE_START, &probe, sizeof(probe));
    queue(p.server, start);
    deliver(&f, p, p.server, p.client, start, WD_MSG_THROUGHPUT_PROBE_START);
    wd_buffer_release(start);
    struct benchmark_totals t = {.latency = calloc((size_t)packets + warmup, sizeof(uint64_t))};
    WD_TEST_CHECK(t.latency);
    WD_TEST_CHECK(!wd_security_probe_begin(paths.server, wd_now_ns()));
    const size_t expected = payload + WD_UDP_TILE_HEADER_MIN_SIZE + WD_SECURITY_UDP_OVERHEAD_BYTES;
    uint8_t*     wire     = malloc(expected);
    uint8_t*     received = malloc(expected);
    WD_TEST_CHECK(wire && received);
    for (unsigned int i = 0; i < packets + warmup; ++i)
    {
        const uint64_t before = wd_now_ns();
        if (before >= wd_security_probe_deadline_ns(paths.server))
            break;
        struct wd_security_probe_ticket ticket = {0};
        size_t                          n;
        WD_TEST_CHECK(!wd_security_probe_seal(paths.server, WD_TILE_64x64, 1, wire, expected, &n, &ticket, before));
        WD_TEST_CHECK(n == expected);
        const uint64_t     sealed = wd_now_ns();
        struct wd_endpoint source;
        udp_transfer(paths.server, paths.client_fd, wire, n, received, &source);
        WD_TEST_CHECK(!wd_security_probe_complete(&ticket, (ssize_t)n));
        const uint64_t arrived = wd_now_ns();
        WD_TEST_CHECK(!wd_security_probe_receive(paths.client, paths.client_fd, &source, received, n, arrived));
        const uint64_t done = wd_now_ns();
        benchmark_record(&t, warmup, before, sealed, arrived, done);
    }
    free(received);
    free(wire);
    WD_TEST_CHECK(t.measured && !wd_security_probe_finish(paths.server));
    probe_wait(paths.client);
    struct wd_buffer* report = NULL;
    WD_TEST_CHECK(!wd_security_probe_report(paths.client, wd_now_ns(), &report));
    queue(p.client, report);
    deliver(&f, p, p.client, p.server, report, WD_MSG_THROUGHPUT_PROBE_RESULT);
    wd_buffer_release(report);
    struct wd_security_probe_metrics tx, rx;
    wd_security_probe_get_metrics(p.server, WD_SECURITY_UDP_DOMAIN_MAIN, &tx);
    wd_security_probe_get_metrics(p.client, WD_SECURITY_UDP_DOMAIN_MAIN, &rx);
    WD_TEST_CHECK(tx.finished && rx.finished && !tx.outstanding && tx.packets == t.packets && rx.packets == t.packets &&
                  tx.wire_bytes == t.packets * expected && rx.wire_bytes == tx.wire_bytes && tx.selected_rate == rx.selected_rate);
    benchmark_row("authenticated", repeat, payload, expected, &t);
    fprintf(stderr, "probe repeat=%u payload=%u selected_wire_Bps=%llu report_elapsed_ms=%.3f packet_cap_reached=%d\n", repeat,
            (unsigned int)payload, (unsigned long long)tx.selected_rate, (double)tx.duration_ns / 1e6,
            t.packets == (uint64_t)packets + warmup);
    WD_TEST_CHECK(!wd_security_control_mark_active(p.server, wd_now_ns()) && !wd_security_control_mark_active(p.client, wd_now_ns()));
    ack_config(&f, p, 1);
    benchmark_rekey(&f, p, &paths, repeat, payload, rekeys);
    path_cleanup(paths);
    destroy_pair(p);
    wd_security_auth_pool_destroy(f.pool);
    free(t.latency);
    benchmark_plain(payload, t.packets, repeat, warmup);
}
static void security_benchmark(const struct fixture* f, const struct wd_security_credential* credential, int smoke) {
    const uint16_t     max     = wd_security_probe_fallback_payload();
    const uint16_t     sizes[] = {WD_MIN_PROBED_UDP_PAYLOAD, (uint16_t)((WD_MIN_PROBED_UDP_PAYLOAD + max) / 2u), max,
                                  wd_security_probe_mtu_payload(WD_NET_MTU_PROBE_JUMBO_BYTES)};
    const unsigned int repeats = smoke ? 1u : WD_SECURITY_BENCH_DEFAULT_REPEATS;
    const unsigned int packets = smoke ? 128u : WD_SECURITY_BENCH_DEFAULT_PACKETS;
    const unsigned int warmup  = smoke ? 16u : WD_SECURITY_BENCH_WARMUP_PACKETS;
    fprintf(stderr, "OpenSSL=%s; serialized IPv4 loopback; measured_packets_limit=%u; warmup=%u; repeats=%u\n",
            OpenSSL_version(OPENSSL_VERSION), packets, warmup, repeats);
    puts("mode,repeat,payload_bytes,datagram_bytes,packets,warmup_packets,elapsed_ms,payload_Gbps,wire_Mbps,packets_per_s,prepare_ns_per_"
         "packet,transport_ns_per_packet,receive_ns_per_packet,p50_ns,p95_ns,p99_ns");
    for (unsigned int r = 1; r <= repeats; ++r)
        for (size_t i = 0; i < sizeof(sizes) / sizeof(sizes[0]); ++i)
            benchmark_case(f, credential, sizes[i], r, packets, warmup, smoke ? 1u : 3u);
}

struct media_phase {
    struct aux_pair   video, audio;
    struct wd_buffer* video_data;
    uint64_t          video_base, audio_base, admitted_video, admitted_audio, received_video, received_audio;
    uint64_t          deadline_ns;
    atomic_bool       producer_done;
};

static bool media_pending(struct wd_security_auxiliary* a) {
    return wd_security_auxiliary_queued(a) || wd_security_auxiliary_pending_ciphertext(a);
}

static void media_poll(struct wd_security_auxiliary* video_owner, struct wd_security_auxiliary* audio_owner) {
    struct pollfd fd[] = {
        {.fd = wd_security_auxiliary_fd(video_owner), .events = wd_security_auxiliary_events(video_owner)},
        {.fd = wd_security_auxiliary_fd(audio_owner), .events = wd_security_auxiliary_events(audio_owner)},
    };
    WD_TEST_CHECK(poll(fd, 2, 1) >= 0 || errno == EINTR);
}

static void* media_receive(void* context) {
    struct media_phase* m = context;
    while (wd_now_ns() < m->deadline_ns)
    {
        struct wd_tcp_message message;
        int                   video_result = aux_step(m->video.client, &message);
        WD_TEST_CHECK(video_result >= 0);
        if (video_result == 1)
        {
            struct wd_video_frame_payload_header header;
            size_t                               bytes = wd_buffer_size(m->video_data);
            WD_TEST_CHECK(message.message_type == WD_MSG_VIDEO_FRAME && message.payload_size == sizeof(header) + bytes);
            memcpy(&header, message.payload, sizeof(header));
            WD_TEST_CHECK(header.frame_id == m->video_base + ++m->received_video);
            WD_TEST_CHECK(!memcmp(message.payload + sizeof(header), wd_buffer_const_data(m->video_data), bytes));
            wd_tcp_message_release(&message);
        }
        int audio_result = aux_step(m->audio.client, &message);
        WD_TEST_CHECK(audio_result >= 0);
        if (audio_result == 1)
        {
            struct wd_audio_packet_payload_header header;
            WD_TEST_CHECK(message.message_type == WD_MSG_AUDIO_PACKET &&
                          message.payload_size == sizeof(header) + WD_PERF_AUDIO_PACKET_BYTES);
            memcpy(&header, message.payload, sizeof(header));
            uint64_t sequence = m->audio_base + ++m->received_audio;
            WD_TEST_CHECK(header.sequence == sequence && header.pts_samples == (sequence - 1u) * WD_AUDIO_FRAME_SAMPLES_DEFAULT);
            for (size_t i = sizeof(header); i < message.payload_size; ++i)
                WD_TEST_CHECK(message.payload[i] == (uint8_t)(i * 31u));
            wd_tcp_message_release(&message);
        }
        if (atomic_load_explicit(&m->producer_done, memory_order_acquire) && m->received_video == m->admitted_video &&
            m->received_audio == m->admitted_audio)
            return NULL;
        if (!video_result && !audio_result)
            media_poll(m->video.client, m->audio.client);
    }
    WD_TEST_CHECK(0);
    return NULL;
}

static uint64_t media_measure(struct media_phase* m, unsigned int seconds) {
    m->admitted_video = m->admitted_audio = m->received_video = m->received_audio = 0;
    atomic_store_explicit(&m->producer_done, false, memory_order_relaxed);
    const uint64_t start       = wd_now_ns();
    const uint64_t offer_until = start + seconds * WD_NSEC_PER_SEC;
    m->deadline_ns             = offer_until + WD_PERF_MEDIA_DRAIN_SECONDS * WD_NSEC_PER_SEC;
    pthread_t reader;
    WD_TEST_CHECK(!pthread_create(&reader, NULL, media_receive, m));
    struct wd_video_frame_payload_header header = {
        .session_id       = 1,
        .connection_token = 7,
        .content_epoch    = 1,
        .codec            = WD_VIDEO_CODEC_H265,
        .flags            = WD_VIDEO_FRAME_KEYFRAME | WD_VIDEO_FRAME_CONFIG,
        .width            = 800,
        .height           = 600,
        .coded_width      = 800,
        .coded_height     = 608,
        .data_size        = (uint32_t)wd_buffer_size(m->video_data),
    };
    while (wd_now_ns() < m->deadline_ns)
    {
        uint64_t now     = wd_now_ns();
        bool     offered = false;
        if (now < offer_until && !wd_security_auxiliary_queued(m->video.server))
        {
            header.frame_id = m->video_base + ++m->admitted_video;
            WD_TEST_CHECK(!wd_security_auxiliary_queue_video(m->video.server, &header, m->video_data, 0, now));
            offered = true;
        }
        if (now < offer_until && !wd_security_auxiliary_queued(m->audio.server))
        {
            const uint64_t    sequence = m->audio_base + ++m->admitted_audio;
            struct wd_buffer* packet =
                audio_packet_frame(1, sequence, (sequence - 1u) * WD_AUDIO_FRAME_SAMPLES_DEFAULT, 0, WD_PERF_AUDIO_PACKET_BYTES);
            WD_TEST_CHECK(!wd_security_auxiliary_queue(m->audio.server, packet, now));
            wd_buffer_release(packet);
            offered = true;
        }
        struct wd_tcp_message message;
        int                   video_result = aux_step(m->video.server, &message);
        int                   audio_result = aux_step(m->audio.server, &message);
        WD_TEST_CHECK((video_result == 0 || video_result == 2) && (audio_result == 0 || audio_result == 2));
        if (now >= offer_until && !media_pending(m->video.server) && !media_pending(m->audio.server))
            break;
        if (!video_result && !audio_result && !offered)
            media_poll(m->video.server, m->audio.server);
    }
    WD_TEST_CHECK(!media_pending(m->video.server) && !media_pending(m->audio.server));
    atomic_store_explicit(&m->producer_done, true, memory_order_release);
    WD_TEST_CHECK(!pthread_join(reader, NULL));
    WD_TEST_CHECK(m->admitted_video && m->admitted_audio && m->admitted_video == m->received_video &&
                  m->admitted_audio == m->received_audio);
    return wd_now_ns() - start;
}

static void media_benchmark(const struct fixture* original, const struct wd_security_credential* credential, unsigned int warmup,
                            unsigned int seconds) {
    struct fixture           f = *original;
    struct paths             paths;
    struct pair              p  = benchmark_probe_setup(&f, credential, wd_security_probe_fallback_payload(), &paths);
    struct wd_security_keys* ck = wd_security_control_keys(p.client);
    struct wd_security_keys* sk = wd_security_control_keys(p.server);
    WD_TEST_CHECK(!wd_security_keys_allow(ck, WD_SECURITY_CHANNEL_VIDEO, 1) && !wd_security_keys_allow(sk, WD_SECURITY_CHANNEL_VIDEO, 1));
    WD_TEST_CHECK(!wd_security_keys_allow(ck, WD_SECURITY_CHANNEL_AUDIO, 1) && !wd_security_keys_allow(sk, WD_SECURITY_CHANNEL_AUDIO, 1));
    struct media_phase phase = {.video = aux_connect(&f, p, WD_SECURITY_CHANNEL_VIDEO, 7), .audio = audio_connect(&f, p)};
    atomic_init(&phase.producer_done, false);
    WD_TEST_CHECK(!wd_security_auxiliary_set_video_codec(phase.video.client, WD_VIDEO_CODEC_H265));
    WD_TEST_CHECK(!wd_security_auxiliary_set_video_codec(phase.video.server, WD_VIDEO_CODEC_H265));
    aux_candidate(phase.video);
    aux_finish(phase.video);
    WD_TEST_CHECK(!wd_security_control_mark_active(p.client, wd_now_ns()) && !wd_security_control_mark_active(p.server, wd_now_ns()));
    struct wd_buffer* config = audio_config_frame(1);
    WD_TEST_CHECK(!wd_security_auxiliary_queue(phase.audio.server, config, wd_now_ns()));
    aux_deliver(phase.audio, phase.audio.server, phase.audio.client, config, WD_MSG_AUDIO_CONFIG);
    wd_buffer_release(config);

    struct wd_buffer* video_data = wd_buffer_alloc(WD_PERF_VIDEO_FRAME_BYTES);
    WD_TEST_CHECK(video_data);
    uint8_t* bytes = wd_buffer_data(video_data);
    for (size_t i = 0; i < WD_PERF_VIDEO_FRAME_BYTES; ++i)
        bytes[i] = (uint8_t)(i * 17u);
    phase.video_data = video_data;
    if (warmup)
    {
        (void)media_measure(&phase, warmup);
        phase.video_base = phase.admitted_video;
        phase.audio_base = phase.admitted_audio;
    }

    struct wd_security_tcp_metrics video_before, audio_before, video_after, audio_after;
    wd_security_auxiliary_get_metrics(phase.video.server, &video_before);
    wd_security_auxiliary_get_metrics(phase.audio.server, &audio_before);
    uint64_t elapsed = media_measure(&phase, seconds);
    wd_security_auxiliary_get_metrics(phase.video.server, &video_after);
    wd_security_auxiliary_get_metrics(phase.audio.server, &audio_after);
    puts("schema,channel,elapsed_ns,admitted,peer_validated,payload_bytes,protected_bytes,send_backpressure");
    printf("1,video,%llu,%llu,%llu,%llu,%llu,%llu\n", (unsigned long long)elapsed, (unsigned long long)phase.admitted_video,
           (unsigned long long)phase.received_video, (unsigned long long)(phase.received_video * WD_PERF_VIDEO_FRAME_BYTES),
           (unsigned long long)(video_after.socket_sent_bytes - video_before.socket_sent_bytes),
           (unsigned long long)(video_after.send_backpressure - video_before.send_backpressure));
    printf("1,audio,%llu,%llu,%llu,%llu,%llu,%llu\n", (unsigned long long)elapsed, (unsigned long long)phase.admitted_audio,
           (unsigned long long)phase.received_audio, (unsigned long long)(phase.received_audio * WD_PERF_AUDIO_PACKET_BYTES),
           (unsigned long long)(audio_after.socket_sent_bytes - audio_before.socket_sent_bytes),
           (unsigned long long)(audio_after.send_backpressure - audio_before.send_backpressure));
    wd_buffer_release(video_data);
    aux_destroy(phase.audio);
    aux_destroy(phase.video);
    path_cleanup(paths);
    destroy_pair(p);
    wd_security_auth_pool_destroy(f.pool);
}

#ifdef WD_PERF_SECURE_UDP
static int benchmark_uring_case(const struct fixture* original, const struct wd_security_credential* credential, uint16_t payload,
                                unsigned int repeat, unsigned int packets, unsigned int warmup, unsigned int batch) {
    struct fixture                                 f = *original;
    struct paths                                   paths;
    struct pair                                    p     = benchmark_probe_setup(&f, credential, payload, &paths);
    const struct wd_throughput_probe_start_payload probe = {
        .session_id       = 1,
        .connection_token = 7,
        .probe_count      = UINT8_MAX,
        .payload_size     = payload,
        .duration_ms      = WD_THROUGHPUT_PROBE_DURATION_MS,
    };
    struct wd_buffer* start = probe_frame(WD_MSG_THROUGHPUT_PROBE_START, &probe, sizeof(probe));
    queue(p.server, start);
    deliver(&f, p, p.server, p.client, start, WD_MSG_THROUGHPUT_PROBE_START);
    wd_buffer_release(start);
    const uint32_t                   wire_size = payload + WD_UDP_TILE_HEADER_MIN_SIZE + WD_SECURITY_UDP_OVERHEAD_BYTES;
    struct wd_perf_secure_udp_result totals;
    int rc = wd_perf_secure_udp_run(paths.server, paths.client, paths.client_fd, packets, warmup, batch, wire_size, &totals);
    if (!rc)
    {
        probe_wait(paths.client);
        struct wd_buffer* report = NULL;
        WD_TEST_CHECK(!wd_security_probe_report(paths.client, wd_now_ns(), &report));
        queue(p.client, report);
        deliver(&f, p, p.client, p.server, report, WD_MSG_THROUGHPUT_PROBE_RESULT);
        wd_buffer_release(report);
        struct wd_security_probe_metrics tx, rx;
        wd_security_probe_get_metrics(p.server, WD_SECURITY_UDP_DOMAIN_MAIN, &tx);
        wd_security_probe_get_metrics(p.client, WD_SECURITY_UDP_DOMAIN_MAIN, &rx);
        WD_TEST_CHECK(tx.finished && rx.finished && !tx.outstanding && tx.packets == totals.completed + warmup &&
                      rx.packets == totals.validated + warmup && tx.wire_bytes == totals.wire_bytes + (uint64_t)warmup * wire_size &&
                      rx.wire_bytes == tx.wire_bytes && tx.selected_rate == rx.selected_rate);
        printf("1,%u,%u,%u,%u,%u,%llu,%llu,%llu,%llu,%llu,%llu,%llu,%d,%d\n", repeat, payload, wire_size, batch, warmup,
               (unsigned long long)totals.elapsed_ns, (unsigned long long)totals.offered, (unsigned long long)totals.admitted,
               (unsigned long long)totals.completed, (unsigned long long)totals.validated, (unsigned long long)(totals.validated * payload),
               (unsigned long long)totals.wire_bytes, totals.send_buffer, totals.receive_buffer);
    }
    path_cleanup(paths);
    destroy_pair(p);
    wd_security_auth_pool_destroy(f.pool);
    return rc;
}

static int security_uring_benchmark(const struct fixture* f, const struct wd_security_credential* credential, bool smoke) {
    const uint16_t     payloads[] = {WD_MIN_PROBED_UDP_PAYLOAD, wd_security_probe_fallback_payload(),
                                     wd_security_probe_mtu_payload(WD_NET_MTU_PROBE_JUMBO_BYTES)};
    const unsigned int repeats    = smoke ? 1u : WD_SECURITY_BENCH_DEFAULT_REPEATS;
    const unsigned int packets    = smoke ? 128u : WD_SECURITY_BENCH_DEFAULT_PACKETS;
    const unsigned int warmup     = smoke ? 16u : WD_SECURITY_BENCH_WARMUP_PACKETS;
    const unsigned int batch      = smoke ? 8u : WD_PERF_TRANSPORT_BATCH;
    puts("schema,repeat,payload_size,datagram_bytes,batch,warmup_packets,elapsed_ns,offered,admitted,"
         "kernel_completed,peer_validated,payload_bytes,protected_bytes,sndbuf,rcvbuf");
    for (unsigned int repeat = 0; repeat < repeats; ++repeat)
    {
        for (size_t i = 0; i < sizeof(payloads) / sizeof(payloads[0]); ++i)
        {
            int rc = benchmark_uring_case(f, credential, payloads[i], repeat, packets, warmup, batch);
            if (rc)
                return rc;
        }
    }
    return 0;
}
#endif

int main(int argc, char** argv) {
    struct fixture f = {0};
    WD_TEST_CHECK(wd_security_backend_create(&f.backend) == WD_SECURITY_BACKEND_OK);
    static const unsigned char verifier[] =
        "$argon2id$v=19$m=32,t=3,p=4$MDEyMzQ1Njc4OWFiY2RlZg$bZslpK/t+pHLC4TfFirzMeIMiyNjHAO/7JJGrU2I8uE";
    struct wd_security_credential credential;
    WD_TEST_CHECK(!wd_security_credential_parse(verifier, sizeof(verifier) - 1u, &credential));
    WD_TEST_CHECK(!wd_security_auth_pool_create(&f.pool, f.backend, &credential));
    char temp[PATH_MAX];
    wd_test_security_temp(temp, sizeof(temp), "wd-control");
    int root = wd_security_storage_open_path(temp, 0);
    WD_TEST_CHECK(root >= 0 && !wd_security_identity_init(root));
    EVP_PKEY* key  = NULL;
    X509*     cert = NULL;
    WD_TEST_CHECK(!wd_security_identity_load(root, &key, &cert));
    WD_TEST_CHECK(!wd_security_certificate_pin(cert, &f.pin));
    WD_TEST_CHECK(!wd_security_tls_server_create(&f.profile, key, cert));
    int result = 0;
#ifdef WD_PERF_SECURE_UDP
    if (argc == 2 && (!strcmp(argv[1], "--benchmark-uring") || !strcmp(argv[1], "--benchmark-uring-smoke")))
    {
        result = security_uring_benchmark(&f, &credential, !strcmp(argv[1], "--benchmark-uring-smoke"));
    }
    else
#endif
        if (argc == 2 && !strcmp(argv[1], "--benchmark-media-smoke"))
    { media_benchmark(&f, &credential, 0, 1); }
    else if ((argc == 2 || argc == 3) && !strcmp(argv[1], "--benchmark-media"))
    {
        unsigned long seconds = WD_PERF_MEDIA_SECONDS;
        if (argc == 3)
        {
            char* end = NULL;
            errno     = 0;
            seconds   = strtoul(argv[2], &end, 10);
            WD_TEST_CHECK(!errno && end != argv[2] && !*end && seconds > 0 && seconds <= WD_PERF_MAX_SECONDS);
        }
        media_benchmark(&f, &credential, WD_PERF_WARMUP_SECONDS, (unsigned int)seconds);
    }
    else if (argc == 2 && !strcmp(argv[1], "--loss"))
    {
        loss_reorder_and_reconnect(&f, &credential);
    }
    else if (argc == 2 && (!strcmp(argv[1], "--benchmark") || !strcmp(argv[1], "--benchmark-smoke")))
    {
        security_benchmark(&f, &credential, !strcmp(argv[1], "--benchmark-smoke"));
    }
    else
    {
        WD_TEST_CHECK(argc == 1);
        pending_handshake_pressure(&f, &credential);
        completion_registry_lifetime(&f);
        reconnect(&f, &credential);
        valid(&f);
        auxiliary(&f);
        video(&f);
        plaintext_and_deadline(&f);
        forbidden_dispatch(&f, &credential);
        const unsigned char bad[] = "wrong";
        rejected(&f, bad, sizeof(bad) - 1u, &f.pin, 1);
        struct wd_security_pin pin  = {0};
        const unsigned char    pw[] = "password";
        rejected(&f, pw, sizeof(pw) - 1u, &pin, 0);
    }
    wd_security_tls_server_destroy(f.profile);
    EVP_PKEY_free(key);
    X509_free(cert);
    wd_security_auth_pool_destroy(f.pool);
    wd_security_credential_clear(&credential);
    wd_security_backend_destroy(f.backend);
    int identity = wd_security_storage_open_dir(root, "identity");
    WD_TEST_CHECK(identity >= 0 && unlinkat(identity, "server-key.pem", 0) == 0 && unlinkat(identity, "server-cert.pem", 0) == 0);
    close(identity);
    WD_TEST_CHECK(unlinkat(root, "identity", AT_REMOVEDIR) == 0);
    unlinkat(root, ".lock", 0);
    close(root);
    WD_TEST_CHECK(rmdir(temp) == 0);
    return result;
}
