#include "waydisplay/wd_endpoint.h"
#include "../test_check.h"
#include "waydisplay/wd_protocol_dispatch.h"
#include "waydisplay/wd_tcp_connect.h"
#include "wd_channel_binding.h"
#include "wd_connection_admission.h"
#include "wd_net_listener.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <unistd.h>

struct accepted_channels {
    struct wd_aux_channel_policy policy;
    int                          input;
    int                          selection;
    unsigned                     rejected;
};

static bool admit_aux(void* opaque, int fd, const struct wd_endpoint* peer, const struct wd_tcp_message* message) {
    struct accepted_channels* channels = opaque;
    WD_TEST_CHECK(peer->sin_family == AF_INET);
    WD_TEST_CHECK((fcntl(fd, F_GETFL) & O_NONBLOCK) == 0);
    WD_TEST_CHECK((fcntl(fd, F_GETFD) & FD_CLOEXEC) != 0);
    switch (wd_aux_channel_validate_hello(message->message_type, message->payload, message->payload_size, &channels->policy))
    {
    case WD_AUX_CHANNEL_INPUT:
        channels->input              = fd;
        channels->policy.input_bound = true;
        return true;
    case WD_AUX_CHANNEL_SELECTION:
        channels->selection              = fd;
        channels->policy.selection_bound = true;
        return true;
    default:
        ++channels->rejected;
        return false;
    }
}

static struct accepted_channels make_channels(void) {
    return (struct accepted_channels){.policy.identity = {.session_id = 7, .connection_token = 12345}, .input = -1, .selection = -1};
}

static int connect_from(const struct wd_net_listener* listener, unsigned source) {
    const int fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    WD_TEST_CHECK(fd >= 0);
    struct wd_endpoint local = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(0x7f000000u | source)};
    WD_TEST_CHECK(bind(fd, (struct sockaddr*)&local, sizeof(local)) == 0);
    struct wd_endpoint remote = {.sin_family = AF_INET, .sin_port = htons(listener->tcp_port), .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    WD_TEST_CHECK(connect(fd, (struct sockaddr*)&remote, sizeof(remote)) == 0);
    return fd;
}

static void turn(struct wd_connection_admission* pool, const struct wd_net_listener* listener, uint64_t now, int timeout,
                 struct accepted_channels* channels) {
    struct pollfd pfds[1 + WD_NET_PENDING_CONNECTIONS];
    const nfds_t  count = wd_admission_pollfds(pool, listener->listen_fd, now, pfds);
    WD_TEST_CHECK(poll(pfds, count, timeout) >= 0);
    WD_TEST_CHECK(wd_admission_service(
        pool, pfds, now,
        wd_protocol_channel_max_payload(WD_PROTOCOL_CHANNEL_AUX_HANDSHAKE, WD_PROTOCOL_PHASE_NEGOTIATION, WD_PROTOCOL_CLIENT_TO_SERVER),
        admit_aux, channels));
}

static void test_parallel_and_lifetime(const struct wd_net_listener* listener, uint64_t lifetime_ns) {
    struct wd_connection_admission pool;
    wd_admission_init(&pool);
    WD_TEST_CHECK(pool.frame_lifetime_ns == WD_TCP_NEGOTIATION_FRAME_MAX_LIFETIME_NS);
    pool.frame_lifetime_ns            = lifetime_ns;
    struct accepted_channels channels = make_channels();
    const uint64_t           start    = 100 * WD_NSEC_PER_MSEC;
    const uint64_t           expiry   = start + lifetime_ns;
    const int                silent   = connect_from(listener, 1);
    const int                slow     = connect_from(listener, 1);
    const int                fast     = connect_from(listener, 1);
    turn(&pool, listener, start, 1000, &channels);
    WD_TEST_CHECK(pool.count == 3);
    WD_TEST_CHECK(wd_admission_timeout_ms(&pool, start, -1) == (int)(lifetime_ns / WD_NSEC_PER_MSEC));

    uint8_t                                   header[WD_TCP_HEADER_WIRE_SIZE];
    struct wd_selection_channel_hello_payload selection = {.session_id = 7, .connection_token = 12345};
    WD_TEST_CHECK(wd_tcp_frame_header_encode(header, WD_MSG_SELECTION_CHANNEL_HELLO, sizeof(selection)));
    WD_TEST_CHECK(wd_send_all(slow, header, 3));
    turn(&pool, listener, start + 1, 1000, &channels);
    WD_TEST_CHECK(channels.selection == -1 && pool.count == 3);

    struct wd_input_channel_hello_payload input = {.session_id = 7, .connection_token = 12345};
    WD_TEST_CHECK(wd_send_tcp_message(fast, WD_MSG_INPUT_CHANNEL_HELLO, &input, sizeof(input)));
    /* A following application byte must stay in the TCP socket, not be consumed
     * by the admission reader when handing the fd to the established channel. */
    WD_TEST_CHECK(wd_send_all(fast, "x", 1));
    turn(&pool, listener, start + 2, 1000, &channels);
    WD_TEST_CHECK(channels.input >= 0 && pool.count == 2);
    char byte = 0;
    WD_TEST_CHECK(recv(channels.input, &byte, 1, MSG_DONTWAIT) == 1 && byte == 'x');

    /* Pending first frames and an established socket can be polled together;
     * partial admission cannot stall application traffic. */
    struct pollfd pfds[2 + WD_NET_PENDING_CONNECTIONS];
    pfds[0]        = (struct pollfd){.fd = channels.input, .events = POLLIN};
    const nfds_t n = 1 + wd_admission_pollfds(&pool, listener->listen_fd, start + 3, pfds + 1);
    WD_TEST_CHECK(wd_send_all(fast, "y", 1));
    WD_TEST_CHECK(poll(pfds, n, 1000) > 0 && (pfds[0].revents & POLLIN));
    WD_TEST_CHECK(wd_admission_service(&pool, pfds + 1, start + 3, sizeof(selection), admit_aux, &channels));
    WD_TEST_CHECK(recv(channels.input, &byte, 1, MSG_DONTWAIT) == 1 && byte == 'y');

    WD_TEST_CHECK(wd_send_all(slow, header + 3, sizeof(header) - 3));
    WD_TEST_CHECK(wd_send_all(slow, &selection, sizeof(selection)));
    turn(&pool, listener, expiry - 1, 1000, &channels);
    WD_TEST_CHECK(channels.selection >= 0 && pool.count == 1);
    WD_TEST_CHECK(wd_admission_timeout_ms(&pool, expiry - 1, -1) == 1);
    turn(&pool, listener, expiry, 0, &channels);
    WD_TEST_CHECK(pool.count == 0);
    WD_TEST_CHECK(recv(silent, &byte, 1, MSG_DONTWAIT) == 0);

    wd_admission_clear(&pool);
    WD_TEST_CHECK(fcntl(channels.input, F_GETFD) >= 0 && fcntl(channels.selection, F_GETFD) >= 0);
    close(channels.input);
    close(channels.selection);
    close(silent);
    close(slow);
    close(fast);
}

