#include "waydisplay/wd_endpoint.h"
#include "client_async_udp.hpp"

#include "waydisplay/wd_config.h"
#include "waydisplay/wd_io_uring.h"
#include "waydisplay/wd_io_uring_policy.h"
#include "waydisplay/wd_log.h"
#include "waydisplay/wd_uring_perf.h"

#include <algorithm>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <liburing.h>
#include <mutex>
#include <new>
#include <unistd.h>
#include <utility>
#include <vector>

namespace waydisplay {
namespace {

char        g_cancel_cqe_tag;
void* const CANCEL_CQE = &g_cancel_cqe_tag;

struct Buffer {
    WD_UP_REQUEST
    std::vector<uint8_t> bytes;
    wd_endpoint          source{};
    iovec                iov{};
    msghdr               message{};
    bool                 delivering       = false;
    bool                 prepared         = false;
    bool                 submitted        = false;
    bool                 cancel_requested = false;
};

bool set_blocking(int fd) {
    int flags = fcntl(fd, F_GETFL, 0);
    if (flags < 0)
    {
        return false;
    }
    if ((flags & O_NONBLOCK) == 0)
    {
        return true;
    }
    return fcntl(fd, F_SETFL, flags & ~O_NONBLOCK) == 0;
}

bool is_transient_receive_error(int err) {
    return err == EAGAIN || err == EINTR || err == ECANCELED;
}

} // namespace

struct ClientAsyncUdpReceiver {
    std::mutex mutex;
    io_uring   ring{};
    WD_UP_OWNER
    bool ring_ready  = false;
    int  fd          = -1;
    bool with_source = false;

    std::vector<Buffer>  buffers;
    std::vector<Buffer*> prepared;

