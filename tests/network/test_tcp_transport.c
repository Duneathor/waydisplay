#include "../test_check.h"
#include "waydisplay/wd_net.h"

#include <errno.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

struct test_stream {
    uint8_t bytes[256];
    size_t  available;
    size_t  offset;
    size_t  written;
    size_t  write_limit;
    int     read_error;
    bool    eof;
    bool    overreport;
};

static ssize_t test_read(void* context, void* data, size_t size) {
    struct test_stream* stream = context;
    if (stream->overreport)
    {
        return (ssize_t)size + 1;
    }
    if (stream->read_error)
    {
        int result         = stream->read_error;
        stream->read_error = 0;
        return result;
    }
    size_t count = stream->available - stream->offset;
    if (count == 0)
    {
        return stream->eof ? 0 : -EAGAIN;
    }
    if (count > size)
    {
        count = size;
    }
    memcpy(data, stream->bytes + stream->offset, count);
    stream->offset += count;
    return (ssize_t)count;
}

static ssize_t test_writev(void* context, const struct iovec* iov, size_t count) {
    struct test_stream* stream = context;
    if (stream->overreport)
    {
        return 1000;
    }
    if (stream->write_limit == 0)
    {
        return -EAGAIN;
    }
    size_t consumed = 0;
    for (size_t i = 0; i < count && consumed < stream->write_limit; ++i)
    {
        size_t n = iov[i].iov_len;
        if (n > stream->write_limit - consumed)
        {
            n = stream->write_limit - consumed;
        }
        WD_TEST_CHECK(n <= sizeof(stream->bytes) - stream->written);
        memcpy(stream->bytes + stream->written, iov[i].iov_base, n);
        stream->written += n;
        consumed += n;
    }
    return (ssize_t)consumed;
}

static const struct wd_tcp_transport_ops test_ops = {test_read, test_writev};

