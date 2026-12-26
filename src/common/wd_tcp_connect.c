#define _GNU_SOURCE
#include "waydisplay/wd_endpoint.h"
#include "waydisplay/wd_tcp_connect.h"

#include "waydisplay/wd_protocol_codec.h"
#include "waydisplay/wd_tcp_transport.h"

#include <fcntl.h>
#include <poll.h>
#include <unistd.h>

struct connect_progress {
    uint8_t header[WD_TCP_HEADER_WIRE_SIZE];
    size_t  sent;
    bool    connected;
    bool    done;
};

static uint64_t aux_rtt_ns(uint16_t rtt_ms) {
    uint64_t rtt = rtt_ms ? (uint64_t)rtt_ms * WD_NSEC_PER_MSEC : WD_LINK_RTT_DEFAULT_NS;
    if (rtt < WD_LINK_RTT_MIN_NS)
        rtt = WD_LINK_RTT_MIN_NS;
    if (rtt > WD_LINK_RTT_MAX_NS)
        rtt = WD_LINK_RTT_MAX_NS;
    return rtt;
}

uint64_t wd_tcp_aux_connect_timeout_ns(uint16_t rtt_ms) {
    uint64_t timeout = WD_NET_AUX_CONNECT_BASE_NS + WD_NET_AUX_CONNECT_RTT_MULTIPLIER * aux_rtt_ns(rtt_ms);
    if (timeout < WD_NET_AUX_CONNECT_MIN_NS)
        timeout = WD_NET_AUX_CONNECT_MIN_NS;
    if (timeout > WD_NET_AUX_CONNECT_MAX_NS)
        timeout = WD_NET_AUX_CONNECT_MAX_NS;
    return timeout;
}

uint64_t wd_tcp_aux_accept_timeout_ns(uint16_t rtt_ms) {
    return wd_tcp_aux_connect_timeout_ns(rtt_ms) + WD_NET_AUX_ACCEPT_MARGIN_NS + WD_NET_AUX_ACCEPT_RTT_MULTIPLIER * aux_rtt_ns(rtt_ms);
}

static void fail_request(struct wd_tcp_connect_request* request, struct connect_progress* progress, int error) {
    if (request->fd >= 0)
        close(request->fd);
    request->fd    = -1;
    request->error = error;
    progress->done = true;
}

static bool required_failed(const struct wd_tcp_connect_request* requests, size_t count) {
    for (size_t i = 0; i < count; ++i)
        if (requests[i].required && requests[i].error)
            return true;
    return false;
}

static void progress_request(struct wd_tcp_connect_request* request, struct connect_progress* progress, short events,
                             wd_tcp_connect_configure_fn configure) {
    if (events & POLLNVAL)
    {
        fail_request(request, progress, EBADF);
        return;
    }
    if (!progress->connected)
    {
        int       error = 0;
        socklen_t size  = sizeof(error);
        if (getsockopt(request->fd, SOL_SOCKET, SO_ERROR, &error, &size) < 0)
            error = errno;
        if (error)
        {
            fail_request(request, progress, error);
            return;
        }
        if (!(events & POLLOUT) || (events & (POLLERR | POLLHUP)))
        {
            fail_request(request, progress, ECONNRESET);
            return;
        }
        if (configure && !configure(request->fd, request->label))
        {
            fail_request(request, progress, EIO);
            return;
        }
        progress->connected = true;
    }
    if (events & (POLLERR | POLLHUP))
    {
        fail_request(request, progress, ECONNRESET);
        return;
    }
    if (request->message_type)
    {
        const size_t   total = sizeof(progress->header) + request->payload_size;
        struct iovec   iov[2];
        const unsigned count =
            wd_tcp_frame_iov(progress->header, sizeof(progress->header), request->payload, request->payload_size, progress->sent, iov);
        if (!count)
        {
            fail_request(request, progress, EINVAL);
            return;
        }
        const ssize_t written = wd_tcp_socket_writev(request->fd, iov, count, MSG_DONTWAIT);
        if (written == -EAGAIN || written == -EINTR)
            return;
        if (written <= 0)
        {
            fail_request(request, progress, written < 0 ? (int)-written : EPIPE);
            return;
        }
        progress->sent += (size_t)written;
        if (progress->sent < total)
            return;
    }
    const int flags = fcntl(request->fd, F_GETFL);
    if (flags < 0 || fcntl(request->fd, F_SETFL, flags & ~O_NONBLOCK) < 0)
    {
        fail_request(request, progress, errno);
        return;
    }
    progress->done = true;
}

