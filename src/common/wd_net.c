#include "waydisplay/wd_net.h"

#include "waydisplay/wd_config.h"
#include "waydisplay/wd_protocol.h"
#include "waydisplay/wd_protocol_codec.h"
#include "waydisplay/wd_protocol_dispatch.h"
#include "waydisplay/wd_time.h"

#include <errno.h>
#include <limits.h>
#include <poll.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <unistd.h>

bool wd_send_all(int fd, const void* data, size_t size) {
    const uint8_t* p = (const uint8_t*)data;

    while (size > 0)
    {
        ssize_t n = wd_tcp_socket_write(fd, p, size, 0);

        if (n < 0)
        {
            if (n == -EINTR)
            {
                continue;
            }

            return false;
        }

        if (n == 0)
        {
            return false;
        }

        p += (size_t)n;
        size -= (size_t)n;
    }

    return true;
}

static void wd_tcp_reader_mark_failure(struct wd_tcp_reader* reader, enum wd_tcp_reader_failure_stage stage, int sys_errno) {
    if (!reader)
    {
        return;
    }
    reader->failure_stage = stage;
    reader->failure_errno = sys_errno;
}

static enum wd_tcp_reader_failure_stage wd_tcp_reader_current_stage(const struct wd_tcp_reader* reader) {
    return reader && reader->header_decoded ? WD_TCP_READER_STAGE_PAYLOAD : WD_TCP_READER_STAGE_HEADER;
}

const char* wd_tcp_reader_status_name(enum wd_tcp_reader_status status) {
    switch (status)
    {
    case WD_TCP_READER_NEED_MORE:
        return "need-more";
    case WD_TCP_READER_MESSAGE:
        return "message";
    case WD_TCP_READER_PEER_CLOSED:
        return "peer-closed";
    case WD_TCP_READER_INVALID_FRAME:
        return "invalid-frame";
    case WD_TCP_READER_IO_ERROR:
        return "io-error";
    case WD_TCP_READER_TIMED_OUT:
        return "timed-out";
    case WD_TCP_READER_CANCELLED:
        return "cancelled";
    }
    return "unknown";
}

const char* wd_tcp_reader_failure_stage_name(enum wd_tcp_reader_failure_stage stage) {
    switch (stage)
    {
    case WD_TCP_READER_STAGE_NONE:
        return "none";
    case WD_TCP_READER_STAGE_ARGUMENT:
        return "argument";
    case WD_TCP_READER_STAGE_HEADER:
        return "header";
    case WD_TCP_READER_STAGE_PAYLOAD:
        return "payload";
    case WD_TCP_READER_STAGE_ALLOCATION:
        return "allocation";
    case WD_TCP_READER_STAGE_VALIDATION:
        return "validation";
    case WD_TCP_READER_STAGE_POLL:
        return "poll";
    }
    return "unknown";
}

void wd_tcp_reader_get_failure(const struct wd_tcp_reader* reader, struct wd_tcp_reader_failure* out_failure) {
    if (!out_failure)
    {
        return;
    }
    memset(out_failure, 0, sizeof(*out_failure));
    if (!reader)
    {
        return;
    }
    out_failure->sys_errno        = reader->failure_errno;
    out_failure->stage            = reader->failure_stage;
    out_failure->header_received  = reader->header_size;
    out_failure->payload_received = reader->payload_received;
    out_failure->payload_size     = reader->payload_size;
    out_failure->message_type     = reader->message_type;
    out_failure->header_decoded   = reader->header_decoded;
}

static void wd_tcp_reader_clear_frame(struct wd_tcp_reader* reader) {
    const uint32_t max_payload_size     = reader->max_payload_size;
    const bool     security_path_frames = reader->security_path_frames;
    const bool     sensitive_payloads   = reader->sensitive_payloads;
    memset(reader, 0, sizeof(*reader));
    reader->max_payload_size     = max_payload_size;
    reader->security_path_frames = security_path_frames;
    reader->sensitive_payloads   = sensitive_payloads;
}

void wd_tcp_reader_init(struct wd_tcp_reader* reader, uint32_t max_payload_size) {
    if (!reader)
    {
        return;
    }

    memset(reader, 0, sizeof(*reader));
    reader->max_payload_size = max_payload_size;
}