static void test_adapter_reader(void) {
    struct test_stream            stream       = {0};
    const struct wd_tcp_transport transport    = wd_tcp_transport_adapter(&test_ops, &stream);
    const size_t                  payload_size = sizeof(struct wd_link_probe_payload);
    const size_t                  frame_size   = WD_TCP_HEADER_WIRE_SIZE + payload_size;
    WD_TEST_CHECK(wd_tcp_frame_header_encode(stream.bytes, WD_MSG_LINK_PROBE_PING, (uint32_t)payload_size));
    /* A second coalesced frame must stay unread until the next call. */
    for (size_t i = 0; i < payload_size; ++i)
    {
        stream.bytes[WD_TCP_HEADER_WIRE_SIZE + i] = (uint8_t)(i + 1);
    }
    memcpy(stream.bytes + frame_size, stream.bytes, frame_size);
    struct wd_tcp_reader  reader;
    struct wd_tcp_message message;
    wd_tcp_reader_init(&reader, (uint32_t)payload_size);
    stream.available  = 4;
    stream.read_error = -EINTR;
    WD_TEST_CHECK(wd_tcp_reader_receive_transport(&reader, &transport, 100, 1000, 5000, &message) == WD_TCP_READER_NEED_MORE);
    WD_TEST_CHECK(reader.header_size == 4 && !message.buffer);
    WD_TEST_CHECK(wd_tcp_reader_deadline_ns(&reader) == 1100);
    stream.available = WD_TCP_HEADER_WIRE_SIZE + 3;
    WD_TEST_CHECK(wd_tcp_reader_receive_transport(&reader, &transport, 200, 1000, 5000, &message) == WD_TCP_READER_NEED_MORE);
    WD_TEST_CHECK(reader.payload_received == 3 && !message.buffer);
    stream.available = 2 * frame_size;
    WD_TEST_CHECK(wd_tcp_reader_receive_transport(&reader, &transport, 300, 1000, 5000, &message) == WD_TCP_READER_MESSAGE);
    WD_TEST_CHECK(stream.offset == frame_size && message.message_type == WD_MSG_LINK_PROBE_PING);
    WD_TEST_CHECK(message.payload_size == payload_size);
    WD_TEST_CHECK(memcmp(message.payload, stream.bytes + WD_TCP_HEADER_WIRE_SIZE, payload_size) == 0);
    for (size_t i = 0; i < WD_TCP_PAYLOAD_PADDING_BYTES; ++i)
    {
        WD_TEST_CHECK(message.payload[payload_size + i] == 0);
    }
    wd_tcp_message_release(&message);
    WD_TEST_CHECK(wd_tcp_reader_receive_transport(&reader, &transport, 301, 1000, 5000, &message) == WD_TCP_READER_MESSAGE);
    WD_TEST_CHECK(stream.offset == 2 * frame_size);
    wd_tcp_message_release(&message);
    stream.eof = true;
    WD_TEST_CHECK(wd_tcp_reader_receive_transport(&reader, &transport, 302, 1000, 5000, &message) == WD_TCP_READER_PEER_CLOSED);
    wd_tcp_reader_reset(&reader);
    stream.eof        = false;
    stream.overreport = true;
    WD_TEST_CHECK(wd_tcp_reader_receive_transport(&reader, &transport, 303, 1000, 5000, &message) == WD_TCP_READER_IO_ERROR);
    struct wd_tcp_reader_failure failure;
    wd_tcp_reader_get_failure(&reader, &failure);
    WD_TEST_CHECK(failure.sys_errno == EIO && failure.header_received == 0);
    wd_tcp_reader_reset(&reader);
    stream.overreport = false;
    stream.offset     = 0;
    stream.available  = 1;
    WD_TEST_CHECK(wd_tcp_reader_receive_transport(&reader, &transport, 400, 100, 500, &message) == WD_TCP_READER_NEED_MORE);
    WD_TEST_CHECK(wd_tcp_reader_receive_transport(&reader, &transport, 500, 100, 500, &message) == WD_TCP_READER_TIMED_OUT);
    wd_tcp_reader_reset(&reader);
    stream.offset    = 0;
    stream.available = WD_TCP_HEADER_WIRE_SIZE;
    memset(stream.bytes, 0, WD_TCP_HEADER_WIRE_SIZE);
    WD_TEST_CHECK(wd_tcp_reader_receive_transport(&reader, &transport, 600, 100, 500, &message) == WD_TCP_READER_INVALID_FRAME);
    wd_tcp_reader_destroy(&reader);
}