static void test_invalid_and_limits(const struct wd_net_listener* listener) {
    struct wd_connection_admission pool;
    wd_admission_init(&pool);
    struct accepted_channels channels = make_channels();
    const uint64_t           start    = 100 * WD_NSEC_PER_MSEC;
    int                      clients[WD_NET_PENDING_CONNECTIONS + 1];
    for (size_t i = 0; i < WD_NET_PENDING_PER_SOURCE + 1; ++i)
    {
        clients[i] = connect_from(listener, 1);
        turn(&pool, listener, start, 1000, &channels);
    }
    WD_TEST_CHECK(pool.count == WD_NET_PENDING_PER_SOURCE);
    char byte;
    WD_TEST_CHECK(recv(clients[WD_NET_PENDING_PER_SOURCE], &byte, 1, MSG_DONTWAIT) == 0);
    close(clients[WD_NET_PENDING_PER_SOURCE]);
    for (size_t i = WD_NET_PENDING_PER_SOURCE; i < WD_NET_PENDING_CONNECTIONS + 1; ++i)
    {
        clients[i] = connect_from(listener, (unsigned)i + 2);
        turn(&pool, listener, start, 1000, &channels);
    }
    WD_TEST_CHECK(pool.count == WD_NET_PENDING_CONNECTIONS);
    WD_TEST_CHECK(recv(clients[WD_NET_PENDING_CONNECTIONS], &byte, 1, MSG_DONTWAIT) == 0);

    struct wd_input_channel_hello_payload wrong = {.session_id = 7, .connection_token = 1};
    WD_TEST_CHECK(wd_send_tcp_message(clients[0], WD_MSG_INPUT_CHANNEL_HELLO, &wrong, sizeof(wrong)));
    turn(&pool, listener, start + 1, 1000, &channels);
    WD_TEST_CHECK(channels.rejected == 1 && pool.count == WD_NET_PENDING_CONNECTIONS - 1);

    uint8_t bad[WD_TCP_HEADER_WIRE_SIZE] = {0};
    WD_TEST_CHECK(wd_send_all(clients[1], bad, sizeof(bad)));
    turn(&pool, listener, start + 2, 1000, &channels);
    WD_TEST_CHECK(channels.rejected == 1 && pool.count == WD_NET_PENDING_CONNECTIONS - 2);

    /* A partial header cannot extend the acceptance deadline. */
    WD_TEST_CHECK(wd_send_all(clients[2], bad, 1));
    const uint64_t expiry = start + WD_TCP_NEGOTIATION_FRAME_MAX_LIFETIME_NS;
    turn(&pool, listener, expiry - 1, 1000, &channels);
    WD_TEST_CHECK(pool.count == WD_NET_PENDING_CONNECTIONS - 2);
    turn(&pool, listener, expiry, 0, &channels);
    WD_TEST_CHECK(pool.count == 0 && channels.input == -1 && channels.selection == -1);
    for (size_t i = 0; i < WD_NET_PENDING_CONNECTIONS + 1; ++i)
    {
        close(clients[i]);
    }

    const int cancel = connect_from(listener, 1);
    turn(&pool, listener, expiry + 1, 1000, &channels);
    WD_TEST_CHECK(pool.count == 1);
    wd_admission_clear(&pool);
    WD_TEST_CHECK(pool.count == 0 && recv(cancel, &byte, 1, MSG_DONTWAIT) == 0);
    close(cancel);
}

int main(void) {
    struct wd_net_listener listener;
    wd_net_listener_init(&listener);
    WD_TEST_CHECK(wd_net_listener_open(&listener, 0, 0, NULL, NULL, NULL));
    WD_TEST_CHECK((fcntl(listener.listen_fd, F_GETFL) & O_NONBLOCK) != 0);
    test_parallel_and_lifetime(&listener, WD_TCP_NEGOTIATION_FRAME_MAX_LIFETIME_NS);
    test_parallel_and_lifetime(&listener, wd_tcp_aux_accept_timeout_ns(500));
    test_invalid_and_limits(&listener);
    wd_net_listener_close(&listener);
    return 0;
}