void wd_tcp_reader_reset(struct wd_tcp_reader* reader) {
    if (!reader)
    {
        return;
    }

    wd_buffer_release(reader->payload_buffer);
    wd_tcp_reader_clear_frame(reader);
}

void wd_tcp_reader_destroy(struct wd_tcp_reader* reader) {
    wd_tcp_reader_reset(reader);
}

bool wd_tcp_reader_has_partial_frame(const struct wd_tcp_reader* reader) {
    return reader && (reader->header_size != 0 || reader->payload_received != 0 || reader->payload_size != 0);
}

uint64_t wd_tcp_reader_deadline_ns(const struct wd_tcp_reader* reader) {
    if (!reader)
    {
        return 0;
    }
    if (reader->idle_deadline_ns == 0)
    {
        return reader->frame_deadline_ns;
    }
    if (reader->frame_deadline_ns == 0)
    {
        return reader->idle_deadline_ns;
    }
    return reader->idle_deadline_ns < reader->frame_deadline_ns ? reader->idle_deadline_ns : reader->frame_deadline_ns;
}

void wd_tcp_message_release(struct wd_tcp_message* message) {
    if (!message)
    {
        return;
    }

    wd_buffer_release(message->buffer);
    memset(message, 0, sizeof(*message));
}

struct wd_buffer* wd_tcp_message_take_buffer(struct wd_tcp_message* message) {
    if (!message || !message->buffer)
    {
        return NULL;
    }

    struct wd_buffer* buffer = message->buffer;
    message->buffer          = NULL;
    message->payload         = NULL;
    message->payload_size    = 0;
    return buffer;
}

static uint64_t wd_tcp_deadline_after(uint64_t now_ns, uint64_t timeout_ns) {
    if (timeout_ns == 0)
    {
        return 0;
    }
    return UINT64_MAX - now_ns < timeout_ns ? UINT64_MAX : now_ns + timeout_ns;
}

static bool wd_tcp_reader_timed_out(const struct wd_tcp_reader* reader, uint64_t now_ns) {
    return reader && ((reader->idle_deadline_ns != 0 && now_ns >= reader->idle_deadline_ns) ||
                      (reader->frame_deadline_ns != 0 && now_ns >= reader->frame_deadline_ns));
}

static void wd_tcp_reader_note_progress(struct wd_tcp_reader* reader, uint64_t now_ns, uint64_t idle_timeout_ns,
                                        uint64_t max_frame_lifetime_ns) {
    if (reader->frame_deadline_ns == 0)
    {
        reader->frame_deadline_ns = wd_tcp_deadline_after(now_ns, max_frame_lifetime_ns);
    }
    reader->idle_deadline_ns = wd_tcp_deadline_after(now_ns, idle_timeout_ns);
}

static enum wd_tcp_reader_status wd_tcp_reader_recv_bytes(struct wd_tcp_reader* reader, const struct wd_tcp_transport* transport,
                                                          uint8_t* destination, size_t* received, size_t expected, uint64_t now_ns,
                                                          uint64_t idle_timeout_ns, uint64_t max_frame_lifetime_ns,
                                                          enum wd_tcp_reader_failure_stage stage) {
    while (*received < expected)
    {
        ssize_t count = wd_tcp_transport_read_some(transport, destination + *received, expected - *received);
        if (count > 0)
        {
            *received += (size_t)count;
            wd_tcp_reader_note_progress(reader, now_ns, idle_timeout_ns, max_frame_lifetime_ns);
            continue;
        }

        if (count == 0)
        {
            wd_tcp_reader_mark_failure(reader, stage, 0);
            return WD_TCP_READER_PEER_CLOSED;
        }

        if (count == -EINTR)
        {
            continue;
        }

        if (count == -EAGAIN)
        {
            break;
        }

        wd_tcp_reader_mark_failure(reader, stage, (int)-count);
        return WD_TCP_READER_IO_ERROR;
    }

    if (*received == expected)
    {
        return WD_TCP_READER_MESSAGE;
    }

    if (wd_tcp_reader_timed_out(reader, now_ns))
    {
        wd_tcp_reader_mark_failure(reader, stage, 0);
        return WD_TCP_READER_TIMED_OUT;
    }
    return WD_TCP_READER_NEED_MORE;
}