static void test_frame_lifetime_and_partial_failure(void) {
    struct test_stream            stream    = {0};
    const struct wd_tcp_transport transport = wd_tcp_transport_adapter(&test_ops, &stream);
    const uint32_t                size      = sizeof(struct wd_link_probe_payload);
    WD_TEST_CHECK(wd_tcp_frame_header_encode(stream.bytes, WD_MSG_LINK_PROBE_PING, size));
    struct wd_tcp_reader         reader;
    struct wd_tcp_message        message;
    struct wd_tcp_reader_failure failure;
    wd_tcp_reader_init(&reader, 256);

    // Continued progress refreshes the idle deadline, never the lifetime.
    stream.available = 1;
    WD_TEST_CHECK(wd_tcp_reader_receive_transport(&reader, &transport, 100, 100, 200, &message) == WD_TCP_READER_NEED_MORE);
    stream.available = WD_TCP_HEADER_WIRE_SIZE;
    WD_TEST_CHECK(wd_tcp_reader_receive_transport(&reader, &transport, 190, 100, 200, &message) == WD_TCP_READER_NEED_MORE);
    stream.available += 2;
    WD_TEST_CHECK(wd_tcp_reader_receive_transport(&reader, &transport, 280, 100, 200, &message) == WD_TCP_READER_NEED_MORE);
    WD_TEST_CHECK(wd_tcp_reader_deadline_ns(&reader) == 300);
    stream.available = WD_TCP_HEADER_WIRE_SIZE + size;
    WD_TEST_CHECK(wd_tcp_reader_receive_transport(&reader, &transport, 300, 100, 200, &message) == WD_TCP_READER_TIMED_OUT);
    wd_tcp_reader_get_failure(&reader, &failure);
    WD_TEST_CHECK(failure.stage == WD_TCP_READER_STAGE_PAYLOAD && failure.payload_received == 2 && !message.buffer);
    WD_TEST_CHECK(stream.offset == WD_TCP_HEADER_WIRE_SIZE + 2);

    wd_tcp_reader_reset(&reader);
    WD_TEST_CHECK(!wd_tcp_reader_has_partial_frame(&reader) && wd_tcp_reader_deadline_ns(&reader) == 0);
    stream.offset = 0;
    stream.available = WD_TCP_HEADER_WIRE_SIZE + 1;
    WD_TEST_CHECK(wd_tcp_reader_receive_transport(&reader, &transport, 400, 0, 200, &message) == WD_TCP_READER_NEED_MORE);
    WD_TEST_CHECK(wd_tcp_reader_deadline_ns(&reader) == 600);
    stream.read_error = -ECONNRESET;
    WD_TEST_CHECK(wd_tcp_reader_receive_transport(&reader, &transport, 401, 0, 200, &message) == WD_TCP_READER_IO_ERROR);
    wd_tcp_reader_get_failure(&reader, &failure);
    WD_TEST_CHECK(failure.stage == WD_TCP_READER_STAGE_PAYLOAD && failure.sys_errno == ECONNRESET);
    WD_TEST_CHECK(failure.payload_received == 1 && failure.payload_size == size && !message.buffer);

    wd_tcp_reader_reset(&reader);
    stream.offset = 0;
    WD_TEST_CHECK(wd_tcp_reader_receive_transport(&reader, &transport, UINT64_MAX - 5, 100, 0, &message) == WD_TCP_READER_NEED_MORE);
    WD_TEST_CHECK(wd_tcp_reader_deadline_ns(&reader) == UINT64_MAX);
    stream.available = WD_TCP_HEADER_WIRE_SIZE + size;
    WD_TEST_CHECK(wd_tcp_reader_receive_transport(&reader, &transport, UINT64_MAX - 1, 100, 0, &message) == WD_TCP_READER_MESSAGE);
    WD_TEST_CHECK(message.payload_size == size && !wd_tcp_reader_has_partial_frame(&reader));
    wd_tcp_message_release(&message);
    wd_tcp_reader_destroy(&reader);
}

