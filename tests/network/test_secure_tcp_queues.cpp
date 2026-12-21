#include "client_async_tcp.hpp"
#include "waydisplay/wd_protocol.h"
#include "waydisplay/wd_protocol_codec.h"
#include "wd_async_tcp.h"

#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <initializer_list>
using namespace waydisplay;
#define CHECK(x)                                                                                                                           \
    do                                                                                                                                     \
    {                                                                                                                                      \
        if (!(x))                                                                                                                          \
        {                                                                                                                                  \
            std::fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #x);                                                                      \
            std::abort();                                                                                                                  \
        }                                                                                                                                  \
    } while (0)
struct Sink {
    int        result = -EAGAIN;
    unsigned   calls  = 0;
    wd_buffer* frame  = nullptr;
};
static int submit(void* context, uint64_t generation, wd_buffer* frame, uint64_t now) {
    auto& s = *static_cast<Sink*>(context);
    CHECK(generation == 7 && now == 10);
    ++s.calls;
    if (s.result)
        return s.result;
    CHECK(!s.frame);
    s.frame = wd_buffer_retain(frame);
    return 0;
}
static void check_frame(Sink& s, uint16_t type, const void* payload, size_t size) {
    CHECK(s.frame && wd_buffer_size(s.frame) == WD_TCP_HEADER_WIRE_SIZE + size);
    wd_tcp_header header{};
    const auto*   bytes = wd_buffer_const_data(s.frame);
    CHECK(wd_tcp_header_decode(bytes, &header));
    CHECK(header.message_type == type && header.payload_size == size);
    CHECK(!std::memcmp(bytes + WD_TCP_HEADER_WIRE_SIZE, payload, size));
    wd_buffer_release(s.frame);
    s.frame = nullptr;
}
struct Completion {
    unsigned count   = 0;
    bool     success = false;
};
static void complete(void* context, bool success) {
    auto& completion = *static_cast<Completion*>(context);
    ++completion.count;
    completion.success = success;
}

static void test_motion_cannot_cross_button() {
    constexpr auto wire_size = WD_TCP_HEADER_WIRE_SIZE + sizeof(wd_pointer_event_payload);
    auto* client = client_async_tcp_sender_create_secure(7, 3 * wire_size);
    CHECK(client);
    wd_pointer_event_payload before{};
    before.session_id       = 1;
    before.connection_token = 2;
    before.event_type       = WD_POINTER_EVENT_MOTION;
    before.input_sequence   = 1;
    before.x                = 20;
    auto button             = before;
    button.event_type       = WD_POINTER_EVENT_BUTTON;
    button.button           = 0x110;
    button.button_state     = WD_POINTER_BUTTON_PRESSED;
    button.input_sequence   = 2;
    auto after              = before;
    after.input_sequence    = 3;
    after.x                 = 30;
    auto latest             = after;
    latest.input_sequence   = 4;
    latest.x                = 40;
    for (const auto& event : {before, button, after, latest})
    {
        CHECK(client_async_tcp_send_message(client, -1, WD_MSG_POINTER_EVENT, &event, sizeof(event)));
    }
    const auto queued = client_async_tcp_sender_stats(client);
    CHECK(queued.coalesced == 1 && queued.pending_bytes == 3 * wire_size && queued.overflows == 0);

    Sink sink;
    CHECK(client_async_tcp_sender_drain_secure(client, 7, submit, &sink, 10) == 0);
    sink.result = 0;
    for (const auto& expected : {before, button, latest})
    {
        CHECK(client_async_tcp_sender_drain_secure(client, 7, submit, &sink, 10) == 1);
        check_frame(sink, WD_MSG_POINTER_EVENT, &expected, sizeof(expected));
    }
    CHECK(client_async_tcp_sender_drain_secure(client, 7, submit, &sink, 10) == 0);
    const auto final = client_async_tcp_sender_destroy(client);
    CHECK(final.secure_accepted == 3 && final.failed == 0 && final.pending_bytes == 0);
}