enum wd_tcp_reader_status wd_tcp_reader_receive_transport(struct wd_tcp_reader* reader, const struct wd_tcp_transport* transport,
                                                          uint64_t now_ns, uint64_t idle_timeout_ns, uint64_t max_frame_lifetime_ns,
                                                          struct wd_tcp_message* out_message) {
    if (!reader || !wd_tcp_transport_can_read(transport) || !out_message || reader->max_payload_size == 0)
    {
        wd_tcp_reader_mark_failure(reader, WD_TCP_READER_STAGE_ARGUMENT, EINVAL);
        return WD_TCP_READER_IO_ERROR;
    }

    memset(out_message, 0, sizeof(*out_message));
    if (wd_tcp_reader_has_partial_frame(reader) && wd_tcp_reader_timed_out(reader, now_ns))
    {
        wd_tcp_reader_mark_failure(reader, wd_tcp_reader_current_stage(reader), 0);
        return WD_TCP_READER_TIMED_OUT;
    }

    enum wd_tcp_reader_status status =
        wd_tcp_reader_recv_bytes(reader, transport, reader->header_bytes, &reader->header_size, WD_TCP_HEADER_WIRE_SIZE, now_ns,
                                 idle_timeout_ns, max_frame_lifetime_ns, WD_TCP_READER_STAGE_HEADER);
    if (status != WD_TCP_READER_MESSAGE)
    {
        return status;
    }

    if (!reader->header_decoded)
    {
        struct wd_tcp_header header;
        if (!wd_tcp_header_decode(reader->header_bytes, &header))
        {
            wd_tcp_reader_mark_failure(reader, WD_TCP_READER_STAGE_VALIDATION, 0);
            return WD_TCP_READER_INVALID_FRAME;
        }

        const bool path_frame =
            reader->security_path_frames && header.magic == WD_SECURITY_TCP_MAGIC &&
            header.protocol_version == WD_SECURITY_PROTOCOL_VERSION &&
            ((header.message_type == WD_SECURITY_MSG_PATH_OFFER && header.payload_size == sizeof(struct wd_security_path_offer_wire)) ||
             (header.message_type == WD_SECURITY_MSG_PATH_OK && header.payload_size == sizeof(struct wd_security_path_ok_wire)) ||
             (header.message_type >= WD_SECURITY_MSG_REKEY_PREPARE && header.message_type <= WD_SECURITY_MSG_REKEY_ACTIVATE &&
              header.payload_size == sizeof(struct wd_security_rekey_transition_wire)) ||
             (header.message_type == WD_SECURITY_MSG_REKEY_REQUEST &&
              header.payload_size == sizeof(struct wd_security_rekey_request_wire)));
        if (!path_frame && (header.magic != WD_TCP_MAGIC || header.protocol_version != WD_PROTOCOL_VERSION ||
                            header.payload_size > reader->max_payload_size ||
                            !wd_protocol_payload_size_is_valid(header.message_type, header.payload_size)))
        {
            wd_tcp_reader_mark_failure(reader, WD_TCP_READER_STAGE_VALIDATION, 0);
            return WD_TCP_READER_INVALID_FRAME;
        }

        reader->wire_magic     = header.magic;
        reader->message_type   = header.message_type;
        reader->payload_size   = header.payload_size;
        reader->header_decoded = true;
        if (reader->payload_size != 0)
        {
            reader->payload_buffer = reader->sensitive_payloads
                                         ? wd_buffer_alloc_sensitive(reader->payload_size, WD_TCP_PAYLOAD_PADDING_BYTES)
                                         : wd_buffer_alloc_padded(reader->payload_size, WD_TCP_PAYLOAD_PADDING_BYTES);
            if (!reader->payload_buffer)
            {
                wd_tcp_reader_mark_failure(reader, WD_TCP_READER_STAGE_ALLOCATION, ENOMEM);
                return WD_TCP_READER_IO_ERROR;
            }
            reader->payload = wd_buffer_data(reader->payload_buffer);
        }
    }

    if (reader->payload_size != 0)
    {
        size_t payload_received = reader->payload_received;
        status = wd_tcp_reader_recv_bytes(reader, transport, reader->payload, &payload_received, reader->payload_size, now_ns,
                                          idle_timeout_ns, max_frame_lifetime_ns, WD_TCP_READER_STAGE_PAYLOAD);
        reader->payload_received = (uint32_t)payload_received;
        if (status != WD_TCP_READER_MESSAGE)
        {
            return status;
        }
    }

    if (reader->wire_magic == WD_TCP_MAGIC && !wd_protocol_payload_validate(reader->message_type, reader->payload, reader->payload_size))
    {
        wd_tcp_reader_mark_failure(reader, WD_TCP_READER_STAGE_VALIDATION, 0);
        return WD_TCP_READER_INVALID_FRAME;
    }

    out_message->wire_magic   = reader->wire_magic;
    out_message->message_type = reader->message_type;
    out_message->buffer       = reader->payload_buffer;
    out_message->payload      = reader->payload;
    out_message->payload_size = reader->payload_size;
    reader->payload_buffer    = NULL;
    reader->payload           = NULL;
    wd_tcp_reader_clear_frame(reader);
    return WD_TCP_READER_MESSAGE;
}