static void test_security_path_reader(void) {
    struct test_stream            stream    = {0};
    const struct wd_tcp_transport transport = wd_tcp_transport_adapter(&test_ops, &stream);
    struct wd_tcp_header          header    = {.magic            = WD_SECURITY_TCP_MAGIC,
                                               .protocol_version = WD_SECURITY_PROTOCOL_VERSION,
                                               .message_type     = WD_SECURITY_MSG_PATH_OFFER,
                                               .payload_size     = sizeof(struct wd_security_path_offer_wire)};
    const size_t                  total     = WD_SECURITY_TCP_HEADER_WIRE_SIZE + header.payload_size;
    WD_TEST_CHECK(wd_tcp_header_encode(stream.bytes, &header));
    stream.available = total;
    struct wd_tcp_reader  reader;
    struct wd_tcp_message message;
    wd_tcp_reader_init(&reader, 256);
    WD_TEST_CHECK(wd_tcp_reader_receive_transport(&reader, &transport, 1, 1000, 5000, &message) == WD_TCP_READER_INVALID_FRAME);
    wd_tcp_reader_reset(&reader);
    stream.offset               = 0;
    stream.available            = 3;
    reader.security_path_frames = true;
    reader.sensitive_payloads   = true;
    WD_TEST_CHECK(wd_tcp_reader_receive_transport(&reader, &transport, 2, 1000, 5000, &message) == WD_TCP_READER_NEED_MORE);
    stream.available = total;
    WD_TEST_CHECK(wd_tcp_reader_receive_transport(&reader, &transport, 3, 1000, 5000, &message) == WD_TCP_READER_MESSAGE);
    WD_TEST_CHECK(message.wire_magic == WD_SECURITY_TCP_MAGIC && message.message_type == WD_SECURITY_MSG_PATH_OFFER);
    struct wd_buffer* retained = wd_buffer_retain(message.buffer);
    WD_TEST_CHECK(retained && wd_buffer_size(retained) == header.payload_size);
    memset(wd_buffer_data(retained), 0xa5, header.payload_size);
    wd_tcp_message_release(&message);
    for (size_t i = 0; i < header.payload_size; ++i)
        WD_TEST_CHECK(wd_buffer_const_data(retained)[i] == 0xa5);
    wd_buffer_release(retained);
    WD_TEST_CHECK(reader.security_path_frames && reader.sensitive_payloads);
    stream.offset = 0;
    header.payload_size++;
    WD_TEST_CHECK(wd_tcp_header_encode(stream.bytes, &header));
    WD_TEST_CHECK(wd_tcp_reader_receive_transport(&reader, &transport, 4, 1000, 5000, &message) == WD_TCP_READER_INVALID_FRAME);
    for (uint16_t type = WD_SECURITY_MSG_REKEY_PREPARE; type <= WD_SECURITY_MSG_REKEY_REQUEST; ++type)
    {
        wd_tcp_reader_reset(&reader);
        stream.offset       = 0;
        header.message_type = type;
        header.payload_size = type == WD_SECURITY_MSG_REKEY_REQUEST ? sizeof(struct wd_security_rekey_request_wire)
                                                                    : sizeof(struct wd_security_rekey_transition_wire);
        stream.available    = WD_TCP_HEADER_WIRE_SIZE + header.payload_size;
        WD_TEST_CHECK(wd_tcp_header_encode(stream.bytes, &header));
        reader.security_path_frames = false;
        WD_TEST_CHECK(wd_tcp_reader_receive_transport(&reader, &transport, 5, 1000, 5000, &message) == WD_TCP_READER_INVALID_FRAME);
        wd_tcp_reader_reset(&reader);
        stream.offset               = 0;
        reader.security_path_frames = true;
        WD_TEST_CHECK(wd_tcp_reader_receive_transport(&reader, &transport, 6, 1000, 5000, &message) == WD_TCP_READER_MESSAGE);
        WD_TEST_CHECK(message.wire_magic == WD_SECURITY_TCP_MAGIC && message.message_type == type);
        wd_tcp_message_release(&message);
    }
    wd_tcp_reader_destroy(&reader);
}

static void test_adapter_writer(void) {
    struct test_stream            stream    = {0};
    const struct wd_tcp_transport transport = wd_tcp_transport_adapter(&test_ops, &stream);
    uint8_t                       prefix[]  = {0, 1, 2, 3, 4};
    uint8_t                       payload[] = {5, 6, 7, 8, 9, 10};
    struct iovec                  iov[2];
    size_t                        sent  = 0;
    const size_t                  total = sizeof(prefix) + sizeof(payload);
    WD_TEST_CHECK(wd_tcp_frame_iov(prefix, sizeof(prefix), payload, sizeof(payload), 0, iov) == 2);
    WD_TEST_CHECK(iov[0].iov_base == prefix && iov[1].iov_base == payload);
    WD_TEST_CHECK(wd_tcp_transport_writev_some(&transport, iov, 2) == -EAGAIN);
    WD_TEST_CHECK(stream.written == 0);
    stream.write_limit = 3;
    while (sent < total)
    {
        const unsigned count = wd_tcp_frame_iov(prefix, sizeof(prefix), payload, sizeof(payload), sent, iov);
        WD_TEST_CHECK(count == (sent < sizeof(prefix) ? 2u : 1u));
        const ssize_t n = wd_tcp_transport_writev_some(&transport, iov, count);
        WD_TEST_CHECK(n > 0);
        const enum wd_async_tcp_send_progress progress = wd_async_tcp_advance(total, &sent, (int)n);
        WD_TEST_CHECK(progress == (sent == total ? WD_ASYNC_TCP_SEND_COMPLETE : WD_ASYNC_TCP_SEND_PARTIAL));
        WD_TEST_CHECK(!wd_async_tcp_message_is_replaceable(false, sent));
    }
    WD_TEST_CHECK(stream.written == total);
    WD_TEST_CHECK(memcmp(stream.bytes, prefix, sizeof(prefix)) == 0);
    WD_TEST_CHECK(memcmp(stream.bytes + sizeof(prefix), payload, sizeof(payload)) == 0);
    WD_TEST_CHECK(wd_tcp_frame_iov(prefix, sizeof(prefix), payload, sizeof(payload), sent, iov) == 0);
    WD_TEST_CHECK(wd_tcp_frame_iov(NULL, 1, payload, sizeof(payload), 0, iov) == 0);
    WD_TEST_CHECK(wd_tcp_frame_iov(prefix, SIZE_MAX, payload, sizeof(payload), 0, iov) == 0);
    WD_TEST_CHECK(wd_tcp_frame_iov(prefix, sizeof(prefix), NULL, 0, 0, iov) == 1);
    stream.overreport = true;
    WD_TEST_CHECK(wd_tcp_transport_writev_some(&transport, iov, 1) == -EIO);
    WD_TEST_CHECK(wd_tcp_transport_writev_some(&transport, iov, 0) == -EINVAL);
    const struct wd_tcp_transport invalid = wd_tcp_transport_adapter(NULL, NULL);
    WD_TEST_CHECK(wd_tcp_transport_writev_some(&invalid, iov, 1) == -EINVAL);
    WD_TEST_CHECK(wd_tcp_transport_read_some(&invalid, prefix, sizeof(prefix)) == -EINVAL);
}

