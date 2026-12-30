#include "waydisplay/wd_endpoint.h"
#include "client_async_udp.hpp"
#include "../test_check.h"

#include <cerrno>
#include <liburing.h>
#include <poll.h>
#include <unistd.h>

using namespace waydisplay;

extern "C" int __wrap_io_uring_queue_init(unsigned, io_uring*, unsigned) {
    return -EPERM;
}

int main() {
    int fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    wd_endpoint address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    WD_TEST_CHECK(bind(fd, reinterpret_cast<sockaddr*>(&address), sizeof(address)) == 0);
    socklen_t length = sizeof(address);
    WD_TEST_CHECK(getsockname(fd, reinterpret_cast<sockaddr*>(&address), &length) == 0);
    auto* receiver = client_async_udp_receiver_create_from(fd, 8, 2);
    WD_TEST_CHECK(client_async_udp_receiver_ready(receiver));
    pollfd event{client_async_udp_receiver_poll_fd(receiver), POLLIN, 0};
    WD_TEST_CHECK(event.fd == fd);
    WD_TEST_CHECK(sendto(fd, "long", 4, 0, reinterpret_cast<sockaddr*>(&address), length) == 4);
    WD_TEST_CHECK(sendto(fd, "ok", 2, 0, reinterpret_cast<sockaddr*>(&address), length) == 2);
    auto handle = [](void* context, int, const wd_endpoint& source, uint8_t* data, size_t size) {
        WD_TEST_CHECK(source.sin_addr.s_addr == htonl(INADDR_LOOPBACK));
        WD_TEST_CHECK(size == 2 && data[0] == 'o' && data[1] == 'k');
        ++*static_cast<unsigned*>(context);
        return true;
    };
    unsigned calls = 0;
    WD_TEST_CHECK(poll(&event, 1, 1000) == 1);
    WD_TEST_CHECK(client_async_udp_receiver_drain_from(receiver, &calls, handle, 1) && calls == 0);
    WD_TEST_CHECK(client_async_udp_receiver_drain_from(receiver, &calls, handle, 1) && calls == 1);
    WD_TEST_CHECK(client_async_udp_receiver_drain_from(receiver, &calls, handle, 1) && calls == 1);
    for (unsigned i = 0; i < 37; ++i)
        WD_TEST_CHECK(sendto(fd, "ok", 2, 0, reinterpret_cast<sockaddr*>(&address), length) == 2);
    WD_TEST_CHECK(client_async_udp_receiver_drain_from(receiver, &calls, handle, 19) && calls == 20);
    WD_TEST_CHECK(client_async_udp_receiver_drain_from(receiver, &calls, handle, 50) && calls == 38);
    client_async_udp_receiver_destroy(receiver);
    close(fd);
}