enum wd_tcp_reader_status wd_tcp_reader_receive(struct wd_tcp_reader* reader, int fd, uint64_t now_ns, uint64_t idle_timeout_ns,
                                                uint64_t max_frame_lifetime_ns, struct wd_tcp_message* out_message) {
    const struct wd_tcp_transport transport = wd_tcp_transport_socket(fd);
    return wd_tcp_reader_receive_transport(reader, &transport, now_ns, idle_timeout_ns, max_frame_lifetime_ns, out_message);
}

enum wd_tcp_reader_status wd_tcp_reader_wait_for_message(struct wd_tcp_reader* reader, int fd, uint64_t idle_timeout_ns,
                                                         uint64_t max_frame_lifetime_ns, uint64_t absolute_deadline_ns,
                                                         uint32_t poll_slice_ms, wd_tcp_wait_continue_fn keep_waiting,
                                                         void* keep_waiting_data, struct wd_tcp_message* out_message) {
    if (!reader || fd < 0 || !out_message || poll_slice_ms == 0)
    {
        wd_tcp_reader_mark_failure(reader, WD_TCP_READER_STAGE_ARGUMENT, EINVAL);
        return WD_TCP_READER_IO_ERROR;
    }

    for (;;)
    {
        if (keep_waiting && !keep_waiting(keep_waiting_data))
        {
            wd_tcp_reader_mark_failure(reader, wd_tcp_reader_current_stage(reader), 0);
            return WD_TCP_READER_CANCELLED;
        }

        uint64_t now_ns = wd_now_ns();
        if (absolute_deadline_ns != 0 && now_ns >= absolute_deadline_ns)
        {
            wd_tcp_reader_mark_failure(reader, wd_tcp_reader_current_stage(reader), 0);
            return WD_TCP_READER_TIMED_OUT;
        }

        const enum wd_tcp_reader_status status =
            wd_tcp_reader_receive(reader, fd, now_ns, idle_timeout_ns, max_frame_lifetime_ns, out_message);
        if (status != WD_TCP_READER_NEED_MORE)
        {
            return status;
        }

        now_ns                           = wd_now_ns();
        uint64_t       deadline_ns       = absolute_deadline_ns;
        const uint64_t frame_deadline_ns = wd_tcp_reader_deadline_ns(reader);
        if (frame_deadline_ns != 0 && (deadline_ns == 0 || frame_deadline_ns < deadline_ns))
        {
            deadline_ns = frame_deadline_ns;
        }

        uint32_t timeout_ms = poll_slice_ms;
        if (deadline_ns != 0)
        {
            if (deadline_ns <= now_ns)
            {
                continue;
            }
            const uint64_t remaining_ns = deadline_ns - now_ns;
            uint64_t       remaining_ms = (remaining_ns + 999999ull) / 1000000ull;
            if (remaining_ms == 0)
            {
                remaining_ms = 1;
            }
            if (remaining_ms < timeout_ms)
            {
                timeout_ms = (uint32_t)remaining_ms;
            }
        }

        struct pollfd pfd;
        memset(&pfd, 0, sizeof(pfd));
        pfd.fd     = fd;
        pfd.events = POLLIN;

        int poll_result;
        do
        {
            poll_result = poll(&pfd, 1, timeout_ms > INT_MAX ? INT_MAX : (int)timeout_ms);
        } while (poll_result < 0 && errno == EINTR);

        if (poll_result < 0 || (poll_result > 0 && (pfd.revents & POLLNVAL) != 0))
        {
            wd_tcp_reader_mark_failure(reader, WD_TCP_READER_STAGE_POLL, poll_result < 0 ? errno : EBADF);
            return WD_TCP_READER_IO_ERROR;
        }
    }
}