static void test_plaintext_socket(void) {
    int sockets[2];
    WD_TEST_CHECK(socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sockets) == 0);
    const struct wd_tcp_transport sender   = wd_tcp_transport_socket(sockets[0]);
    const struct wd_tcp_transport receiver = wd_tcp_transport_socket(sockets[1]);
    struct wd_link_probe_payload  payload;
    memset(&payload, 0x7a, sizeof(payload));
    uint8_t header[WD_TCP_HEADER_WIRE_SIZE];
    WD_TEST_CHECK(wd_tcp_frame_header_encode(header, WD_MSG_LINK_PROBE_PING, sizeof(payload)));
    uint8_t byte;
    WD_TEST_CHECK(wd_tcp_transport_read_some(&receiver, &byte, 1) == -EAGAIN);
    struct iovec iov[2];
    WD_TEST_CHECK(wd_tcp_frame_iov(header, sizeof(header), &payload, sizeof(payload), 0, iov) == 2);
    WD_TEST_CHECK(wd_tcp_transport_writev_some(&sender, iov, 2) == (ssize_t)(sizeof(header) + sizeof(payload)));
    struct wd_tcp_reader  reader;
    struct wd_tcp_message message;
    wd_tcp_reader_init(&reader, sizeof(payload));
    WD_TEST_CHECK(wd_tcp_reader_receive(&reader, sockets[1], 100, 1000, 5000, &message) == WD_TCP_READER_MESSAGE);
    WD_TEST_CHECK(message.message_type == WD_MSG_LINK_PROBE_PING && message.payload_size == sizeof(payload));
    WD_TEST_CHECK(memcmp(message.payload, &payload, sizeof(payload)) == 0);
    wd_tcp_message_release(&message);
    WD_TEST_CHECK(wd_send_tcp_message(sockets[0], WD_MSG_LINK_PROBE_PING, &payload, sizeof(payload)));
    WD_TEST_CHECK(wd_tcp_reader_receive_transport(&reader, &receiver, 200, 1000, 5000, &message) == WD_TCP_READER_MESSAGE);
    WD_TEST_CHECK(memcmp(message.payload, &payload, sizeof(payload)) == 0);
    wd_tcp_message_release(&message);
    close(sockets[1]);
    WD_TEST_CHECK(wd_tcp_transport_writev_some(&sender, iov, 2) == -EPIPE);
    wd_tcp_reader_destroy(&reader);
    close(sockets[0]);
}

int main(void) {
    test_adapter_reader();
    test_frame_lifetime_and_partial_failure();
    test_security_path_reader();
    test_adapter_writer();
    test_plaintext_socket();
    return 0;
}