    uint64_t inflight              = 0;
    uint64_t inflight_max          = 0;
    uint64_t inflight_interval_max = 0;
    uint64_t submitted             = 0;
    uint64_t retired               = 0;
    uint64_t completed             = 0;
    uint64_t failed                = 0;
    uint64_t submit_failed         = 0;
    uint64_t cancels               = 0;
    uint64_t accounting_errors     = 0;
    uint32_t cancel_submit_pending = 0;
    bool     fatal                 = false;
};

namespace {

void clear_prepared_locked(ClientAsyncUdpReceiver* receiver) {
    if (!receiver)
    {
        return;
    }
    for (Buffer* buffer : receiver->prepared)
    {
        if (buffer)
        {
            buffer->prepared = false;
        }
    }
    receiver->prepared.clear();
}

bool prepare_receive_locked(ClientAsyncUdpReceiver* receiver, Buffer& buffer) {
    if (!receiver || !receiver->ring_ready || receiver->fd < 0 || buffer.prepared || buffer.submitted || buffer.delivering ||
        buffer.bytes.empty())
    {
        return false;
    }

    io_uring_sqe* sqe = WD_UP_GET(receiver);
    if (!sqe)
    {
        return false;
    }

    if (receiver->with_source)
    {
        buffer.source              = {};
        buffer.iov                 = {buffer.bytes.data(), buffer.bytes.size()};
        buffer.message             = {};
        buffer.message.msg_name    = &buffer.source;
        buffer.message.msg_namelen = sizeof(buffer.source);
        buffer.message.msg_iov     = &buffer.iov;
        buffer.message.msg_iovlen  = 1;
        io_uring_prep_recvmsg(sqe, receiver->fd, &buffer.message, 0);
    }
    else
    {
        io_uring_prep_recv(sqe, receiver->fd, buffer.bytes.data(), buffer.bytes.size(), 0);
    }
    io_uring_sqe_set_data(sqe, &buffer);
    WD_UP_PREPARED(receiver, &buffer);

    buffer.prepared = true;
    receiver->prepared.push_back(&buffer);
    return true;
}

bool flush_prepared_locked(ClientAsyncUdpReceiver* receiver) {
    if (!receiver || !receiver->ring_ready || receiver->fatal || receiver->prepared.empty())
    {
        return receiver && !receiver->fatal;
    }

    const size_t                      prepared_count = receiver->prepared.size();
    const int                         rc             = WD_UP_SUBMIT(receiver);
    const wd_io_uring_submit_progress progress       = wd_io_uring_submit_result(rc);
    if (progress == WD_IO_URING_SUBMIT_RETRY)
    {
        if (rc < 0)
        {
            receiver->submit_failed++;
        }
        return true;
    }
    if (progress == WD_IO_URING_SUBMIT_FAILED)
    {
        receiver->submit_failed += prepared_count;
        receiver->fatal = true;
        clear_prepared_locked(receiver);
        return false;
    }

    const size_t submitted_now = std::min<size_t>(static_cast<size_t>(rc), prepared_count);
    for (size_t i = 0; i < submitted_now; ++i)
    {
        Buffer* buffer = receiver->prepared[i];
        if (!buffer || !buffer->prepared)
        {
            continue;
        }
        buffer->prepared  = false;
        buffer->submitted = true;
        receiver->inflight++;
        receiver->submitted++;
        if (receiver->inflight > receiver->inflight_max)
        {
            receiver->inflight_max = receiver->inflight;
        }
        if (receiver->inflight > receiver->inflight_interval_max)
        {
            receiver->inflight_interval_max = receiver->inflight;
        }
    }

    if (submitted_now != 0)
    {
        receiver->prepared.erase(receiver->prepared.begin(), receiver->prepared.begin() + static_cast<std::ptrdiff_t>(submitted_now));
    }
    return true;
}

bool post_receives_locked(ClientAsyncUdpReceiver* receiver) {
    if (!receiver || !receiver->ring_ready || receiver->fatal)
    {
        return false;
    }

    if (!receiver->prepared.empty())
    {
        return flush_prepared_locked(receiver);
    }

    for (Buffer& buffer : receiver->buffers)
    {
        if (buffer.prepared || buffer.submitted || buffer.delivering)
        {
            continue;
        }
        if (!prepare_receive_locked(receiver, buffer))
        {
            break;
        }
    }

    return flush_prepared_locked(receiver);
}

bool submit_prepared_for_shutdown_locked(ClientAsyncUdpReceiver* receiver) {
    if (!receiver || !receiver->ring_ready || receiver->prepared.empty())
    {
        return receiver && receiver->prepared.empty();
    }

    const size_t                      prepared_count = receiver->prepared.size();
    const int                         rc             = WD_UP_SUBMIT(receiver);
    const wd_io_uring_submit_progress progress       = wd_io_uring_submit_result(rc);
    if (progress != WD_IO_URING_SUBMIT_ACCEPTED)
    {
        if (progress == WD_IO_URING_SUBMIT_FAILED || rc < 0)
        {
            receiver->submit_failed++;
        }
        return false;
    }

    const size_t submitted_now = std::min<size_t>(static_cast<size_t>(rc), prepared_count);
    for (size_t i = 0; i < submitted_now; ++i)
    {
        Buffer* buffer = receiver->prepared[i];
        if (!buffer || !buffer->prepared)
        {
            continue;
        }
        buffer->prepared  = false;
        buffer->submitted = true;
        receiver->inflight++;
        receiver->submitted++;
        receiver->inflight_max          = std::max(receiver->inflight_max, receiver->inflight);
        receiver->inflight_interval_max = std::max(receiver->inflight_interval_max, receiver->inflight);
    }
    receiver->prepared.erase(receiver->prepared.begin(), receiver->prepared.begin() + static_cast<std::ptrdiff_t>(submitted_now));
    return receiver->prepared.empty();
}

bool has_submitted_locked(const ClientAsyncUdpReceiver* receiver) {
    if (!receiver)
    {
        return false;
    }
    for (const Buffer& buffer : receiver->buffers)
    {
        if (buffer.submitted)
        {
            return true;
        }
    }
    return false;
}

void check_accounting_locked(ClientAsyncUdpReceiver* receiver) {
    if (receiver && receiver->submitted != receiver->retired + receiver->inflight)
    {
        receiver->accounting_errors++;
    }
}

void mark_buffer_complete_locked(ClientAsyncUdpReceiver* receiver, Buffer* buffer) {
    if (buffer && buffer->submitted)
    {
        buffer->submitted        = false;
        buffer->cancel_requested = false;
        if (receiver)
        {
            receiver->retired++;
            if (receiver->inflight > 0)
            {
                receiver->inflight--;
            }
            else
            {
                receiver->accounting_errors++;
            }
            check_accounting_locked(receiver);
        }
    }
}

void request_cancels_locked(ClientAsyncUdpReceiver* receiver) {
    if (!receiver || !receiver->ring_ready)
    {
        return;
    }

    std::vector<Buffer*> requested;
    requested.reserve(receiver->buffers.size());
    for (Buffer& buffer : receiver->buffers)
    {
        if (!buffer.submitted || buffer.cancel_requested)
        {
            continue;
        }
        io_uring_sqe* sqe = WD_UP_GET(receiver);
        if (!sqe)
        {
            break;
        }
        io_uring_prep_cancel(sqe, &buffer, 0);
        io_uring_sqe_set_data(sqe, CANCEL_CQE);
        WD_UP_CANCEL(receiver);
        buffer.cancel_requested = true;
        receiver->cancel_submit_pending++;
        requested.push_back(&buffer);
    }

    if (receiver->cancel_submit_pending == 0)
    {
        return;
    }

    const int                         submitted = WD_UP_SUBMIT(receiver);
    const wd_io_uring_submit_progress progress  = wd_io_uring_submit_result(submitted);
    if (progress == WD_IO_URING_SUBMIT_ACCEPTED)
    {
        const uint32_t submitted_now = std::min<uint32_t>(static_cast<uint32_t>(submitted), receiver->cancel_submit_pending);
        receiver->cancel_submit_pending -= submitted_now;
        return;
    }

    if (progress == WD_IO_URING_SUBMIT_FAILED)
    {
        receiver->submit_failed++;
        for (Buffer* buffer : requested)
        {
            if (buffer)
            {
                buffer->cancel_requested = false;
            }
        }
        if (!requested.empty())
        {
            const uint32_t abandoned = std::min<uint32_t>(static_cast<uint32_t>(requested.size()), receiver->cancel_submit_pending);
            receiver->cancel_submit_pending -= abandoned;
        }
    }
}

bool drain_destroy_locked(ClientAsyncUdpReceiver* receiver) {
    if (!receiver || !receiver->ring_ready)
    {
        return true;
    }

    for (uint32_t i = 0; (!receiver->prepared.empty() || has_submitted_locked(receiver)) && i < WD_ASYNC_SENDER_DRAIN_LIMIT; ++i)
    {
        if (!receiver->prepared.empty())
        {
            (void)submit_prepared_for_shutdown_locked(receiver);
        }
        if (receiver->prepared.empty())
        {
            request_cancels_locked(receiver);
        }

        io_uring_cqe* cqe = nullptr;
        while (WD_UP_PEEK(receiver, &cqe) == 0 && cqe)
        {
            void* data = io_uring_cqe_get_data(cqe);
            if (data == CANCEL_CQE)
            {
                WD_UP_CANCEL_COMPLETE(receiver, cqe);
                receiver->cancels++;
            }
            else
            {
                auto* buffer = static_cast<Buffer*>(data);
                WD_UP_COMPLETE(receiver, buffer, cqe);
                mark_buffer_complete_locked(receiver, buffer);
            }
            WD_UP_SEEN(receiver, cqe);
            cqe = nullptr;
        }

        if (receiver->prepared.empty() && !has_submitted_locked(receiver))
        {
            break;
        }
        usleep(WD_ASYNC_SENDER_DRAIN_SLEEP_US);
    }

    return receiver->prepared.empty() && !has_submitted_locked(receiver);
}

ClientAsyncUdpReceiver* create_receiver(int fd, uint32_t entries, size_t packet_size, bool with_source) {
    if (fd < 0)
    {
        return nullptr;
    }
    if (entries == 0)
    {
        entries = WD_CLIENT_ASYNC_UDP_DEFAULT_RING_ENTRIES;
    }
    if (entries < WD_ASYNC_MIN_RING_ENTRIES)
    {
        entries = WD_ASYNC_MIN_RING_ENTRIES;
    }
    if (packet_size == 0)
    {
        packet_size = WD_CLIENT_ASYNC_UDP_DEFAULT_PACKET_BYTES;
    }

    auto* receiver = new (std::nothrow) ClientAsyncUdpReceiver();
    if (!receiver)
    {
        return nullptr;
    }

    receiver->fd          = fd;
    receiver->with_source = with_source;
    const uint32_t receive_op = with_source ? WD_IO_URING_OPERATION_RECVMSG : WD_IO_URING_OPERATION_RECV;
    receiver->ring_ready = wd_io_uring_try_init(&receiver->ring, entries, receive_op | WD_IO_URING_OPERATION_ASYNC_CANCEL,
                                                "client UDP receiver");
    receiver->buffers.resize(receiver->ring_ready ? entries : 1);
    for (Buffer& buffer : receiver->buffers)
    {
        buffer.bytes.resize(packet_size);
    }
    if (!receiver->ring_ready)
    {
        return receiver;
    }
    receiver->prepared.reserve(entries);

    if (!set_blocking(fd))
    {
        WD_UP_EXIT(receiver, "client_async_udp");
        delete receiver;
        return nullptr;
    }

    if (!post_receives_locked(receiver))
    {
        if (!drain_destroy_locked(receiver))
        {
            WD_LOG_ERROR("client UDP io_uring setup timed out; forcing ring teardown");
        }
        WD_UP_EXIT(receiver, "client_async_udp");
        delete receiver;
        return nullptr;
    }
    return receiver;
}

} // namespace

ClientAsyncUdpReceiver* client_async_udp_receiver_create(int fd, uint32_t entries, size_t packet_size) {
    return create_receiver(fd, entries, packet_size, false);
}

ClientAsyncUdpReceiver* client_async_udp_receiver_create_from(int fd, uint32_t entries, size_t packet_size) {
    return create_receiver(fd, entries, packet_size, true);
}

void client_async_udp_receiver_destroy(ClientAsyncUdpReceiver* receiver, ClientAsyncUdpReceiverStats* final_stats) {
    if (!receiver)
    {
        return;
    }

    {
        std::lock_guard<std::mutex> lock(receiver->mutex);
        const bool                  drained = drain_destroy_locked(receiver);
        if (!drained)
        {
            /* Closing the ring is the terminal ownership boundary. Linux
             * cancels outstanding requests when the ring fd is closed, so the
             * UDP socket may be closed or reused only after queue_exit. */
            receiver->fatal = true;
            WD_LOG_ERROR("client UDP io_uring detach timed out; forcing ring teardown");
        }
        if (final_stats)
        {
            final_stats->posted            = receiver->submitted;
            final_stats->retired           = receiver->retired;
            final_stats->completed         = receiver->completed;
            final_stats->failed            = receiver->failed;
            final_stats->submit_failed     = receiver->submit_failed;
            final_stats->cancels           = receiver->cancels;
            final_stats->inflight          = receiver->inflight;
            final_stats->prepared          = receiver->prepared.size();
            final_stats->inflight_max      = receiver->inflight_max;
            final_stats->accounting_errors = receiver->accounting_errors;
            final_stats->fatal             = receiver->fatal;
        }
        if (receiver->ring_ready)
        {
            WD_UP_EXIT(receiver, "client_async_udp");
            receiver->ring_ready = false;
        }
    }

    delete receiver;
}

bool client_async_udp_receiver_ready(ClientAsyncUdpReceiver* receiver) {
    if (!receiver)
    {
        return false;
    }
    std::lock_guard<std::mutex> lock(receiver->mutex);
    return !receiver->fatal;
}

int client_async_udp_receiver_poll_fd(ClientAsyncUdpReceiver* receiver) {
    if (!receiver)
    {
        return -1;
    }
    std::lock_guard<std::mutex> lock(receiver->mutex);
    return receiver->fatal ? -1 : (receiver->ring_ready ? receiver->ring.ring_fd : receiver->fd);
}

namespace {

template <typename Handler> bool drain_receiver(ClientAsyncUdpReceiver* receiver, Handler handler, uint32_t max_packets) {
    if (!receiver)
    {
        return false;
    }

    if (max_packets == 0)
    {
        max_packets = WD_CLIENT_ASYNC_UDP_DEFAULT_DRAIN_BATCH;
    }

    if (!receiver->ring_ready)
    {
        Buffer& buffer = receiver->buffers.front();
        std::unique_lock<std::mutex> lock(receiver->mutex);
        for (uint32_t i = 0; i < max_packets && !receiver->fatal && !buffer.delivering; ++i)
        {
            socklen_t length = sizeof(buffer.source);
            const ssize_t n = recvfrom(receiver->fd, buffer.bytes.data(), buffer.bytes.size(), MSG_DONTWAIT | MSG_TRUNC,
                                       reinterpret_cast<sockaddr*>(&buffer.source), &length);
            if (n < 0)
            {
                if (!is_transient_receive_error(errno)) [[unlikely]]
                {
                    ++receiver->failed;
                    receiver->fatal = true;
                }
                break;
            }
            if (n == 0 || static_cast<size_t>(n) > buffer.bytes.size() ||
                (receiver->with_source && (!wd_endpoint_valid(&buffer.source, length)))) [[unlikely]]
                continue;
            ++receiver->completed;
            buffer.delivering = true;
            lock.unlock();
            const bool ok = handler(buffer, static_cast<size_t>(n));
            lock.lock();
            buffer.delivering = false;
            if (!ok) [[unlikely]]
            {
                ++receiver->failed;
                receiver->fatal = true;
            }
        }
        return !receiver->fatal;
    }

    std::vector<std::pair<Buffer*, int>> completed;
    completed.reserve(std::min<uint32_t>(max_packets, WD_CLIENT_ASYNC_UDP_COMPLETION_RESERVE));

    {
        std::lock_guard<std::mutex> lock(receiver->mutex);
        if (!post_receives_locked(receiver)) [[unlikely]]
        {
            return false;
        }

        for (uint32_t processed = 0; processed < max_packets; ++processed)
        {
            io_uring_cqe* cqe = nullptr;
            if (WD_UP_PEEK(receiver, &cqe) != 0 || !cqe)
            {
                break;
            }

            void* data = io_uring_cqe_get_data(cqe);
            if (data == CANCEL_CQE) [[unlikely]]
            {
                WD_UP_CANCEL_COMPLETE(receiver, cqe);
                receiver->cancels++;
                WD_UP_SEEN(receiver, cqe);
                continue;
            }

            auto* buffer = static_cast<Buffer*>(data);
            WD_UP_COMPLETE(receiver, buffer, cqe);
            mark_buffer_complete_locked(receiver, buffer);

            if (cqe->res > 0) [[likely]]
            {
                receiver->completed++;
                if (buffer && static_cast<size_t>(cqe->res) <= buffer->bytes.size() &&
                    (!receiver->with_source ||
                     (wd_endpoint_valid(&buffer->source, buffer->message.msg_namelen) && !(buffer->message.msg_flags & MSG_TRUNC))))
                    [[likely]]
                {
                    buffer->delivering = true;
                    completed.emplace_back(buffer, cqe->res);
                }
            }
            else if (cqe->res < 0)
            {
                const int err = -cqe->res;
                if (err == ECANCELED)
                {
                    receiver->cancels++;
                }
                else if (!is_transient_receive_error(err))
                {
                    receiver->failed++;
                    receiver->fatal = true;
                }
            }

            WD_UP_SEEN(receiver, cqe);
        }
    }

    for (const auto& packet : completed)
    {
        Buffer*   buffer = packet.first;
        const int size   = packet.second;
        if (!handler(*buffer, static_cast<size_t>(size))) [[unlikely]]
        {
            std::lock_guard<std::mutex> lock(receiver->mutex);
            receiver->failed++;
            receiver->fatal = true;
            break;
        }
    }

    std::lock_guard<std::mutex> lock(receiver->mutex);
    for (const auto& packet : completed)
    {
        packet.first->delivering = false;
    }
    return post_receives_locked(receiver) && !receiver->fatal;
}

} // namespace

bool client_async_udp_receiver_drain(ClientAsyncUdpReceiver* receiver, void* userdata, ClientAsyncUdpPacketHandler handler,
                                     uint32_t max_packets) {
    return receiver && !receiver->with_source && handler &&
           drain_receiver(receiver, [=](Buffer& buffer, size_t size) { return handler(userdata, buffer.bytes.data(), size); }, max_packets);
}

bool client_async_udp_receiver_drain_from(ClientAsyncUdpReceiver* receiver, void* userdata, ClientAsyncUdpDatagramHandler handler,
                                          uint32_t max_packets) {
    return receiver && receiver->with_source && handler &&
           drain_receiver(
               receiver,
               [=](Buffer& buffer, size_t size) { return handler(userdata, receiver->fd, buffer.source, buffer.bytes.data(), size); },
               max_packets);
}

uint64_t client_async_udp_receiver_take_inflight_max(ClientAsyncUdpReceiver* receiver) {
    if (!receiver)
    {
        return 0;
    }
    std::lock_guard<std::mutex> lock(receiver->mutex);
    const uint64_t              value = receiver->inflight_interval_max;
    receiver->inflight_interval_max   = receiver->inflight;
    return value;
}

ClientAsyncUdpReceiverStats client_async_udp_receiver_stats(ClientAsyncUdpReceiver* receiver) {
    ClientAsyncUdpReceiverStats stats{};
    if (!receiver)
    {
        return stats;
    }

    std::lock_guard<std::mutex> lock(receiver->mutex);
    stats.posted            = receiver->submitted;
    stats.retired           = receiver->retired;
    stats.completed         = receiver->completed;
    stats.failed            = receiver->failed;
    stats.submit_failed     = receiver->submit_failed;
    stats.cancels           = receiver->cancels;
    stats.inflight          = receiver->inflight;
    stats.prepared          = receiver->prepared.size();
    stats.inflight_max      = receiver->inflight_max;
    stats.accounting_errors = receiver->accounting_errors;
    stats.fatal             = receiver->fatal;
    return stats;
}

void client_async_udp_receiver_perf_snapshot(ClientAsyncUdpReceiver* owner, bool begin) {
#if WD_URING_PERF_ENABLED
    if (owner)
    {
        std::lock_guard<std::mutex> lock(owner->mutex);
        auto                        snapshot = owner->perf;
        wd_uring_perf_report(&snapshot, begin ? "client_udp_begin" : "client_udp_end");
    }
#else
    (void)owner;
    (void)begin;
#endif
}

} // namespace waydisplay