bool wd_recv_all(int fd, void* data, size_t size) {
    uint8_t* p = (uint8_t*)data;

    while (size > 0)
    {
        ssize_t n = wd_tcp_socket_read(fd, p, size, 0);

        if (n < 0)
        {
            if (n == -EINTR)
            {
                continue;
            }

            return false;
        }

        if (n == 0)
        {
            return false;
        }

        p += (size_t)n;
        size -= (size_t)n;
    }

    return true;
}

static bool wd_writev_all(int fd, struct iovec* iov, int iovcnt) {
    while (iovcnt > 0)
    {
        ssize_t n = wd_tcp_socket_writev(fd, iov, (size_t)iovcnt, 0);

        if (n < 0)
        {
            if (n == -EINTR)
            {
                continue;
            }

            return false;
        }

        if (n == 0)
        {
            return false;
        }

        size_t written = (size_t)n;
        while (iovcnt > 0 && written >= iov[0].iov_len)
        {
            written -= iov[0].iov_len;
            ++iov;
            --iovcnt;
        }

        if (iovcnt > 0 && written > 0)
        {
            iov[0].iov_base = (uint8_t*)iov[0].iov_base + written;
            iov[0].iov_len -= written;
        }
    }

    return true;
}

bool wd_send_tcp_message(int fd, uint16_t message_type, const void* payload, uint32_t payload_size) {
    uint32_t wire_payload_size = 0;
    if (!wd_protocol_payload_wire_size(message_type, payload, payload_size, &wire_payload_size))
    {
        return false;
    }

    uint8_t wire_header[WD_TCP_HEADER_WIRE_SIZE];
    if (!wd_tcp_frame_header_encode(wire_header, message_type, wire_payload_size))
    {
        return false;
    }

    struct iovec iov[2];
    iov[0].iov_base = wire_header;
    iov[0].iov_len  = sizeof(wire_header);
    iov[1].iov_base = (void*)payload;
    iov[1].iov_len  = wire_payload_size;

    return wd_writev_all(fd, iov, wire_payload_size == 0 ? 1 : 2);
}

bool wd_recv_tcp_message_limited(int fd, uint32_t max_payload_size, uint16_t* out_message_type, uint8_t** out_payload,
                                 uint32_t* out_payload_size) {
    uint8_t  wire_header[WD_TCP_HEADER_WIRE_SIZE];
    uint8_t* wire_payload = NULL;

    if (out_message_type)
    {
        *out_message_type = 0;
    }
    if (out_payload)
    {
        *out_payload = NULL;
    }
    if (out_payload_size)
    {
        *out_payload_size = 0;
    }
    if (!out_message_type || !out_payload || !out_payload_size || max_payload_size == 0)
    {
        return false;
    }

    if (!wd_recv_all(fd, wire_header, sizeof(wire_header)))
    {
        return false;
    }

    struct wd_tcp_header header;
    if (!wd_tcp_header_decode(wire_header, &header) || header.magic != WD_TCP_MAGIC || header.protocol_version != WD_PROTOCOL_VERSION ||
        header.payload_size > max_payload_size || !wd_protocol_payload_size_is_valid(header.message_type, header.payload_size))
    {
        return false;
    }

    if (header.payload_size != 0)
    {
        wire_payload = (uint8_t*)malloc(header.payload_size);
        if (!wire_payload || !wd_recv_all(fd, wire_payload, header.payload_size))
        {
            free(wire_payload);
            return false;
        }
    }

    if (!wd_protocol_payload_validate(header.message_type, wire_payload, header.payload_size))
    {
        free(wire_payload);
        return false;
    }

    *out_message_type = header.message_type;
    *out_payload      = wire_payload;
    *out_payload_size = header.payload_size;
    return true;
}

bool wd_recv_tcp_message(int fd, uint16_t* out_message_type, uint8_t** out_payload, uint32_t* out_payload_size) {
    return wd_recv_tcp_message_limited(fd, WD_TCP_MAX_PAYLOAD_SIZE, out_message_type, out_payload, out_payload_size);
}
