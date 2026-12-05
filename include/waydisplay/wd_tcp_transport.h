#pragma once

#include "waydisplay/wd_async_tcp_policy.h"

#include <sys/socket.h>
#include <sys/uio.h>
#include <errno.h>
#include <limits.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Borrowed, single-owner byte-stream view. The default backend is a socket.
 * An adapter can instead supply already decoded stream bytes (e.g. from a
 * TLS transport owner). Operations are nonblocking: positive byte count,
 * -EAGAIN for backpressure, -EINTR for interruption, other negative errno for
 * failure; read 0 means EOF, write 0 means no further progress is possible.
 * Callbacks must not retain borrowed buffers or advance on a negative result.
 * This view neither owns nor closes a socket or adapter. The owner must keep
 * it valid for the entire frame, and reset the reader when replacing a stream.
 * Do not poll an adapter as though it were a raw socket: decoded bytes may
 * already be available, and progressing TLS can require both read and write.
 */
struct wd_tcp_transport_ops {
    ssize_t (*read_some)(void* context, void* data, size_t size);
    ssize_t (*writev_some)(void* context, const struct iovec* iov, size_t count);
};

struct wd_tcp_transport {
    int fd;
    const struct wd_tcp_transport_ops* ops;
    void* context;
};

static inline struct wd_tcp_transport wd_tcp_transport_socket(int fd) {
    struct wd_tcp_transport transport = {fd, NULL, NULL};
    return transport;
}

static inline struct wd_tcp_transport wd_tcp_transport_adapter(const struct wd_tcp_transport_ops* ops,
                                                                void* context) {
    struct wd_tcp_transport transport = {-1, ops, context};
    return transport;
}

static inline bool wd_tcp_transport_can_read(const struct wd_tcp_transport* transport) {
    return transport && (transport->ops ? transport->ops->read_some != NULL : transport->fd >= 0);
}

/* Inline socket fast path: no queue, allocation, additional copy or dispatch
 * through a function pointer in plaintext mode. Capture errno at the syscall
 * boundary so all byte-stream consumers use the same result convention. */
static inline ssize_t wd_tcp_socket_read(int fd, void* data, size_t size, int flags) {
    const ssize_t result = recv(fd, data, size, flags);
    return result < 0 ? -errno : result;
}

static inline ssize_t wd_tcp_socket_write(int fd, const void* data, size_t size, int flags) {
    const ssize_t result = send(fd, data, size, flags | MSG_NOSIGNAL);
    return result < 0 ? -errno : result;
}

static inline ssize_t wd_tcp_socket_writev(int fd, const struct iovec* iov, size_t count, int flags) {
    if (count == 1)
    {
        return wd_tcp_socket_write(fd, iov[0].iov_base, iov[0].iov_len, flags);
    }
    struct msghdr message;
    memset(&message, 0, sizeof(message));
    message.msg_iov = (struct iovec*)iov;
    message.msg_iovlen = count;
    const ssize_t result = sendmsg(fd, &message, flags | MSG_NOSIGNAL);
    return result < 0 ? -errno : result;
}

static inline ssize_t wd_tcp_transport_read_some(const struct wd_tcp_transport* transport,
                                                 void* data, size_t size) {
    if (!wd_tcp_transport_can_read(transport) || !data || size == 0 || size > (size_t)SSIZE_MAX)
    {
        return -EINVAL;
    }
    const ssize_t result = transport->ops ? transport->ops->read_some(transport->context, data, size) :
        wd_tcp_socket_read(transport->fd, data, size, MSG_DONTWAIT);
    return (result < -INT_MAX || (result > 0 && (size_t)result > size)) ? -EIO : result;
}

/* At most two spans: the serialized frame header/prefix and retained payload.
 * An adapter can accept a short prefix; the queue owner advances its cursor
 * only by that result. Acceptance by an adapter is not socket completion. */
static inline ssize_t wd_tcp_transport_writev_some(const struct wd_tcp_transport* transport,
                                                   const struct iovec* iov, size_t count) {
    if (!transport || !iov || count == 0 || count > 2 ||
        (transport->ops ? !transport->ops->writev_some : transport->fd < 0))
    {
        return -EINVAL;
    }
    size_t size = 0;
    for (size_t i = 0; i < count; ++i)
    {
        if (!iov[i].iov_base || !iov[i].iov_len || iov[i].iov_len > (size_t)SSIZE_MAX - size)
        {
            return -EINVAL;
        }
        size += iov[i].iov_len;
    }
    const ssize_t result = transport->ops ? transport->ops->writev_some(transport->context, iov, count) :
        wd_tcp_socket_writev(transport->fd, iov, count, MSG_DONTWAIT);
    return (result < -INT_MAX || (result > 0 && (size_t)result > size)) ? -EIO : result;
}

/* Construct the same remaining byte ranges for syscall sends and io_uring
 * SENDMSG submissions. No payload copy; the queue retains the original
 * buffers, and the SQE's iovec/msghdr storage until its completion. */
static inline unsigned wd_tcp_frame_iov(const void* prefix, size_t prefix_size,
                                        const void* payload, size_t payload_size,
                                        size_t bytes_sent, struct iovec iov[2]) {
    struct wd_async_tcp_owned_send_plan plan;
    if (!iov || (prefix_size && !prefix) || (payload_size && !payload) ||
        !wd_async_tcp_plan_owned_send(prefix_size, payload_size, bytes_sent, &plan))
    {
        return 0;
    }
    unsigned count = 0;
    if (plan.inline_size)
    {
        iov[count].iov_base = (void*)((const uint8_t*)prefix + plan.inline_offset);
        iov[count++].iov_len = plan.inline_size;
    }
    if (plan.payload_size)
    {
        iov[count].iov_base = (void*)((const uint8_t*)payload + plan.payload_offset);
        iov[count++].iov_len = plan.payload_size;
    }
    return count;
}

#ifdef __cplusplus
}
#endif