bool wd_tcp_connect_batch(const struct wd_endpoint* peer, struct wd_tcp_connect_request* requests, size_t count, uint64_t timeout_ns,
                          int control_fd, wd_tcp_connect_configure_fn configure) {
    if (!requests || !peer || !wd_endpoint_len(peer) || !count || count > WD_TCP_CONNECT_BATCH_MAX || !timeout_ns)
        return false;
    struct connect_progress progress[WD_TCP_CONNECT_BATCH_MAX] = {0};
    const uint64_t          now                                = wd_now_ns();
    const uint64_t          deadline                           = timeout_ns > UINT64_MAX - now ? UINT64_MAX : now + timeout_ns;
    for (size_t i = 0; i < count; ++i)
    {
        struct wd_tcp_connect_request* request = &requests[i];
        request->fd                            = -1;
        request->error                         = 0;
        uint32_t wire_size                     = 0;
        if ((request->message_type &&
             (!wd_protocol_payload_wire_size(request->message_type, request->payload, request->payload_size, &wire_size) ||
              wire_size != request->payload_size || !wd_tcp_frame_header_encode(progress[i].header, request->message_type, wire_size))) ||
            (!request->message_type && (request->payload || request->payload_size)))
        {
            fail_request(request, &progress[i], EINVAL);
            continue;
        }
        request->fd = socket(peer->sin_family, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
        if (request->fd < 0)
        {
            fail_request(request, &progress[i], errno);
            continue;
        }
        if (connect(request->fd, (const struct sockaddr*)peer, wd_endpoint_len(peer)) < 0 && errno != EINPROGRESS)
        {
            fail_request(request, &progress[i], errno);
        }
    }
    int batch_error = 0;
    for (;;)
    {
        if (required_failed(requests, count))
        {
            batch_error = ECANCELED;
            break;
        }
        struct pollfd pfds[WD_TCP_CONNECT_BATCH_MAX + 1u];
        size_t        indices[WD_TCP_CONNECT_BATCH_MAX];
        nfds_t        n = 0;
        for (size_t i = 0; i < count; ++i)
        {
            if (!progress[i].done)
            {
                indices[n] = i;
                pfds[n++]  = (struct pollfd){.fd = requests[i].fd, .events = POLLOUT};
            }
        }
        if (!n)
            break;
        const uint64_t current = wd_now_ns();
        if (current >= deadline)
        {
            for (size_t i = 0; i < count; ++i)
                if (!progress[i].done)
                    fail_request(&requests[i], &progress[i], ETIMEDOUT);
            continue;
        }
        const nfds_t pending = n;
        if (control_fd >= 0)
            pfds[n++] = (struct pollfd){.fd = control_fd, .events = POLLRDHUP};
        const uint64_t remaining = deadline - current;
        const uint64_t ms        = remaining / WD_NSEC_PER_MSEC + (remaining % WD_NSEC_PER_MSEC != 0);
        const int      rc        = poll(pfds, n, ms > INT_MAX ? INT_MAX : (int)ms);
        if (rc < 0)
        {
            if (errno == EINTR)
                continue; /* recompute remaining time; never restart deadline */
            batch_error = errno;
            break;
        }
        if (control_fd >= 0 && (pfds[pending].revents & (POLLRDHUP | POLLHUP | POLLERR | POLLNVAL)))
        {
            batch_error = ECONNRESET;
            break;
        }
        if (wd_now_ns() >= deadline)
            continue;
        for (nfds_t j = 0; j < pending; ++j)
        {
            if (pfds[j].revents)
                progress_request(&requests[indices[j]], &progress[indices[j]], pfds[j].revents, configure);
        }
    }
    if (batch_error || required_failed(requests, count))
    {
        for (size_t i = 0; i < count; ++i)
            if (!requests[i].error)
                fail_request(&requests[i], &progress[i], batch_error ? batch_error : ECANCELED);
        return false;
    }
    return true;
}