int main() {
    test_motion_cannot_cross_button();
    wd_link_probe_payload ping{1, 2, 3, 4};
    constexpr auto        size = sizeof(ping);
    Sink                  sink;
    wd_async_tcp_sender*  server = nullptr;
    CHECK(!wd_async_tcp_sender_create_secure(&server, 0));
    CHECK(wd_async_tcp_sender_create_secure(&server, 7));
    CHECK(!wd_async_tcp_sender_ring_active(server));
    CHECK(wd_async_tcp_sender_is_secure(server) && !wd_async_tcp_sender_is_secure(nullptr));
    CHECK(!wd_async_tcp_send_message(server, 0, WD_MSG_LINK_PROBE_PING, &ping, size));
    wd_async_tcp_sender_set_max_pending_bytes(server, WD_TCP_HEADER_WIRE_SIZE + size);
    CHECK(wd_async_tcp_send_message(server, -1, WD_MSG_LINK_PROBE_PING, &ping, size));
    CHECK(!wd_async_tcp_send_message(server, -1, WD_MSG_LINK_PROBE_PING, &ping, size));
    CHECK(wd_async_tcp_sender_drain_secure(server, 8, submit, &sink, 10) == -ESTALE && sink.calls == 0);
    CHECK(wd_async_tcp_sender_drain_secure(server, 7, submit, &sink, 10) == 0);
    CHECK(wd_async_tcp_sender_pending_bytes(server) == WD_TCP_HEADER_WIRE_SIZE + size);
    sink.result = 0;
    CHECK(wd_async_tcp_sender_drain_secure(server, 7, submit, &sink, 10) == 1);
    CHECK(wd_async_tcp_sender_secure_accepted(server) == 1 && wd_async_tcp_sender_completed(server) == 0);
    check_frame(sink, WD_MSG_LINK_PROBE_PING, &ping, size);
    void* payload  = nullptr;
    auto* prepared = wd_async_tcp_prepare_message(WD_MSG_LINK_PROBE_PING, size, &payload);
    CHECK(prepared && payload);
    std::memcpy(payload, &ping, size);
    CHECK(wd_async_tcp_send_prepared_message(server, -1, prepared));
    CHECK(wd_async_tcp_sender_drop_message_type(server, WD_MSG_LINK_PROBE_PING) == 1);
    auto* owned = wd_buffer_alloc(size);
    CHECK(owned);
    std::memcpy(wd_buffer_data(owned), &ping, size);
    CHECK(wd_async_tcp_send_owned_message(server, -1, WD_MSG_LINK_PROBE_PING, nullptr, 0, owned, 0, size));
    wd_buffer_release(owned);
    CHECK(wd_async_tcp_sender_drain_secure(server, 7, submit, &sink, 10) == 1);
    check_frame(sink, WD_MSG_LINK_PROBE_PING, &ping, size);
    Completion completion;
    CHECK(wd_async_tcp_send_message_ex(server, -1, WD_MSG_LINK_PROBE_PING, &ping, size, complete, &completion));
    CHECK(wd_async_tcp_sender_drain_secure(server, 7, submit, &sink, 10) == 1);
    check_frame(sink, WD_MSG_LINK_PROBE_PING, &ping, size);
    CHECK(completion.count == 0);
    CHECK(wd_async_tcp_sender_drop_message_type(server, WD_MSG_LINK_PROBE_PING) == 0);
    wd_async_tcp_sender_secure_finish(server, 8);
    CHECK(completion.count == 0);
    wd_async_tcp_sender_secure_finish(server, 7);
    CHECK(completion.count == 1 && completion.success);
    CHECK(wd_async_tcp_sender_pending_bytes(server) == 0);
    CHECK(wd_async_tcp_send_message(server, -1, WD_MSG_LINK_PROBE_PING, &ping, size));
    sink.result = -EPROTO;
    CHECK(wd_async_tcp_sender_drain_secure(server, 7, submit, &sink, 10) == -EPROTO);
    CHECK(!wd_async_tcp_send_message(server, -1, WD_MSG_LINK_PROBE_PING, &ping, size));
    wd_async_tcp_sender_destroy(server);
    auto* client = client_async_tcp_sender_create_secure(7, WD_TCP_HEADER_WIRE_SIZE + sizeof(wd_pointer_event_payload));
    CHECK(client && !client_async_tcp_sender_ring_active(client));
    CHECK(!client_async_tcp_send_message(client, 0, WD_MSG_LINK_PROBE_PONG, &ping, size));
    wd_pointer_event_payload motion{};
    motion.event_type = WD_POINTER_EVENT_MOTION;
    motion.x          = 1;
    CHECK(client_async_tcp_send_message(client, -1, WD_MSG_POINTER_EVENT, &motion, sizeof(motion)));
    sink.result = -EAGAIN;
    CHECK(client_async_tcp_sender_drain_secure(client, 7, submit, &sink, 10) == 0);
    motion.x = 2;
    CHECK(client_async_tcp_send_message(client, -1, WD_MSG_POINTER_EVENT, &motion, sizeof(motion)));
    CHECK(client_async_tcp_sender_stats(client).coalesced == 1);
    CHECK(client_async_tcp_try_send_message(client, -1, WD_MSG_LINK_PROBE_PONG, &ping, size) == ClientAsyncTcpSendResult::Backpressure);
    CHECK(client_async_tcp_sender_drain_secure(client, 8, submit, &sink, 10) == -ESTALE);
    sink.result = 0;
    CHECK(client_async_tcp_sender_drain_secure(client, 7, submit, &sink, 10) == 1);
    check_frame(sink, WD_MSG_POINTER_EVENT, &motion, sizeof(motion));
    CHECK(client_async_tcp_sender_stats(client).completed == 0);
    CHECK(client_async_tcp_send_message(client, -1, WD_MSG_LINK_PROBE_PONG, &ping, size));
    auto stats = client_async_tcp_sender_destroy(client);
    CHECK(stats.secure_accepted == 1 && stats.failed == 1 && stats.pending_bytes == 0);
    return 0;
}
