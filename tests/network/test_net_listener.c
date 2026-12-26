#include "wd_net_listener.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>

#define CHECK(condition)                                                                                                                   \
    do                                                                                                                                     \
    {                                                                                                                                      \
        if (!(condition))                                                                                                                  \
        {                                                                                                                                  \
            fprintf(stderr, "CHECK failed at %s:%d: %s\n", __FILE__, __LINE__, #condition);                                                \
            exit(1);                                                                                                                       \
        }                                                                                                                                  \
    } while (0)

static struct in_addr socket_address(int fd) {
    struct sockaddr_in address;
    socklen_t          address_size = sizeof(address);
    CHECK(getsockname(fd, (struct sockaddr*)&address, &address_size) == 0);
    CHECK(address_size == sizeof(address));
    return address.sin_addr;
}

int main(void) {
    struct wd_endpoint loopback = {.sin_family = AF_INET};
    CHECK(inet_pton(AF_INET, "127.0.0.1", &loopback.sin_addr) == 1);

    struct wd_net_listener first;
    wd_net_listener_init(&first);
    enum wd_net_listener_stage stage      = WD_NET_LISTENER_STAGE_NONE;
    int                        error_code = 0;

    CHECK(wd_net_listener_open(&first, 0, 0, &loopback, &stage, &error_code));
    CHECK(first.listen_fd >= 0);
    CHECK(first.udp_fd >= 0);
    CHECK(first.tcp_port != 0);
    CHECK(first.udp_port != 0);
    CHECK((fcntl(first.listen_fd, F_GETFD) & FD_CLOEXEC) != 0);
    CHECK((fcntl(first.listen_fd, F_GETFL) & O_NONBLOCK) != 0);
    CHECK((fcntl(first.udp_fd, F_GETFD) & FD_CLOEXEC) != 0);
    CHECK((fcntl(first.udp_fd, F_GETFL) & O_NONBLOCK) != 0);
    CHECK(socket_address(first.listen_fd).s_addr == loopback.sin_addr.s_addr);
    CHECK(socket_address(first.udp_fd).s_addr == loopback.sin_addr.s_addr);

    const int first_tcp_fd = first.listen_fd;
    const int first_udp_fd = first.udp_fd;
    stage                  = WD_NET_LISTENER_STAGE_NONE;
    error_code             = 0;
    CHECK(!wd_net_listener_open(&first, 0, 0, &loopback, &stage, &error_code));
    CHECK(error_code == EALREADY);
    CHECK(first.listen_fd == first_tcp_fd && first.udp_fd == first_udp_fd);

    struct wd_net_listener conflict;
    wd_net_listener_init(&conflict);
    stage      = WD_NET_LISTENER_STAGE_NONE;
    error_code = 0;
    CHECK(!wd_net_listener_open(&conflict, first.tcp_port, 0, &loopback, &stage, &error_code));
    CHECK(stage == WD_NET_LISTENER_STAGE_TCP_BIND);
    CHECK(error_code == EADDRINUSE);
    CHECK(conflict.listen_fd == -1);
    CHECK(conflict.udp_fd == -1);
    CHECK(conflict.tcp_port == 0);
    CHECK(conflict.udp_port == 0);

    // A conflict on UDP must unwind the TCP listener as well.
    CHECK(!wd_net_listener_open(&conflict, 0, first.udp_port, &loopback, &stage, &error_code));
    CHECK(stage == WD_NET_LISTENER_STAGE_UDP_BIND && error_code == EADDRINUSE);
    CHECK(conflict.listen_fd == -1 && conflict.udp_fd == -1);
    CHECK(conflict.tcp_port == 0 && conflict.udp_port == 0);

    struct wd_endpoint     any = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_ANY)};
    struct wd_net_listener exposed;
    wd_net_listener_init(&exposed);
    CHECK(wd_net_listener_open(&exposed, 0, 0, &any, &stage, &error_code));
    CHECK(socket_address(exposed.listen_fd).s_addr == any.sin_addr.s_addr);
    CHECK(socket_address(exposed.udp_fd).s_addr == any.sin_addr.s_addr);
    wd_net_listener_close(&exposed);

    struct wd_net_listener default_loopback;
    wd_net_listener_init(&default_loopback);
    CHECK(wd_net_listener_open(&default_loopback, 0, 0, NULL, &stage, &error_code));
    CHECK(socket_address(default_loopback.listen_fd).s_addr == loopback.sin_addr.s_addr);
    CHECK(socket_address(default_loopback.udp_fd).s_addr == loopback.sin_addr.s_addr);
    wd_net_listener_close(&default_loopback);

    const uint16_t port = first.tcp_port;
    wd_net_listener_close(&first);
    CHECK(wd_net_listener_open(&first, port, port, &loopback, &stage, &error_code));
    CHECK(first.tcp_port == port && first.udp_port == port);
    wd_net_listener_close(&first);
    CHECK(first.listen_fd == -1);
    CHECK(first.udp_fd == -1);
    struct wd_endpoint v6 = {0}, other = {0};
    CHECK(wd_endpoint_parse(&v6, "::1") && wd_endpoint_parse(&other, "::2"));
    CHECK(!wd_endpoint_same_host(&v6, &other));
    if (wd_net_listener_open(&first, 0, 0, &v6, &stage, &error_code))
    {
        socklen_t length = sizeof(other);
        CHECK(getsockname(first.udp_fd, (struct sockaddr*)&other, &length) == 0);
        CHECK(wd_endpoint_valid(&other, length) && wd_endpoint_same_host(&v6, &other) && ntohs(other.sin_port) == first.udp_port);
        wd_net_listener_close(&first);
    }
    else
        CHECK(error_code == EAFNOSUPPORT || error_code == EADDRNOTAVAIL || error_code == EPROTONOSUPPORT);
    return 0;
}
