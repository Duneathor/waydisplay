#include "waydisplay/wd_endpoint.h"
#include "../test_check.h"
#include "client_async_udp.hpp"

#include <array>
#include <cstdio>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

using namespace waydisplay;

namespace {

struct Delivery {
    int fd;
    uint16_t port;
    std::array<bool, 12> seen{};
    size_t count = 0;
    bool accept = true;
};

bool record_packet(void* context, const uint8_t* data, size_t size) {
    auto& delivery = *static_cast<Delivery*>(context);
    WD_TEST_CHECK(size == 2 && data[1] == (data[0] ^ 0xff));
    WD_TEST_CHECK(data[0] < delivery.seen.size() && !delivery.seen[data[0]]);
    delivery.seen[data[0]] = true;
    ++delivery.count;
    return delivery.accept;
}

bool record_source(void* context, int fd, const wd_endpoint& source, uint8_t* data, size_t size) {
    const auto& delivery = *static_cast<Delivery*>(context);
    WD_TEST_CHECK(fd == delivery.fd && source.sin_family == AF_INET);
    WD_TEST_CHECK(source.sin_addr.s_addr == htonl(INADDR_LOOPBACK) && source.sin_port == delivery.port);
    return record_packet(context, data, size);
}

void exercise_receiver(bool with_source) {
    const int fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    WD_TEST_CHECK(fd >= 0);
    wd_endpoint addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    WD_TEST_CHECK(bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0);
    socklen_t length = sizeof(addr);
    WD_TEST_CHECK(getsockname(fd, reinterpret_cast<sockaddr*>(&addr), &length) == 0);
    WD_TEST_CHECK(connect(fd, reinterpret_cast<sockaddr*>(&addr), length) == 0);
    auto* receiver = with_source ? client_async_udp_receiver_create_from(fd, 8, 2) : client_async_udp_receiver_create(fd, 8, 2);
    WD_TEST_CHECK(client_async_udp_receiver_ready(receiver));
    pollfd event{client_async_udp_receiver_poll_fd(receiver), POLLIN, 0};
    const bool ring = event.fd != fd;
    std::printf("UDP receiver with_source=%d backend=%s\n", with_source, ring ? "io_uring" : "socket");
    Delivery delivery{fd, addr.sin_port};
    auto     drain = [&](uint32_t budget) {
        event.fd = client_async_udp_receiver_poll_fd(receiver);
        WD_TEST_CHECK(poll(&event, 1, 2000) == 1 && (event.revents & POLLIN));
        return with_source ? client_async_udp_receiver_drain_from(receiver, &delivery, record_source, budget)
                           : client_async_udp_receiver_drain(receiver, &delivery, record_packet, budget);
    };
    // More datagrams than receive slots, delivered with a small drain budget.
    // Completions may arrive in a different order on an asynchronous backend.
    for (uint8_t id = 0; id < delivery.seen.size() - 1; ++id)
    {
        const uint8_t packet[] = {id, static_cast<uint8_t>(id ^ 0xff)};
        WD_TEST_CHECK(send(fd, packet, sizeof(packet), 0) == 2);
    }
    while (delivery.count < delivery.seen.size() - 1)
    {
        const auto before = delivery.count;
        WD_TEST_CHECK(drain(2));
        WD_TEST_CHECK(delivery.count > before && delivery.count <= before + 2);
    }
    const auto stats = client_async_udp_receiver_stats(receiver);
    WD_TEST_CHECK(stats.completed == delivery.count && stats.failed == 0);
    WD_TEST_CHECK(stats.posted == stats.retired + stats.inflight && stats.accounting_errors == 0);
    WD_TEST_CHECK((client_async_udp_receiver_take_inflight_max(receiver) > 0) ==
                  (ring || client_async_udp_receiver_poll_fd(receiver) != fd));

    // The consumer can terminate the stream. Destroy must retire all posted
    // receives without closing the caller's socket, even on the fatal path.
    delivery.accept = false;
    const uint8_t last[] = {11, 244};
    WD_TEST_CHECK(send(fd, last, sizeof(last), 0) == 2);
    WD_TEST_CHECK(!drain(0) && delivery.count == delivery.seen.size());
    WD_TEST_CHECK(!client_async_udp_receiver_ready(receiver) && client_async_udp_receiver_poll_fd(receiver) == -1);
    ClientAsyncUdpReceiverStats final{};
    client_async_udp_receiver_destroy(receiver, &final);
    WD_TEST_CHECK(final.fatal && final.failed == 1 && final.completed == delivery.count);
    WD_TEST_CHECK(final.posted == final.retired && final.inflight == 0 && final.prepared == 0 && final.accounting_errors == 0);
    WD_TEST_CHECK(close(fd) == 0);
}

} // namespace

int main() {
    exercise_receiver(false);
    exercise_receiver(true);
}
