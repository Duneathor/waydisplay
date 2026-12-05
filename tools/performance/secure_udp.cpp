#include "secure_udp.h"
#include "client_async_udp.hpp"
#include "wd_async_udp.h"
#include "wd_security_probe.h"
#include "waydisplay/wd_io_uring.h"
#include "waydisplay/wd_time.h"

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <exception>
#include <memory>
#include <vector>

namespace {

using namespace waydisplay;

struct SendSlot {
    std::unique_ptr<wd_buffer, decltype(&wd_buffer_release)> wire{nullptr, wd_buffer_release};
    wd_security_probe_ticket ticket{};
    wd_perf_secure_udp_result* result{};
};

void send_complete(void* context, bool ok) {
    auto& slot = *static_cast<SendSlot*>(context);
    const auto bytes = static_cast<ssize_t>(slot.ticket.wire_size);
    const int rc = wd_security_probe_complete(&slot.ticket, ok ? bytes : -EIO);
    if (ok && rc == 0)
    {
        ++slot.result->completed;
        slot.result->wire_bytes += static_cast<uint64_t>(bytes);
    }
}

struct Receiver {
    wd_security_path* path;
    wd_perf_secure_udp_result* result{};
};

bool validate(void* context, int fd, const sockaddr_in& peer, uint8_t* bytes, size_t size) {
    auto& receive = *static_cast<Receiver*>(context);
    if (wd_security_probe_receive(receive.path, fd, &peer, bytes, size, wd_now_ns()) != 0)
    {
        return false;
    }
    ++receive.result->validated;
    return true;
}

bool configure_buffer(int fd, int option, int& actual) {
    const int requested = WD_PERF_TRANSPORT_SOCKET_BYTES;
    socklen_t length = sizeof(actual);
    return setsockopt(fd, SOL_SOCKET, option, &requested, sizeof(requested)) == 0 &&
        getsockopt(fd, SOL_SOCKET, option, &actual, &length) == 0 &&
        length == sizeof(actual) && actual > 0;
}

} // namespace

