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
#include <array>
#include <memory>
#include <netinet/udp.h>
#include "udp_multishot.hpp"

namespace waydisplay {
namespace {

char        g_cancel_cqe_tag;
void* const CANCEL_CQE = &g_cancel_cqe_tag;

struct Buffer {
    WD_UP_REQUEST
    std::vector<uint8_t> bytes;
    uint8_t*             view = nullptr;
    alignas(cmsghdr) uint8_t ancillary[64]{};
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
    std::vector<std::pair<Buffer*, int>> completions;
    static constexpr unsigned            batch_size = 16;
    std::array<mmsghdr, batch_size>      messages{};
    size_t                               maximum = 0;
    uint32_t                             drops   = 0;
    bool                                 gro = false, gro_reported = false, single = false;
    std::mutex                           drain_mutex;
#ifdef WD_MODERN_URING
    std::unique_ptr<UdpMultishot> multi;
    unsigned                      multi_entries = 0;
    bool                          defer         = false;
#endif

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
        buffer.message.msg_control    = buffer.ancillary;
        buffer.message.msg_controllen = sizeof(buffer.ancillary);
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
    receiver->maximum         = packet_size;
    const int yes             = 1;
    (void)setsockopt(fd, SOL_SOCKET, SO_RXQ_OVFL, &yes, sizeof(yes));
    const char* mode  = std::getenv("WAYDISPLAY_UDP_RX");
    bool        batch = mode && !strcmp(mode, "batch");
#ifdef UDP_GRO
    const char* gro    = std::getenv("WAYDISPLAY_UDP_GRO");
    int         enable = gro && !strcmp(gro, "1");
    if (setsockopt(fd, IPPROTO_UDP, UDP_GRO, &enable, sizeof(enable)) == 0 && enable)
    {
        receiver->gro = true;
        batch         = true;
    }
#endif
#ifdef WD_MODERN_URING
    if (!batch && mode && (!strcmp(mode, "multi") || !strcmp(mode, "defer")))
    {
        receiver->multi_entries = entries;
        receiver->defer         = !strcmp(mode, "defer");
        batch                   = true;
    }
#endif
    receiver->ring_ready =
        !batch && wd_io_uring_try_init(&receiver->ring, entries, receive_op | WD_IO_URING_OPERATION_ASYNC_CANCEL, "client UDP receiver");
    receiver->buffers.resize(receiver->ring_ready ? entries : ClientAsyncUdpReceiver::batch_size);
    for (Buffer& buffer : receiver->buffers)
    {
        buffer.bytes.resize(receiver->gro ? std::max(packet_size, size_t(65536)) : packet_size);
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
#ifdef WD_MODERN_URING
        if (receiver->multi)
        {
            receiver->multi.reset();
            receiver->retired += receiver->inflight;
            receiver->inflight = 0;
        }
#endif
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

#ifdef WD_MODERN_URING
static void start_multishot_locked(ClientAsyncUdpReceiver* receiver) {
    if (receiver->multi_entries)
    {
        unsigned entries = std::exchange(receiver->multi_entries, 0u);
        auto     multi   = std::make_unique<UdpMultishot>();
        if (multi->start(receiver->fd, entries, receiver->maximum, receiver->defer))
        {
            receiver->multi = std::move(multi);
            ++receiver->submitted;
            receiver->inflight = receiver->inflight_max = receiver->inflight_interval_max = 1;
        }
        else
            WD_LOG_INFO("UDP multishot unavailable, using recvmmsg");
    }
}
#endif

int client_async_udp_receiver_poll_fd(ClientAsyncUdpReceiver* receiver) {
    if (!receiver)
    {
        return -1;
    }
    std::lock_guard<std::mutex> lock(receiver->mutex);
#ifdef WD_MODERN_URING
    if (!receiver->fatal)
        start_multishot_locked(receiver);
    if (!receiver->fatal && receiver->multi)
        return receiver->multi->poll_fd();
#endif
    return receiver->fatal ? -1 : (receiver->ring_ready ? receiver->ring.ring_fd : receiver->fd);
}

namespace {

template <typename Handler> bool drain_receiver(ClientAsyncUdpReceiver* receiver, Handler handler, uint32_t max_packets) {
    if (!receiver)
    {
        return false;
    }

    std::unique_lock<std::mutex> owner(receiver->drain_mutex, std::try_to_lock);
    if (!owner)
        return true; // another reader owns the shared slots
    if (max_packets == 0)
    {
        max_packets = WD_CLIENT_ASYNC_UDP_DEFAULT_DRAIN_BATCH;
    }

    if (!receiver->ring_ready)
    {
        std::unique_lock<std::mutex> lock(receiver->mutex);
        if (receiver->fatal)
            return false;
        auto deliver = [&](const wd_endpoint& source, uint8_t* ptr, size_t n) {
            Buffer packet;
            packet.view   = ptr;
            packet.source = source;
            ++receiver->completed;
            lock.unlock();
            bool ok = handler(packet, n);
            lock.lock();
            if (!ok)
            {
                receiver->fatal = true;
                ++receiver->failed;
            }
            return ok;
        };
#ifdef WD_MODERN_URING
        start_multishot_locked(receiver);
        if (receiver->multi)
        {
            if (receiver->multi->drain(receiver->fd, max_packets, receiver->maximum, receiver->with_source, deliver))
                return true;
            receiver->multi.reset();
            ++receiver->retired;
            receiver->inflight = 0;
            if (receiver->fatal)
                return false;
            WD_LOG_WARN("UDP multishot retired, using recvmmsg");
        }
#endif
        // Persistent slots. Each GRO superpacket is split before source validation
        // by the transport and before any secure datagram is opened.
        while (max_packets)
        {
            auto& msgs = receiver->messages;
            // Never consume a second GRO aggregate after reaching the packet budget.
            unsigned count = receiver->gro || receiver->single ? 1 : std::min(max_packets, ClientAsyncUdpReceiver::batch_size);
            for (unsigned i = 0; i < count; ++i)
            {
                Buffer& slot     = receiver->buffers[i];
                slot.iov         = {slot.bytes.data(), slot.bytes.size()};
                auto& m          = msgs[i].msg_hdr;
                m                = {};
                m.msg_iov        = &slot.iov;
                m.msg_iovlen     = 1;
                m.msg_control    = slot.ancillary;
                m.msg_controllen = sizeof(slot.ancillary);
                if (receiver->with_source)
                {
                    m.msg_name    = &slot.source;
                    m.msg_namelen = sizeof(slot.source);
                }
            }
            int n = receiver->single ? -1 : recvmmsg(receiver->fd, msgs.data(), count, MSG_DONTWAIT | MSG_TRUNC, nullptr);
            if (receiver->single || (n < 0 && (errno == ENOSYS || errno == EPERM)))
            {
                receiver->single = true;
                count            = 1;
                const auto bytes = recvmsg(receiver->fd, &msgs[0].msg_hdr, MSG_DONTWAIT | MSG_TRUNC);
                if (bytes >= 0)
                {
                    msgs[0].msg_len = static_cast<unsigned>(bytes);
                    n               = 1;
                }
            }
            if (n < 0 && !is_transient_receive_error(errno))
            {
                ++receiver->failed;
                receiver->fatal = true;
                return false;
            }
            if (n <= 0)
                break;
            max_packets -= static_cast<unsigned>(n);
            for (int i = 0; i < n; ++i)
            {
                Buffer& slot  = receiver->buffers[i];
                auto&   m     = msgs[i].msg_hdr;
                size_t  bytes = msgs[i].msg_len, segment = bytes;
                if (!bytes || (m.msg_flags & (MSG_TRUNC | MSG_CTRUNC)) || bytes > slot.bytes.size() ||
                    (receiver->with_source && !wd_endpoint_valid(&slot.source, m.msg_namelen)))
                    continue;
                for (auto* c = CMSG_FIRSTHDR(&m); c; c = CMSG_NXTHDR(&m, c))
                {
                    if (c->cmsg_level == SOL_SOCKET && c->cmsg_type == SO_RXQ_OVFL && c->cmsg_len >= CMSG_LEN(sizeof(uint32_t)))
                    {
                        uint32_t drops;
                        memcpy(&drops, CMSG_DATA(c), sizeof(drops));
                        if (drops != receiver->drops)
                        {
                            receiver->drops = drops;
                            WD_LOG_STATS("UDP socket drops=%u", drops);
                        }
                    }
#ifdef UDP_GRO
                    if (receiver->gro && c->cmsg_level == IPPROTO_UDP && c->cmsg_type == UDP_GRO && c->cmsg_len >= CMSG_LEN(sizeof(int)))
                    {
                        int length = 0;
                        memcpy(&length, CMSG_DATA(c), sizeof(length));
                        segment = length > 0 ? static_cast<size_t>(length) : 0;
                    }
#endif
                }
                if (!segment || segment > receiver->maximum)
                    continue;
                if (segment < bytes && !receiver->gro_reported)
                {
                    WD_LOG_INFO("UDP GRO active: segment=%zu", segment);
                    receiver->gro_reported = true;
                }
                for (size_t pos = 0; pos < bytes; pos += segment)
                    if (!deliver(slot.source, slot.bytes.data() + pos, std::min(segment, bytes - pos)))
                        return false;
                const size_t extra = (bytes - 1) / segment;
                max_packets -= static_cast<unsigned>(std::min<size_t>(max_packets, extra));
            }
            if (unsigned(n) < count)
                break;
        }
        return true;
    }

    auto& completed = receiver->completions;
    completed.clear();
    completed.reserve(std::min<uint32_t>(max_packets, WD_CLIENT_ASYNC_UDP_COMPLETION_RESERVE));

    {
        std::lock_guard<std::mutex> lock(receiver->mutex);
        if (!post_receives_locked(receiver)) [[unlikely]]
        {
            return false;
        }

        while (max_packets)
        {
            io_uring_cqe* batch[64];
            unsigned      n = WD_UP_BATCH(receiver, batch, std::min(max_packets, 64u));
            if (!n)
                break;
            for (unsigned i = 0; i < n; ++i)
            {
                io_uring_cqe* cqe = batch[i];

                void* data = io_uring_cqe_get_data(cqe);
                if (data == CANCEL_CQE) [[unlikely]]
                {
                    WD_UP_CANCEL_COMPLETE(receiver, cqe);
                    receiver->cancels++;
                    continue;
                }

                auto* buffer = static_cast<Buffer*>(data);
                WD_UP_COMPLETE(receiver, buffer, cqe);
                mark_buffer_complete_locked(receiver, buffer);

                if (cqe->res > 0) [[likely]]
                {
                    receiver->completed++;
                    if (buffer && static_cast<size_t>(cqe->res) <= buffer->bytes.size() &&
                        (!receiver->with_source || (wd_endpoint_valid(&buffer->source, buffer->message.msg_namelen) &&
                                                    !(buffer->message.msg_flags & MSG_TRUNC)))) [[likely]]
                    {
                        if (receiver->with_source)
                        {
                            for (auto* cm = CMSG_FIRSTHDR(&buffer->message); cm; cm = CMSG_NXTHDR(&buffer->message, cm))
                            {
                                if (cm->cmsg_level == SOL_SOCKET && cm->cmsg_type == SO_RXQ_OVFL &&
                                    cm->cmsg_len >= CMSG_LEN(sizeof(uint32_t)))
                                {
                                    uint32_t drops;
                                    memcpy(&drops, CMSG_DATA(cm), sizeof(drops));
                                    if (drops != receiver->drops)
                                    {
                                        receiver->drops = drops;
                                        WD_LOG_STATS("UDP socket drops=%u", drops);
                                    }
                                }
                            }
                        }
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
            }
            WD_UP_ADVANCE(receiver, n);
            max_packets -= n;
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
           drain_receiver(
               receiver,
               [=](Buffer& buffer, size_t size) { return handler(userdata, buffer.view ? buffer.view : buffer.bytes.data(), size); },
               max_packets);
}

bool client_async_udp_receiver_drain_from(ClientAsyncUdpReceiver* receiver, void* userdata, ClientAsyncUdpDatagramHandler handler,
                                          uint32_t max_packets) {
    return receiver && receiver->with_source && handler &&
           drain_receiver(
               receiver,
               [=](Buffer& buffer, size_t size) {
                   return handler(userdata, receiver->fd, buffer.source, buffer.view ? buffer.view : buffer.bytes.data(), size);
               },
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
