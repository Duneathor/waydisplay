#define _GNU_SOURCE
#include "waydisplay/wd_endpoint.h"
#include "../test_check.h"
#include "waydisplay/wd_net.h"
#include "waydisplay/wd_tcp_connect.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <string.h>
#include <unistd.h>

static int make_listener(struct wd_endpoint* peer) {
    int fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    WD_TEST_CHECK(fd >= 0);
    *peer = (struct wd_endpoint){.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    WD_TEST_CHECK(bind(fd, (struct sockaddr*)peer, sizeof(*peer)) == 0);
    WD_TEST_CHECK(listen(fd, WD_NET_LISTEN_BACKLOG) == 0);
    socklen_t size = sizeof(*peer);
    WD_TEST_CHECK(getsockname(fd, (struct sockaddr*)peer, &size) == 0);
    return fd;
}

static bool configure(int fd, const char* label) {
    WD_TEST_CHECK((fcntl(fd, F_GETFL) & O_NONBLOCK) != 0);
    return strcmp(label, "fail") != 0;
}

static void test_batch(void) {
    struct wd_endpoint                        peer;
    const int                                 listener   = make_listener(&peer);
    struct wd_input_channel_hello_payload     input      = {.session_id = 7, .connection_token = 12345};
    struct wd_selection_channel_hello_payload selection  = {.session_id = 7, .connection_token = 12345};
    struct wd_video_channel_hello_payload     video      = {.session_id = 7, .connection_token = 12345};
    struct wd_audio_channel_hello_payload     audio      = {.session_id = 7, .connection_token = 12345};
    struct wd_tcp_connect_request             requests[] = {
        {"input", WD_MSG_INPUT_CHANNEL_HELLO, &input, sizeof(input), true, -1, 0},
        {"selection", WD_MSG_SELECTION_CHANNEL_HELLO, &selection, sizeof(selection), true, -1, 0},
        {"video", WD_MSG_VIDEO_CHANNEL_HELLO, &video, sizeof(video), false, -1, 0},
        {"audio", WD_MSG_AUDIO_CHANNEL_HELLO, &audio, sizeof(audio), false, -1, 0},
    };
    WD_TEST_CHECK(wd_tcp_connect_batch(&peer, requests, 4, wd_tcp_aux_connect_timeout_ns(250), -1, configure));
    unsigned seen = 0;
    for (size_t i = 0; i < 4; ++i)
    {
        WD_TEST_CHECK(requests[i].fd >= 0 && requests[i].error == 0);
        WD_TEST_CHECK(!(fcntl(requests[i].fd, F_GETFL) & O_NONBLOCK));
        WD_TEST_CHECK(fcntl(requests[i].fd, F_GETFD) & FD_CLOEXEC);
        struct pollfd pfd = {.fd = listener, .events = POLLIN};
        WD_TEST_CHECK(poll(&pfd, 1, 1000) == 1);
        int server = accept4(listener, NULL, NULL, SOCK_CLOEXEC);
        WD_TEST_CHECK(server >= 0);
        struct wd_tcp_reader  reader;
        struct wd_tcp_message msg;
        wd_tcp_reader_init(&reader, 64);
        WD_TEST_CHECK(wd_tcp_reader_wait_for_message(&reader, server, WD_NSEC_PER_SEC, WD_NSEC_PER_SEC, wd_now_ns() + WD_NSEC_PER_SEC, 100,
                                                     NULL, NULL, &msg) == WD_TCP_READER_MESSAGE);
        size_t j;
        for (j = 0; j < 4 && requests[j].message_type != msg.message_type; ++j)
        {
        }
        WD_TEST_CHECK(j < 4 && !(seen & (1u << j)));
        WD_TEST_CHECK(msg.payload_size == requests[j].payload_size);
        WD_TEST_CHECK(memcmp(msg.payload, requests[j].payload, msg.payload_size) == 0);
        seen |= 1u << j;
        wd_tcp_message_release(&msg);
        wd_tcp_reader_destroy(&reader);
        close(server);
        close(requests[i].fd);
    }
    WD_TEST_CHECK(seen == 15u);
    close(listener);
}

static void test_failures(void) {
    struct wd_endpoint            peer;
    int                           listener = make_listener(&peer);
    struct wd_tcp_connect_request req[]    = {
        {.label = "required", .required = true},
        {.label = "fail", .required = false},
    };
    WD_TEST_CHECK(wd_tcp_connect_batch(&peer, req, 2, WD_NSEC_PER_SEC, -1, configure));
    WD_TEST_CHECK(req[0].fd >= 0 && !req[0].error && req[1].fd == -1 && req[1].error == EIO);
    close(req[0].fd);
    close(listener);
    listener        = make_listener(&peer);
    req[1].required = true;
    WD_TEST_CHECK(!wd_tcp_connect_batch(&peer, req, 2, WD_NSEC_PER_SEC, -1, configure));
    WD_TEST_CHECK(req[0].fd == -1 && req[0].error && req[1].fd == -1 && req[1].error == EIO);
    close(listener);
    listener = make_listener(&peer);
    WD_TEST_CHECK(!wd_tcp_connect_batch(&peer, req, 1, 1, -1, configure));
    WD_TEST_CHECK(req[0].fd == -1 && req[0].error == ETIMEDOUT);
    close(listener);
    listener = make_listener(&peer);
    int control[2];
    WD_TEST_CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, control) == 0);
    close(control[1]);
    WD_TEST_CHECK(!wd_tcp_connect_batch(&peer, req, 1, WD_NSEC_PER_SEC, control[0], configure));
    WD_TEST_CHECK(req[0].fd == -1 && req[0].error == ECONNRESET);
    WD_TEST_CHECK(fcntl(control[0], F_GETFD) >= 0);
    close(control[0]);
    close(listener);
    WD_TEST_CHECK(!wd_tcp_connect_batch(&peer, req, 1, WD_NSEC_PER_SEC, -1, configure));
    WD_TEST_CHECK(req[0].fd == -1 && req[0].error == ECONNREFUSED);
}

int main(void) {
    WD_TEST_CHECK(wd_tcp_aux_connect_timeout_ns(0) == wd_tcp_aux_connect_timeout_ns(100));
    WD_TEST_CHECK(wd_tcp_aux_connect_timeout_ns(3) == WD_NET_AUX_CONNECT_MIN_NS);
    WD_TEST_CHECK(wd_tcp_aux_connect_timeout_ns(500) == 5000 * WD_NSEC_PER_MSEC);
    WD_TEST_CHECK(wd_tcp_aux_connect_timeout_ns(UINT16_MAX) == wd_tcp_aux_connect_timeout_ns(800));
    WD_TEST_CHECK(wd_tcp_aux_accept_timeout_ns(500) == 6500 * WD_NSEC_PER_MSEC);
    test_batch();
    test_failures();
    return 0;
}
