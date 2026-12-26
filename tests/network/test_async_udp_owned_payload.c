#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "waydisplay/wd_endpoint.h"
#include "waydisplay/wd_buffer.h"
#include "waydisplay/wd_config.h"
#include "wd_async_udp.h"

#include <arpa/inet.h>
#include <errno.h>
#include <liburing.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#define CHECK(condition)                                                                                                                   \
    do                                                                                                                                     \
    {                                                                                                                                      \
        if (!(condition))                                                                                                                  \
        {                                                                                                                                  \
            fprintf(stderr, "FAIL: %s:%d: %s\n", __FILE__, __LINE__, #condition);                                                          \
            return false;                                                                                                                  \
        }                                                                                                                                  \
    } while (0)

// Keep the normal backend for the ownership tests. Force fallback only for
// the final group so it also runs on machines with working io_uring.
static bool force_fallback;
static int  next_send_error;
static bool force_short_send;

int __real_sendmmsg(int fd, struct mmsghdr* messages, unsigned count, int flags);
int __wrap_sendmmsg(int fd, struct mmsghdr* messages, unsigned count, int flags);
int __wrap_sendmmsg(int fd, struct mmsghdr* messages, unsigned count, int flags) {
    if (next_send_error)
    {
        errno = next_send_error;
        next_send_error = 0;
        return -1;
    }
    if (force_short_send && count > 1)
    {
        force_short_send = false;
        count = 1;
    }
    return __real_sendmmsg(fd, messages, count, flags);
}

int     __wrap_io_uring_queue_init(unsigned entries, struct io_uring* ring, unsigned flags);
ssize_t __wrap_sendmsg(int fd, const struct msghdr* msg, int flags);
int     __real_io_uring_queue_init(unsigned entries, struct io_uring* ring, unsigned flags);
ssize_t __real_sendmsg(int fd, const struct msghdr* msg, int flags);

int __wrap_io_uring_queue_init(unsigned entries, struct io_uring* ring, unsigned flags) {
    return force_fallback ? -EPERM : __real_io_uring_queue_init(entries, ring, flags);
}

ssize_t __wrap_sendmsg(int fd, const struct msghdr* msg, int flags) {
    if (next_send_error)
    {
        errno           = next_send_error;
        next_send_error = 0;
        return -1;
    }
    return __real_sendmsg(fd, msg, flags);
}

struct release_probe {
    unsigned calls;
};

struct completion_probe {
    unsigned calls;
    bool     success;
};

static void release_external(void* user_data, uint8_t* data, size_t size) {
    struct release_probe* probe = user_data;
    (void)size;
    probe->calls++;
    free(data);
}

static void complete(void* user_data, bool success) {
    struct completion_probe* probe = user_data;
    probe->calls++;
    probe->success = success;
}

static struct wd_buffer* make_owner(size_t size, struct release_probe* probe) {
    uint8_t* data = malloc(size);
    if (!data)
    {
        return NULL;
    }
    for (size_t i = 0; i < size; ++i)
    {
        data[i] = (uint8_t)(i * 29u + 3u);
    }
    struct wd_buffer* owner = wd_buffer_wrap(data, size, release_external, probe);
    if (!owner)
    {
        free(data);
    }
    return owner;
}

static bool configure_receiver(int* fd, struct wd_endpoint* address) {
    *fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    CHECK(*fd >= 0);
    memset(address, 0, sizeof(*address));
    address->sin_family      = AF_INET;
    address->sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    address->sin_port        = 0;
    CHECK(bind(*fd, (const struct sockaddr*)address, sizeof(*address)) == 0);
    socklen_t length = sizeof(*address);
    CHECK(getsockname(*fd, (struct sockaddr*)address, &length) == 0);
    const struct timeval timeout = {.tv_sec = 2, .tv_usec = 0};
    CHECK(setsockopt(*fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) == 0);
    return true;
}

static bool test_owned_udp_slice(void) {
    struct wd_async_udp_sender* sender = NULL;
    if (!wd_async_udp_sender_create(&sender, 8))
    {
        return true;
    }
    int tx = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    CHECK(tx >= 0);
    int                rx = -1;
    struct wd_endpoint destination;
    CHECK(configure_receiver(&rx, &destination));

    const uint8_t           header[]   = {0x57, 0x44, 0x10, 0x20, 0x30, 0x40, 0x50};
    struct release_probe    release    = {0};
    struct completion_probe completion = {0};
    struct wd_buffer*       owner      = make_owner(300, &release);
    CHECK(owner != NULL);

    const size_t   offset       = 17;
    const uint32_t payload_size = 211;
    CHECK(wd_async_udp_send_packet_owned(sender, tx, &destination, header, sizeof(header), owner, offset, payload_size, complete,
                                         &completion) == WD_ASYNC_UDP_SEND_QUEUED);
    wd_buffer_release(owner);
    CHECK(release.calls == 0);
    CHECK(wd_async_udp_sender_flush(sender));

    uint8_t       received[sizeof(header) + 211] = {0};
    const ssize_t received_size                  = recv(rx, received, sizeof(received), 0);
    CHECK(received_size == (ssize_t)sizeof(received));
    CHECK(memcmp(received, header, sizeof(header)) == 0);
    for (size_t i = 0; i < payload_size; ++i)
    {
        CHECK(received[sizeof(header) + i] == (uint8_t)((offset + i) * 29u + 3u));
    }

    for (unsigned i = 0; i < 1000 && completion.calls == 0; ++i)
    {
        wd_async_udp_sender_reap(sender);
        usleep(1000);
    }
    CHECK(completion.calls == 1);
    CHECK(completion.success);
    CHECK(release.calls == 1);
    CHECK(wd_async_udp_sender_pending_packets(sender) == 0);

    wd_async_udp_sender_destroy(sender);
    close(tx);
    close(rx);
    return true;
}

static bool test_invalid_slice_keeps_caller_owner(void) {
    struct wd_async_udp_sender* sender = NULL;
    if (!wd_async_udp_sender_create(&sender, 8))
    {
        return true;
    }
    int tx = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    CHECK(tx >= 0);
    struct wd_endpoint destination = {0};
    destination.sin_family         = AF_INET;
    destination.sin_addr.s_addr    = htonl(INADDR_LOOPBACK);
    destination.sin_port           = htons(9);

    struct release_probe release = {0};
    struct wd_buffer*    owner   = make_owner(32, &release);
    CHECK(owner != NULL);
    const uint8_t header[4] = {1, 2, 3, 4};
    CHECK(wd_async_udp_send_packet_owned(sender, tx, &destination, header, sizeof(header), owner, 20, 20, NULL, NULL) ==
          WD_ASYNC_UDP_SEND_FAILED);
    CHECK(release.calls == 0);
    wd_buffer_release(owner);
    CHECK(release.calls == 1);

    wd_async_udp_sender_destroy(sender);
    close(tx);
    return true;
}

static enum wd_async_udp_send_status fill_payload(void* user_data, uint8_t* output, size_t capacity, size_t* bytes) {
    if (capacity < 4)
        return WD_ASYNC_UDP_SEND_FAILED;
    memset(output, *(const uint8_t*)user_data, 4);
    *bytes = 4;
    return WD_ASYNC_UDP_SEND_QUEUED;
}

static bool test_fallback_burst(void) {
    struct wd_async_udp_sender* sender = NULL;
    CHECK(wd_async_udp_sender_create(&sender, 8));
    CHECK(!wd_async_udp_sender_ring_active(sender));

    int tx = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    CHECK(tx >= 0);
    int                     rx = -1;
    struct wd_endpoint      destination;
    struct completion_probe sent = {0};
    CHECK(configure_receiver(&rx, &destination));
    for (uint8_t i = 0; i < 40; ++i)
    {
        CHECK(wd_async_udp_send_packet_generated(sender, tx, &destination, 4, fill_payload, &i, complete, &sent) ==
              WD_ASYNC_UDP_SEND_QUEUED);
        if (i == 15)
        {
            force_short_send = true;
            CHECK(wd_async_udp_sender_flush(sender));
            CHECK(!force_short_send);
        }
    }
    CHECK(wd_async_udp_sender_flush(sender));
    wd_async_udp_sender_reap_up_to(sender, 0);
    CHECK(sent.calls == 0);
    wd_async_udp_sender_reap_up_to(sender, 3);
    CHECK(sent.calls == 3 && sent.success);
    for (uint8_t i = 0; i < 40; ++i)
    {
        uint8_t packet[4];
        CHECK(recv(rx, packet, sizeof(packet), 0) == 4);
        CHECK(packet[0] == i);
    }
    wd_async_udp_sender_reap(sender);
    CHECK(sent.calls == 40 && sent.success);
    CHECK(wd_async_udp_sender_pending_bytes(sender) == 0);
    wd_async_udp_sender_destroy(sender);
    close(tx);
    close(rx);
    return true;
}

static bool test_fallback_retry_and_failure(void) {
    struct wd_async_udp_sender* sender = NULL;
    CHECK(wd_async_udp_sender_create(&sender, WD_ASYNC_MIN_RING_ENTRIES));
    CHECK(!wd_async_udp_sender_ring_active(sender));
    const int tx = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    CHECK(tx >= 0);
    int                rx = -1;
    struct wd_endpoint destination;
    CHECK(configure_receiver(&rx, &destination));

    struct completion_probe done[4] = {0};
    struct release_probe    release = {0};
    struct wd_buffer*       owner   = make_owner(4, &release);
    CHECK(owner != NULL);
    for (unsigned i = 0; i < 4; ++i)
    {
        CHECK(wd_async_udp_send_packet_owned(sender, tx, &destination, NULL, 0, owner, i, 1, complete, &done[i]) ==
              WD_ASYNC_UDP_SEND_QUEUED);
        if (i == 0)
        {
            CHECK(wd_async_udp_sender_flush(sender));
        }
    }
    wd_buffer_release(owner);

    // The first datagram is sent but unreaped. Retry the second through
    // both entry points without resending the first or losing the tail.
    next_send_error = EAGAIN;
    CHECK(!wd_async_udp_sender_flush(sender));
    CHECK(wd_async_udp_sender_pending_packets(sender) == 4 && wd_async_udp_sender_pending_bytes(sender) == 4);
    CHECK(done[0].calls == 0 && done[1].calls == 0 && release.calls == 0);
    next_send_error = EINTR;
    wd_async_udp_sender_reap_up_to(sender, 2);
    CHECK(next_send_error == 0);
    CHECK(done[0].calls == 1 && done[0].success && done[1].calls == 0);
    CHECK(wd_async_udp_sender_pending_packets(sender) == 3 && wd_async_udp_sender_failed(sender) == 0);
    wd_async_udp_sender_reap_up_to(sender, 1);
    CHECK(done[1].calls == 1 && done[1].success && done[2].calls == 0);

    // A terminal error consumes only its own packet. Repeated flushes
    // must neither replay that packet nor duplicate the successful tail.
    next_send_error = EMSGSIZE;
    CHECK(wd_async_udp_sender_flush(sender));
    CHECK(wd_async_udp_sender_flush(sender));
    CHECK(done[2].calls == 0 && done[3].calls == 0 && release.calls == 0);
    CHECK(wd_async_udp_sender_drain(sender));
    CHECK(done[2].calls == 1 && !done[2].success && done[3].calls == 1 && done[3].success);
    CHECK(wd_async_udp_sender_completed(sender) == 3 && wd_async_udp_sender_failed(sender) == 1);
    CHECK(wd_async_udp_sender_pending_packets(sender) == 0 && wd_async_udp_sender_pending_bytes(sender) == 0);
    CHECK(release.calls == 1);

    // make_owner fills each byte with offset * 29 + 3. Offset 2 failed.
    const uint8_t expected[] = {3, 32, 90};
    uint8_t       packet[2];
    for (size_t i = 0; i < sizeof(expected); ++i)
    {
        CHECK(recv(rx, packet, sizeof(packet), 0) == 1 && packet[0] == expected[i]);
    }
    CHECK(recv(rx, packet, sizeof(packet), MSG_DONTWAIT) == -1 && errno == EAGAIN);
    wd_async_udp_sender_destroy(sender);
    for (unsigned i = 0; i < 4; ++i)
    {
        CHECK(done[i].calls == 1);
    }
    close(tx);
    close(rx);
    return true;
}

static bool test_fallback_saturation(void) {
    struct wd_async_udp_sender* sender = NULL;
    CHECK(wd_async_udp_sender_create(&sender, WD_ASYNC_MIN_RING_ENTRIES));
    CHECK(!wd_async_udp_sender_ring_active(sender));
    const int tx = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    CHECK(tx >= 0);
    int                rx = -1;
    struct wd_endpoint destination;
    CHECK(configure_receiver(&rx, &destination));

    enum { limit = WD_SERVER_ASYNC_UDP_PENDING_MIN_PACKETS };
    struct completion_probe done[limit + 1] = {0};
    struct release_probe    release         = {0};
    struct wd_buffer*       owner           = make_owner(8, &release);
    CHECK(owner != NULL);
    for (unsigned i = 0; i < limit; ++i)
    {
        CHECK(wd_async_udp_send_packet_owned(sender, tx, &destination, NULL, 0, owner, 0, 8, complete, &done[i]) ==
              WD_ASYNC_UDP_SEND_QUEUED);
    }

    // The capacity check tries to reap before rejecting the new packet.
    struct release_probe rejected = {0};
    struct wd_buffer*    extra    = make_owner(8, &rejected);
    CHECK(extra != NULL);
    next_send_error = EAGAIN;
    CHECK(wd_async_udp_send_packet_owned(sender, tx, &destination, NULL, 0, extra, 0, 8, complete, &done[limit]) ==
          WD_ASYNC_UDP_SEND_SATURATED);
    CHECK(next_send_error == 0 && wd_async_udp_sender_saturation_count(sender) == 1);
    wd_buffer_release(extra);
    CHECK(rejected.calls == 1 && done[limit].calls == 0);
    CHECK(wd_async_udp_sender_queued(sender) == limit && wd_async_udp_sender_pending_packets(sender) == limit);
    CHECK(wd_async_udp_sender_pending_bytes(sender) == limit * 8u && wd_async_udp_sender_failed(sender) == 0);

    wd_async_udp_sender_reap_up_to(sender, 1);
    CHECK(done[0].calls == 1 && done[0].success && wd_async_udp_sender_pending_bytes(sender) == (limit - 1u) * 8u);
    CHECK(wd_async_udp_send_packet_owned(sender, tx, &destination, NULL, 0, owner, 0, 8, complete, &done[limit]) ==
          WD_ASYNC_UDP_SEND_QUEUED);
    wd_buffer_release(owner);
    CHECK(release.calls == 0 && wd_async_udp_sender_pending_packets(sender) == limit);
    CHECK(wd_async_udp_sender_queued(sender) == limit + 1u && wd_async_udp_sender_completed(sender) == 1);
    wd_async_udp_sender_abort(sender);
    CHECK(release.calls == 1 && done[0].calls == 1);
    for (unsigned i = 1; i <= limit; ++i)
    {
        CHECK(done[i].calls == 1 && !done[i].success);
    }
    uint8_t packet[8];
    CHECK(recv(rx, packet, sizeof(packet), 0) == 8);
    CHECK(recv(rx, packet, sizeof(packet), MSG_DONTWAIT) == -1 && errno == EAGAIN);
    close(tx);
    close(rx);
    return true;
}

struct fill_result {
    enum wd_async_udp_send_status status;
    size_t bytes;
};

static enum wd_async_udp_send_status reject_payload(void* context, uint8_t* output, size_t capacity, size_t* bytes) {
    (void)output;
    (void)capacity;
    const struct fill_result* result = context;
    *bytes = result->bytes;
    return result->status;
}

static bool test_generated_payload_and_abort(void) {
    struct wd_async_udp_sender* sender = NULL;
    CHECK(wd_async_udp_sender_create(&sender, 8));
    const int tx = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    CHECK(tx >= 0);
    int                rx = -1;
    struct wd_endpoint destination;
    CHECK(configure_receiver(&rx, &destination));

    uint8_t                 value = 13;
    struct completion_probe sent  = {0};
    // Rejection must not consume queue capacity, invoke the completion or
    // leave a datagram behind when this packet slot is reused below.
    struct fill_result rejected[] = {
        {WD_ASYNC_UDP_SEND_SATURATED, 0}, {WD_ASYNC_UDP_SEND_FAILED, 4},
        {WD_ASYNC_UDP_SEND_QUEUED, 0}, {WD_ASYNC_UDP_SEND_QUEUED, 17},
    };
    for (size_t i = 0; i < sizeof(rejected) / sizeof(rejected[0]); ++i)
    {
        const enum wd_async_udp_send_status expected =
            rejected[i].status == WD_ASYNC_UDP_SEND_SATURATED ? WD_ASYNC_UDP_SEND_SATURATED : WD_ASYNC_UDP_SEND_FAILED;
        CHECK(wd_async_udp_send_packet_generated(sender, tx, &destination, 16, reject_payload, &rejected[i], complete, &sent) == expected);
        CHECK(wd_async_udp_sender_pending_bytes(sender) == 0 && wd_async_udp_sender_pending_packets(sender) == 0);
        CHECK(sent.calls == 0);
    }
    CHECK(wd_async_udp_sender_failed(sender) == 3);
    CHECK(wd_async_udp_send_packet_generated(sender, tx, &destination, 16, fill_payload, &value, complete, &sent) ==
          WD_ASYNC_UDP_SEND_QUEUED);
    value = 42;
    CHECK(wd_async_udp_sender_flush(sender));
    uint8_t received[16];
    CHECK(recv(rx, received, sizeof(received), 0) == 4);
    CHECK(received[0] == 13 && received[3] == 13);
    for (unsigned i = 0; i < 1000 && sent.calls == 0; ++i)
    {
        wd_async_udp_sender_reap(sender);
        usleep(1000);
    }
    CHECK(sent.calls == 1 && sent.success);

    struct completion_probe cancelled = {0};
    CHECK(wd_async_udp_send_packet_generated(sender, tx, &destination, 16, fill_payload, &value, complete, &cancelled) ==
          WD_ASYNC_UDP_SEND_QUEUED);
    wd_async_udp_sender_abort(sender);
    CHECK(cancelled.calls == 1 && !cancelled.success);
    CHECK(recv(rx, received, sizeof(received), MSG_DONTWAIT) == -1 && errno == EAGAIN);
    close(tx);
    close(rx);
    return true;
}

int main(void) {
    struct wd_async_udp_sender* probe = NULL;
    if (!wd_async_udp_sender_create(&probe, 8))
    {
        return 77;
    }
    wd_async_udp_sender_destroy(probe);

    if (!test_owned_udp_slice() || !test_invalid_slice_keeps_caller_owner() || !test_generated_payload_and_abort())
    {
        return 1;
    }
    force_fallback = true;
    if (!test_fallback_burst() || !test_fallback_retry_and_failure() || !test_fallback_saturation())
    {
        return 1;
    }
    return 0;
}