extern "C" int wd_perf_secure_udp_run(wd_security_path* sender, wd_security_path* receiver,
    int receiver_fd, uint32_t packets, uint32_t warmup, uint32_t batch, uint32_t wire_size,
    wd_perf_secure_udp_result* result) try {
    using namespace waydisplay;
    if (!sender || !receiver || !result || !packets || !batch || batch > WD_PERF_TRANSPORT_RING)
    {
        return 1;
    }
    *result = {};
    int send_fd = -1;
    sockaddr_in destination{};
    if (wd_security_path_peer(sender, &send_fd, &destination) != 0)
    {
        return 1;
    }

    io_uring probe_ring{};
    const int probe = io_uring_queue_init(WD_PERF_TRANSPORT_RING, &probe_ring, 0);
    if (probe < 0)
    {
        std::fprintf(stderr, "authenticated UDP benchmark could not initialize io_uring (%d)\n", probe);
        return probe == -EPERM || probe == -EACCES || probe == -ENOSYS || probe == -EOPNOTSUPP ? 77 : 1;
    }
    const bool supported = wd_io_uring_require_operations(&probe_ring,
        WD_IO_URING_OPERATION_SENDMSG | WD_IO_URING_OPERATION_RECVMSG | WD_IO_URING_OPERATION_ASYNC_CANCEL,
        "authenticated UDP benchmark");
    io_uring_queue_exit(&probe_ring);
    if (!supported)
    {
        return 77;
    }

    if (!configure_buffer(send_fd, SO_SNDBUF, result->send_buffer) ||
        !configure_buffer(receiver_fd, SO_RCVBUF, result->receive_buffer))
    {
        std::fputs("authenticated UDP benchmark could not configure its socket buffers\n", stderr);
        return 1;
    }

    /* The sender may call completion callbacks during destruction. Keep all
     * ticket storage, paths and counters alive until the ring has retired. */
    wd_perf_secure_udp_result warm{};
    Receiver receive{receiver};
    std::vector<SendSlot> slots(batch);
    wd_async_udp_sender* raw_sender = nullptr;
    const bool sender_created = wd_async_udp_sender_create(&raw_sender, WD_PERF_TRANSPORT_RING);
    std::unique_ptr<wd_async_udp_sender, decltype(&wd_async_udp_sender_destroy)>
        tx(raw_sender, wd_async_udp_sender_destroy);
    auto destroy_receiver = [](ClientAsyncUdpReceiver* rx) { client_async_udp_receiver_destroy(rx); };
    std::unique_ptr<ClientAsyncUdpReceiver, decltype(destroy_receiver)> rx(
        client_async_udp_receiver_create_from(receiver_fd, WD_PERF_TRANSPORT_RING, wire_size), destroy_receiver);
    if (!sender_created || !wd_async_udp_sender_ring_active(tx.get()) || !rx)
    {
        std::fputs("authenticated UDP benchmark could not create the transport owners\n", stderr);
        return 1;
    }

    for (auto& slot : slots)
    {
        slot.wire.reset(wd_buffer_alloc(wire_size));
        if (!slot.wire)
        {
            return 1;
        }
    }
    if (wd_security_probe_begin(sender, wd_now_ns()) != 0)
    {
        return 1;
    }

    auto phase = [&](uint32_t count, wd_perf_secure_udp_result& totals) {
        receive.result = &totals;
        const auto start = wd_now_ns();
        while (totals.offered < count)
        {
            const auto target = std::min<uint64_t>(totals.offered + batch, count);
            const uint64_t deadline = wd_security_probe_deadline_ns(sender);
            if (wd_now_ns() >= deadline) break;
            for (size_t i = 0; totals.offered < target; ++i)
            {
                auto& slot = slots[i];
                slot.result = &totals;
                size_t n = 0;
                const int sealed = wd_security_probe_seal(sender, WD_TILE_64x64, 1, wd_buffer_data(slot.wire.get()),
                    wire_size, &n, &slot.ticket, wd_now_ns());
                if (sealed == -ETIMEDOUT) break;
                if (sealed != 0) return false;
                ++totals.offered;
                const auto status = wd_async_udp_send_packet_owned(tx.get(), send_fd, &destination,
                    nullptr, 0, slot.wire.get(), 0, static_cast<uint32_t>(n), send_complete, &slot);
                if (status != WD_ASYNC_UDP_SEND_QUEUED)
                {
                    (void)wd_security_probe_complete(&slot.ticket, -EIO);
                    return false;
                }
                ++totals.admitted;
            }
            const auto batch_end = wd_now_ns() + WD_PERF_TRANSPORT_BATCH_TIMEOUT_MS * WD_NSEC_PER_MSEC;
            while (totals.completed < totals.admitted || totals.validated < totals.admitted)
            {
                (void)wd_async_udp_sender_flush(tx.get());
                wd_async_udp_sender_reap(tx.get());
                if (!wd_async_udp_sender_ring_active(tx.get()) || wd_async_udp_sender_failed(tx.get()) ||
                    !client_async_udp_receiver_drain_from(rx.get(), &receive, validate, batch))
                {
                    return false;
                }
                if (totals.completed == totals.admitted && totals.validated == totals.admitted) break;
                if (wd_now_ns() >= batch_end) return false;
                pollfd ring{.fd = client_async_udp_receiver_poll_fd(rx.get()), .events = POLLIN, .revents = 0};
                if (poll(&ring, 1, 1) < 0 && errno != EINTR) return false;
            }
        }
        totals.elapsed_ns = wd_now_ns() - start;
        return totals.offered == totals.admitted && totals.completed == totals.admitted &&
               totals.validated == totals.completed;
    };
    if (!phase(warmup, warm) || warm.validated != warmup)
    {
        std::fputs("authenticated UDP warmup did not complete\n", stderr);
        return 1;
    }

    wd_async_udp_sender_perf_snapshot(tx.get(), true);
    client_async_udp_receiver_perf_snapshot(rx.get(), true);
    if (!phase(packets, *result) || result->validated == 0 || wd_security_probe_finish(sender) != 0)
    {
        std::fputs("authenticated UDP measurement did not complete\n", stderr);
        return 1;
    }
    wd_async_udp_sender_perf_snapshot(tx.get(), false);
    client_async_udp_receiver_perf_snapshot(rx.get(), false);
    return 0;
} catch (const std::exception& error) {
    std::fprintf(stderr, "authenticated UDP benchmark failed: %s\n", error.what());
    return 1;
}
