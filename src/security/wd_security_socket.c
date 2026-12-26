#include "waydisplay/wd_endpoint.h"
#include "wd_security_socket.h"

#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <openssl/crypto.h>
#include <unistd.h>

uint64_t wd_security_after(uint64_t now, uint64_t duration) {
    return now > UINT64_MAX - duration ? UINT64_MAX : now + duration;
}
uint64_t wd_security_ms_ns(uint64_t ms) {
    return ms > UINT64_MAX / WD_NSEC_PER_MSEC ? UINT64_MAX : ms * WD_NSEC_PER_MSEC;
}
uint64_t wd_security_earlier(uint64_t a, uint64_t b) {
    return !a || (b && b < a) ? b : a;
}
int wd_security_socket_validate(int fd, struct wd_endpoint* address) {
    if (fd < 0)
        return -EINVAL;
    struct wd_endpoint peer   = {0};
    socklen_t          length = sizeof(peer);
    if (getpeername(fd, (struct sockaddr*)&peer, &length) < 0)
        return -errno;
    if (!wd_endpoint_valid(&peer, length))
        return -EINVAL;
    int type;
    length = sizeof(type);
    if (getsockopt(fd, SOL_SOCKET, SO_TYPE, &type, &length) < 0)
        return -errno;
    if (type != SOCK_STREAM)
        return -EINVAL;
    int flags = fcntl(fd, F_GETFD);
    if (flags < 0)
        return -errno;
    if (!(flags & FD_CLOEXEC))
        return -EINVAL;
    if (address)
        *address = peer;
    return 0;
}
void wd_security_socket_close(struct wd_security_socket* s) {
    if (s->tls)
        wd_security_tls_get_metrics(s->tls, &s->metrics.tls);
    if (s->fd >= 0)
    {
        close(s->fd);
        s->fd = -1;
    }
    OPENSSL_cleanse(s->output, sizeof(s->output));
    s->output_size = s->output_offset = 0;
    s->output_deadline                = 0;
}
void wd_security_socket_move(struct wd_security_socket* destination, struct wd_security_socket* source) {
    *destination = *source;
    *source      = (struct wd_security_socket){.fd = -1};
}
size_t wd_security_socket_pending(const struct wd_security_socket* s) {
    return s->fd >= 0 ? s->output_size - s->output_offset + wd_security_tls_output_pending(s->tls) : 0;
}
short wd_security_socket_events(const struct wd_security_socket* s, int receive) {
    if (s->fd < 0)
        return 0;
    short events = 0;
    if (receive && wd_security_tls_input_space(s->tls))
        events |= POLLIN;
    if (wd_security_socket_pending(s))
        events |= POLLOUT;
    return events;
}
/* Retain the exact suffix of a drained TLS record across backpressure. */
int wd_security_socket_output(struct wd_security_socket* s, uint64_t now) {
    if (s->output_offset == s->output_size)
    {
        s->output_offset = s->output_size = 0;
        if (!wd_security_tls_output_pending(s->tls))
        {
            s->output_deadline = 0;
            return 0;
        }
        ssize_t n = wd_security_tls_drain(s->tls, s->output, sizeof(s->output));
        if (n <= 0)
            return n < 0 ? (int)n : -EIO;
        s->output_size = (size_t)n;
    }
    if (!s->output_deadline)
        s->output_deadline = wd_security_after(now, WD_TCP_FRAME_IDLE_TIMEOUT_NS);
    ssize_t n = wd_tcp_socket_write(s->fd, s->output + s->output_offset, s->output_size - s->output_offset, MSG_DONTWAIT);
    if (n == -EAGAIN)
    {
        ++s->metrics.send_backpressure;
        return 0;
    }
    if (n == -EINTR)
        return 0;
    if (n <= 0)
        return n < 0 ? (int)n : -EPIPE;
    s->metrics.socket_sent_bytes = wd_security_metric_add(s->metrics.socket_sent_bytes, (uint64_t)n);
    s->output_offset += (size_t)n;
    s->output_deadline = wd_security_socket_pending(s) ? wd_security_after(now, WD_TCP_FRAME_IDLE_TIMEOUT_NS) : 0;
    return 1;
}
void wd_security_socket_arm(struct wd_security_socket* s, uint64_t now) {
    if (!s->output_deadline && wd_security_socket_pending(s))
        s->output_deadline = wd_security_after(now, WD_TCP_FRAME_IDLE_TIMEOUT_NS);
}
int wd_security_socket_input(struct wd_security_socket* s) {
    unsigned char data[WD_SECURITY_TCP_IO_CHUNK_BYTES];
    size_t        space = wd_security_tls_input_space(s->tls);
    if (!space)
        return 0;
    if (space > sizeof(data))
        space = sizeof(data);
    ssize_t n = wd_tcp_socket_read(s->fd, data, space, MSG_DONTWAIT);
    if (n == -EAGAIN || n == -EINTR)
        return 0;
    if (n <= 0)
        return n < 0 ? (int)n : -EPIPE;
    s->metrics.socket_received_bytes = wd_security_metric_add(s->metrics.socket_received_bytes, (uint64_t)n);
    return wd_security_tls_feed(s->tls, data, (size_t)n) == n ? 1 : -EIO;
}

void wd_security_socket_get_metrics(const struct wd_security_socket* s, struct wd_security_tcp_metrics* out) {
    *out = s->metrics;
    if (s->tls)
        wd_security_tls_get_metrics(s->tls, &out->tls);
}
