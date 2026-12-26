#include "waydisplay/wd_endpoint.h"
#include "wd_net_listener.h"

#include "waydisplay/wd_config.h"
#include "waydisplay/wd_net.h"

#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

static bool wd_net_listener_fail(struct wd_net_listener* listener, enum wd_net_listener_stage stage, int error_code,
                                 enum wd_net_listener_stage* failed_stage, int* out_error_code) {
    if (failed_stage)
    {
        *failed_stage = stage;
    }
    if (out_error_code)
    {
        *out_error_code = error_code;
    }
    wd_net_listener_close(listener);
    return false;
}

void wd_net_listener_init(struct wd_net_listener* listener) {
    if (!listener)
    {
        return;
    }

    listener->listen_fd = -1;
    listener->udp_fd    = -1;
    listener->tcp_port  = 0;
    listener->udp_port  = 0;
}

void wd_net_listener_close(struct wd_net_listener* listener) {
    if (!listener)
    {
        return;
    }

    if (listener->listen_fd >= 0)
    {
        close(listener->listen_fd);
    }
    if (listener->udp_fd >= 0)
    {
        close(listener->udp_fd);
    }

    wd_net_listener_init(listener);
}

bool wd_net_listener_open(struct wd_net_listener* listener, uint16_t requested_tcp_port, uint16_t requested_udp_port,
                          const struct wd_endpoint* bind_address, enum wd_net_listener_stage* failed_stage, int* error_code) {
    if (!listener)
    {
        if (failed_stage)
        {
            *failed_stage = WD_NET_LISTENER_STAGE_NONE;
        }
        if (error_code)
        {
            *error_code = EINVAL;
        }
        return false;
    }

    if (listener->listen_fd != -1 || listener->udp_fd != -1 || listener->tcp_port != 0 || listener->udp_port != 0)
    {
        if (failed_stage)
        {
            *failed_stage = WD_NET_LISTENER_STAGE_NONE;
        }
        if (error_code)
        {
            *error_code = EALREADY;
        }
        return false;
    }
    if (failed_stage)
    {
        *failed_stage = WD_NET_LISTENER_STAGE_NONE;
    }
    if (error_code)
    {
        *error_code = 0;
    }

    struct wd_endpoint selected_address = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    if (bind_address)
        selected_address = *bind_address;
    int family          = selected_address.sin_family;
    listener->listen_fd = socket(family, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    if (listener->listen_fd < 0)
    {
        return wd_net_listener_fail(listener, WD_NET_LISTENER_STAGE_TCP_SOCKET, errno, failed_stage, error_code);
    }

    const int yes = 1;
    /* Linux TCP sockets inherit NODELAY from the listener, including
     * connections accepted through authenticated auxiliary admission. */
    (void)setsockopt(listener->listen_fd, IPPROTO_TCP, TCP_NODELAY, &yes, sizeof(yes));
    if (setsockopt(listener->listen_fd, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes)) < 0)
    {
        return wd_net_listener_fail(listener, WD_NET_LISTENER_STAGE_TCP_REUSEADDR, errno, failed_stage, error_code);
    }

    struct wd_endpoint tcp_address = selected_address;
    tcp_address.sin_port           = htons(requested_tcp_port);
    if (family == AF_INET6 && setsockopt(listener->listen_fd, IPPROTO_IPV6, IPV6_V6ONLY, &yes, sizeof(yes)) < 0)
        return wd_net_listener_fail(listener, WD_NET_LISTENER_STAGE_TCP_BIND, errno, failed_stage, error_code);
    if (bind(listener->listen_fd, (struct sockaddr*)&tcp_address, wd_endpoint_len(&tcp_address)) < 0)
    {
        return wd_net_listener_fail(listener, WD_NET_LISTENER_STAGE_TCP_BIND, errno, failed_stage, error_code);
    }

    if (listen(listener->listen_fd, WD_NET_LISTEN_BACKLOG) < 0)
    {
        return wd_net_listener_fail(listener, WD_NET_LISTENER_STAGE_TCP_LISTEN, errno, failed_stage, error_code);
    }

    socklen_t tcp_address_size = sizeof(tcp_address);
    if (getsockname(listener->listen_fd, (struct sockaddr*)&tcp_address, &tcp_address_size) < 0)
    {
        return wd_net_listener_fail(listener, WD_NET_LISTENER_STAGE_TCP_GETSOCKNAME, errno, failed_stage, error_code);
    }
    if (tcp_address_size != wd_endpoint_len(&tcp_address))
    {
        return wd_net_listener_fail(listener, WD_NET_LISTENER_STAGE_TCP_GETSOCKNAME, EIO, failed_stage, error_code);
    }
    listener->tcp_port = ntohs(tcp_address.sin_port);
    if (listener->tcp_port == 0)
    {
        return wd_net_listener_fail(listener, WD_NET_LISTENER_STAGE_TCP_GETSOCKNAME, EIO, failed_stage, error_code);
    }

    listener->udp_fd = socket(family, SOCK_DGRAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    if (listener->udp_fd < 0)
    {
        return wd_net_listener_fail(listener, WD_NET_LISTENER_STAGE_UDP_SOCKET, errno, failed_stage, error_code);
    }

    struct wd_endpoint udp_address = selected_address;
    udp_address.sin_port           = htons(requested_udp_port);
    if (family == AF_INET6 && setsockopt(listener->udp_fd, IPPROTO_IPV6, IPV6_V6ONLY, &yes, sizeof(yes)) < 0)
        return wd_net_listener_fail(listener, WD_NET_LISTENER_STAGE_UDP_BIND, errno, failed_stage, error_code);
    if (bind(listener->udp_fd, (struct sockaddr*)&udp_address, wd_endpoint_len(&udp_address)) < 0)
    {
        return wd_net_listener_fail(listener, WD_NET_LISTENER_STAGE_UDP_BIND, errno, failed_stage, error_code);
    }

    socklen_t udp_address_size = sizeof(udp_address);
    if (getsockname(listener->udp_fd, (struct sockaddr*)&udp_address, &udp_address_size) < 0)
    {
        return wd_net_listener_fail(listener, WD_NET_LISTENER_STAGE_UDP_GETSOCKNAME, errno, failed_stage, error_code);
    }
    if (udp_address_size != wd_endpoint_len(&udp_address))
    {
        return wd_net_listener_fail(listener, WD_NET_LISTENER_STAGE_UDP_GETSOCKNAME, EIO, failed_stage, error_code);
    }
    listener->udp_port = ntohs(udp_address.sin_port);
    if (listener->udp_port == 0)
    {
        return wd_net_listener_fail(listener, WD_NET_LISTENER_STAGE_UDP_GETSOCKNAME, EIO, failed_stage, error_code);
    }

    return true;
}

const char* wd_net_listener_stage_name(enum wd_net_listener_stage stage) {
    switch (stage)
    {
    case WD_NET_LISTENER_STAGE_NONE:
        return "none";
    case WD_NET_LISTENER_STAGE_TCP_SOCKET:
        return "TCP socket";
    case WD_NET_LISTENER_STAGE_TCP_REUSEADDR:
        return "TCP SO_REUSEADDR";
    case WD_NET_LISTENER_STAGE_TCP_BIND:
        return "TCP bind";
    case WD_NET_LISTENER_STAGE_TCP_LISTEN:
        return "TCP listen";
    case WD_NET_LISTENER_STAGE_TCP_GETSOCKNAME:
        return "TCP getsockname";
    case WD_NET_LISTENER_STAGE_UDP_SOCKET:
        return "UDP socket";
    case WD_NET_LISTENER_STAGE_UDP_BIND:
        return "UDP bind";
    case WD_NET_LISTENER_STAGE_UDP_GETSOCKNAME:
        return "UDP getsockname";
    default:
        return "unknown";
    }
}
