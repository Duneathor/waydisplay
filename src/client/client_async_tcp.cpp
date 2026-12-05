#include "client_async_tcp.hpp"

#include "waydisplay/wd_async_tcp_policy.h"
#include "waydisplay/wd_config.h"
#include "waydisplay/wd_io_uring.h"
#include "waydisplay/wd_log.h"
#include "waydisplay/wd_protocol.h"
#include "waydisplay/wd_protocol_codec.h"
#include "waydisplay/wd_socket_pin.h"
#include "waydisplay/wd_tcp_transport.h"
#include "waydisplay/wd_uring_perf.h"

#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <liburing.h>
#include <limits>
#include <mutex>
#include <new>
#include <sys/socket.h>
#include <unistd.h>
#include <vector>

#ifndef WD_CLIENT_ASYNC_TCP_DRAIN_LIMIT
#define WD_CLIENT_ASYNC_TCP_DRAIN_LIMIT WD_ASYNC_SENDER_DRAIN_LIMIT
#endif
#ifndef WD_CLIENT_ASYNC_TCP_DRAIN_SLEEP_US
#define WD_CLIENT_ASYNC_TCP_DRAIN_SLEEP_US WD_ASYNC_SENDER_DRAIN_SLEEP_US
#endif

namespace waydisplay {
namespace {

char        g_cancel_cqe_tag;
void* const CANCEL_CQE = &g_cancel_cqe_tag;

struct Message {
    WD_UP_REQUEST
    Message*             next         = nullptr;
    Message*             prev         = nullptr;
    int                  fd           = -1;
    uint16_t             message_type = 0;
    size_t               bytes_sent   = 0;
    bool                 submitted    = false;
    std::vector<uint8_t> bytes;
};

} // namespace

struct ClientAsyncTcpSender {
    std::mutex mutex;
    io_uring   ring{};
    WD_UP_OWNER
    bool          ring_ready        = false;
    uint64_t      secure_generation = 0, secure_accepted = 0;
    wd_socket_pin socket_pin = WD_SOCKET_PIN_INITIALIZER;

    Message* head = nullptr;
    Message* tail = nullptr;

    uint64_t inflight              = 0;
    uint64_t inflight_max          = 0;
    uint64_t inflight_interval_max = 0;
    uint64_t pending_bytes         = 0;
    uint64_t max_pending_bytes     = WD_CLIENT_ASYNC_TCP_DEFAULT_PENDING_BYTES;
    uint64_t queued                = 0;
    uint64_t completed             = 0;
    uint64_t failed                = 0;
    uint64_t overflows             = 0;
    uint64_t partial_resubmits     = 0;
    uint64_t coalesced             = 0;
    bool     submit_retry_pending  = false;
    bool     syscall_fallback      = false;
    bool     fatal                 = false;
};

namespace {

void pending_add(ClientAsyncTcpSender* sender, Message* msg) {
    msg->next = nullptr;
    msg->prev = sender->tail;
    if (sender->tail)
    {
        sender->tail->next = msg;
    }
    else
    {
        sender->head = msg;
    }
    sender->tail = msg;
    sender->pending_bytes += msg->bytes.size();
}

void pending_remove(ClientAsyncTcpSender* sender, Message* msg) {
    if (msg->prev)
    {
        msg->prev->next = msg->next;
    }
    else
    {
        sender->head = msg->next;
    }

    if (msg->next)
    {
        msg->next->prev = msg->prev;
    }
    else
    {
        sender->tail = msg->prev;
    }

    if (sender->pending_bytes >= msg->bytes.size())
    {
        sender->pending_bytes -= msg->bytes.size();
    }
    else
    {
        sender->pending_bytes = 0;
    }

    msg->next = nullptr;
    msg->prev = nullptr;
}

int syscall_send_once_locked(ClientAsyncTcpSender* sender, Message* msg) {
    if (!sender || !msg || sender->socket_pin.io_fd < 0 || msg->bytes_sent >= msg->bytes.size())
    {
        return -EINVAL;
    }
    const iovec            iov       = {msg->bytes.data() + msg->bytes_sent, msg->bytes.size() - msg->bytes_sent};
    const wd_tcp_transport transport = wd_tcp_transport_socket(sender->socket_pin.io_fd);
    const ssize_t          result    = wd_tcp_transport_writev_some(&transport, &iov, 1);
    if (result < 0)
    {
        return static_cast<int>(result);
    }
    if (result > std::numeric_limits<int>::max())
    {
        return -EOVERFLOW;
    }
    return static_cast<int>(result);
}

bool progress_syscall_fallback_locked(ClientAsyncTcpSender* sender) {
    if (!sender || !sender->syscall_fallback || sender->inflight != 0)
    {
        return true;
    }

    for (uint32_t i = 0; sender->head && i < 16; ++i)
    {
        Message*  msg    = sender->head;
        const int result = syscall_send_once_locked(sender, msg);
        if (result == -EINTR || result == -EAGAIN)
        {
            return true;
        }

        const wd_async_tcp_send_progress progress = wd_async_tcp_advance(msg->bytes.size(), &msg->bytes_sent, result);
        if (progress == WD_ASYNC_TCP_SEND_FAILED)
        {
            sender->failed++;
            sender->fatal = true;
            (void)wd_socket_pin_shutdown(&sender->socket_pin);
            pending_remove(sender, msg);
            delete msg;
            return false;
        }
        if (progress == WD_ASYNC_TCP_SEND_COMPLETE)
        {
            sender->completed++;
            pending_remove(sender, msg);
            delete msg;
            continue;
        }

        sender->partial_resubmits++;
        return true;
    }
    return true;
}

bool is_pointer_motion_message(const Message* msg) {
    if (!msg || msg->message_type != WD_MSG_POINTER_EVENT || msg->bytes.size() < WD_TCP_HEADER_WIRE_SIZE)
    {
        return false;
    }

    const uint8_t* payload      = msg->bytes.data() + WD_TCP_HEADER_WIRE_SIZE;
    const uint32_t payload_size = static_cast<uint32_t>(msg->bytes.size() - WD_TCP_HEADER_WIRE_SIZE);
    if (!wd_protocol_payload_validate(WD_MSG_POINTER_EVENT, payload, payload_size))
    {
        return false;
    }

    wd_pointer_event_payload pointer{};
    std::memcpy(&pointer, payload, sizeof(pointer));
    return pointer.event_type == WD_POINTER_EVENT_MOTION;
}

uint64_t replaceable_tail_pointer_motion_bytes_locked(const ClientAsyncTcpSender* sender, int fd) {
    if (!sender || (fd < 0 && !sender->secure_generation))
    {
        return 0;
    }

    uint64_t bytes = 0;
    for (const Message* msg = sender->tail; msg; msg = msg->prev)
    {
        if (msg->fd != fd || !is_pointer_motion_message(msg) || !wd_async_tcp_message_is_replaceable(msg->submitted, msg->bytes_sent))
        {
            break;
        }
        bytes += msg->bytes.size();
    }
    return bytes;
}

uint64_t drop_replaceable_tail_pointer_motion_locked(ClientAsyncTcpSender* sender, int fd) {
    if (!sender || (fd < 0 && !sender->secure_generation))
    {
        return 0;
    }

    uint64_t dropped = 0;
    while (sender->tail)
    {
        Message* msg = sender->tail;
        if (msg->fd != fd || !is_pointer_motion_message(msg) || !wd_async_tcp_message_is_replaceable(msg->submitted, msg->bytes_sent))
        {
            break;
        }
        pending_remove(sender, msg);
        delete msg;
        dropped++;
    }
    return dropped;
}

bool is_selection_state_type(uint16_t message_type) {
    return message_type == WD_MSG_CLIPBOARD_SET || message_type == WD_MSG_PRIMARY_SET;
}

uint64_t replaceable_selection_state_bytes_locked(const ClientAsyncTcpSender* sender, int fd, uint16_t message_type) {
    if (!sender || (fd < 0 && !sender->secure_generation) || !is_selection_state_type(message_type))
    {
        return 0;
    }

    uint64_t bytes = 0;
    for (const Message* msg = sender->tail; msg; msg = msg->prev)
    {
        if (msg->fd != fd || !is_selection_state_type(msg->message_type))
        {
            break;
        }
        if (msg->message_type == message_type && wd_async_tcp_message_is_replaceable(msg->submitted, msg->bytes_sent))
        {
            bytes += msg->bytes.size();
        }
    }
    return bytes;
}

uint64_t drop_replaceable_selection_state_locked(ClientAsyncTcpSender* sender, int fd, uint16_t message_type) {
    if (!sender || (fd < 0 && !sender->secure_generation) || !is_selection_state_type(message_type))
    {
        return 0;
    }

    uint64_t dropped = 0;
    for (Message* msg = sender->tail; msg;)
    {
        Message* previous = msg->prev;
        if (msg->fd != fd || !is_selection_state_type(msg->message_type))
        {
            break;
        }
        if (msg->message_type == message_type && wd_async_tcp_message_is_replaceable(msg->submitted, msg->bytes_sent))
        {
            pending_remove(sender, msg);
            delete msg;
            dropped++;
        }
        msg = previous;
    }
    return dropped;
}

bool bind_socket_locked(ClientAsyncTcpSender* sender, int fd) {
    if (!sender || fd < 0)
    {
        return false;
    }
    if (wd_socket_pin_matches(&sender->socket_pin, fd))
    {
        return true;
    }
    if (sender->head || sender->inflight != 0)
    {
        return false;
    }
    return wd_socket_pin_bind(&sender->socket_pin, fd);
}

Message* create_message(int fd, uint16_t message_type, const void* payload, uint32_t payload_size) {
    uint32_t wire_payload_size = 0;
    if (!wd_protocol_payload_wire_size(message_type, payload, payload_size, &wire_payload_size))
    {
        return nullptr;
    }

    auto* msg = new (std::nothrow) Message();
    if (!msg)
    {
        return nullptr;
    }

    const size_t total_size = WD_TCP_HEADER_WIRE_SIZE + static_cast<size_t>(wire_payload_size);
    msg->bytes.resize(total_size);

    msg->fd           = fd;
    msg->message_type = message_type;
    if (!wd_tcp_frame_header_encode(msg->bytes.data(), message_type, wire_payload_size))
    {
        delete msg;
        return nullptr;
    }
    if (wire_payload_size != 0)
    {
        std::memcpy(msg->bytes.data() + WD_TCP_HEADER_WIRE_SIZE, payload, wire_payload_size);
    }

    return msg;
}

wd_async_tcp_submit_progress flush_submit_locked(ClientAsyncTcpSender* sender, int* out_result = nullptr) {
    if (!sender || !sender->ring_ready)
    {
        return WD_ASYNC_TCP_SUBMIT_FAILED;
    }

    const int rc = WD_UP_SUBMIT(sender);
    if (out_result)
    {
        *out_result = rc;
    }
    const wd_async_tcp_submit_progress progress = wd_async_tcp_submit_result(rc);
    sender->submit_retry_pending                = progress == WD_ASYNC_TCP_SUBMIT_RETRY;
    return progress;
}

void retire_ring_locked(ClientAsyncTcpSender* sender) {
    if (!sender || !sender->ring_ready)
    {
        return;
    }
    WD_UP_EXIT(sender, "client_async_tcp");
    sender->ring_ready           = false;
    sender->submit_retry_pending = false;
}

bool submit_message_locked(ClientAsyncTcpSender* sender, Message* msg) {
    if (!sender || !sender->ring_ready || !msg || msg->submitted || msg->fd < 0 || msg->bytes_sent >= msg->bytes.size())
    {
        return false;
    }

    io_uring_sqe* sqe = WD_UP_GET(sender);
    if (!sqe)
    {
        WD_LOG_WARN("client io_uring TCP SQ unavailable for fd=%d message_type=%u; switching to nonblocking syscall fallback", msg->fd,
                    msg->message_type);
        retire_ring_locked(sender);
        sender->syscall_fallback = true;
        return true;
    }

    io_uring_prep_send(sqe, sender->socket_pin.io_fd, msg->bytes.data() + msg->bytes_sent, msg->bytes.size() - msg->bytes_sent,
                       MSG_NOSIGNAL);
    io_uring_sqe_set_data(sqe, msg);
    WD_UP_PREPARED(sender, msg);

    msg->submitted = true;
    sender->inflight++;
    if (sender->inflight > sender->inflight_max)
    {
        sender->inflight_max = sender->inflight;
    }
    if (sender->inflight > sender->inflight_interval_max)
    {
        sender->inflight_interval_max = sender->inflight;
    }

    int                                submit_result   = 0;
    const wd_async_tcp_submit_progress submit_progress = flush_submit_locked(sender, &submit_result);
    if (submit_progress == WD_ASYNC_TCP_SUBMIT_FAILED)
    {
        /* io_uring_submit() failing is a local backend failure, not proof of
         * a broken peer. Retire the ring before reusing the retained message
         * through the nonblocking syscall fallback. */
        WD_LOG_WARN("client io_uring TCP submit failed: result=%d fd=%d message_type=%u; switching to nonblocking syscall fallback",
                    submit_result, msg->fd, msg->message_type);
        retire_ring_locked(sender);
        msg->submitted = false;
        if (sender->inflight > 0)
        {
            sender->inflight--;
        }
        sender->syscall_fallback = true;
        return true;
    }

    return true;
}

bool try_start_head_locked(ClientAsyncTcpSender* sender) {
    if (!sender || sender->secure_generation || sender->inflight != 0 || !sender->head)
    {
        return true;
    }

    if (sender->syscall_fallback)
    {
        return progress_syscall_fallback_locked(sender);
    }

    if (!submit_message_locked(sender, sender->head))
    {
        Message* failed = sender->head;
        sender->failed++;
        sender->fatal = true;
        (void)wd_socket_pin_shutdown(&sender->socket_pin);
        pending_remove(sender, failed);
        delete failed;
        return false;
    }

    return true;
}

void reap_locked(ClientAsyncTcpSender* sender) {
    if (!sender)
    {
        return;
    }

    if (sender->syscall_fallback && sender->inflight == 0)
    {
        (void)progress_syscall_fallback_locked(sender);
        return;
    }

    if (!sender->ring_ready)
    {
        return;
    }

    if (sender->submit_retry_pending)
    {
        int                                submit_result   = 0;
        const wd_async_tcp_submit_progress submit_progress = flush_submit_locked(sender, &submit_result);
        if (submit_progress == WD_ASYNC_TCP_SUBMIT_RETRY)
        {
            return;
        }
        if (submit_progress == WD_ASYNC_TCP_SUBMIT_FAILED)
        {
            Message* pending = sender->head;
            WD_LOG_WARN("client io_uring TCP resubmit failed: result=%d fd=%d message_type=%u; switching to nonblocking syscall fallback",
                        submit_result, pending ? pending->fd : -1, pending ? pending->message_type : 0);
            retire_ring_locked(sender);
            if (pending)
            {
                pending->submitted = false;
            }
            sender->inflight         = 0;
            sender->syscall_fallback = true;
            (void)progress_syscall_fallback_locked(sender);
            return;
        }
    }

    io_uring_cqe* cqe = nullptr;
    while (WD_UP_PEEK(sender, &cqe) == 0 && cqe)
    {
        void* data = io_uring_cqe_get_data(cqe);
        if (data == CANCEL_CQE)
        {
            WD_UP_CANCEL_COMPLETE(sender, cqe);
            WD_UP_SEEN(sender, cqe);
            cqe = nullptr;
            continue;
        }

        auto* msg = static_cast<Message*>(data);
        WD_UP_COMPLETE(sender, msg, cqe);
        if (msg && msg->submitted)
        {
            msg->submitted = false;
            if (sender->inflight > 0)
            {
                sender->inflight--;
            }
        }

        if (msg && wd_async_tcp_cqe_should_try_syscall(cqe->res))
        {
            if (!sender->syscall_fallback)
            {
                WD_LOG_WARN("client io_uring TCP send result=%d for fd=%d message_type=%u; validating with nonblocking syscall fallback",
                            cqe->res, msg->fd, msg->message_type);
            }
            sender->syscall_fallback = true;
            WD_UP_SEEN(sender, cqe);
            cqe = nullptr;
            (void)progress_syscall_fallback_locked(sender);
            continue;
        }

        if (!msg)
        {
            sender->failed++;
        }
        else if (wd_async_tcp_advance(msg->bytes.size(), &msg->bytes_sent, cqe->res) == WD_ASYNC_TCP_SEND_FAILED)
        {
            sender->failed++;
            sender->fatal = true;
            (void)wd_socket_pin_shutdown(&sender->socket_pin);
            pending_remove(sender, msg);
            delete msg;
            try_start_head_locked(sender);
        }
        else
        {
            if (msg->bytes_sent == msg->bytes.size())
            {
                sender->completed++;
                pending_remove(sender, msg);
                delete msg;
                try_start_head_locked(sender);
            }
            else
            {
                if (cqe->res > 0)
                {
                    sender->partial_resubmits++;
                    WD_UP_PARTIAL(sender);
                }
                if (!submit_message_locked(sender, msg))
                {
                    sender->failed++;
                    sender->fatal = true;
                    (void)wd_socket_pin_shutdown(&sender->socket_pin);
                    pending_remove(sender, msg);
                    delete msg;
                    try_start_head_locked(sender);
                }
            }
        }

        /* submit_message may retire the ring while handling this CQE.
         * queue_exit consumes the CQ state, so never touch the retired ring. */
        if (!sender->ring_ready)
        {
            cqe = nullptr;
            break;
        }
        WD_UP_SEEN(sender, cqe);
        cqe = nullptr;
    }
}

void fail_unsubmitted_locked(ClientAsyncTcpSender* sender) {
    Message* msg = sender ? sender->head : nullptr;
    while (msg)
    {
        Message* next = msg->next;
        if (!msg->submitted)
        {
            sender->failed++;
            pending_remove(sender, msg);
            delete msg;
        }
        msg = next;
    }
}

bool has_submitted_locked(const ClientAsyncTcpSender* sender) {
    for (const Message* msg = sender ? sender->head : nullptr; msg; msg = msg->next)
    {
        if (msg->submitted)
        {
            return true;
        }
    }
    return false;
}

void shutdown_pending_fds_locked(ClientAsyncTcpSender* sender) {
    if (sender && sender->head)
    {
        (void)wd_socket_pin_shutdown(&sender->socket_pin);
    }
}

void request_cancels_locked(ClientAsyncTcpSender* sender) {
    if (!sender || !sender->ring_ready)
    {
        return;
    }

    for (Message* msg = sender->head; msg; msg = msg->next)
    {
        if (!msg->submitted)
        {
            continue;
        }
        io_uring_sqe* sqe = WD_UP_GET(sender);
        if (!sqe)
        {
            break;
        }
        io_uring_prep_cancel(sqe, msg, 0);
        io_uring_sqe_set_data(sqe, CANCEL_CQE);
        WD_UP_CANCEL(sender);
    }
    (void)WD_UP_SUBMIT(sender);
}

bool drain_locked(ClientAsyncTcpSender* sender) {
    if (!sender)
    {
        return true;
    }

    if (!sender->head)
    {
        return true;
    }

    /* A syscall-fallback message can be unsubmitted after a short send.
     * Abandon the stream before freeing any such remainder. */
    shutdown_pending_fds_locked(sender);
    if (sender->ring_ready)
    {
        request_cancels_locked(sender);
    }

    const uint32_t drain_limit = WD_CLIENT_ASYNC_TCP_DRAIN_LIMIT;
    for (uint32_t i = 0; sender->head && i < drain_limit; ++i)
    {
        reap_locked(sender);
        fail_unsubmitted_locked(sender);
        if (!sender->ring_ready || !has_submitted_locked(sender))
        {
            break;
        }
        request_cancels_locked(sender);
        usleep(WD_CLIENT_ASYNC_TCP_DRAIN_SLEEP_US);
    }

    return sender->head == nullptr;
}

void fail_all_after_ring_exit_locked(ClientAsyncTcpSender* sender) {
    if (!sender || sender->ring_ready)
    {
        return;
    }

    Message* msg = sender->head;
    while (msg)
    {
        Message* next = msg->next;
        sender->failed++;
        msg->submitted = false;
        pending_remove(sender, msg);
        delete msg;
        msg = next;
    }
    sender->inflight = 0;
}

ClientAsyncTcpSenderStats snapshot_stats_locked(const ClientAsyncTcpSender* sender) {
    ClientAsyncTcpSenderStats stats{};
    if (!sender)
    {
        return stats;
    }
    stats.queued            = sender->queued;
    stats.completed         = sender->completed;
    stats.failed            = sender->failed;
    stats.overflows         = sender->overflows;
    stats.partial_resubmits = sender->partial_resubmits;
    stats.coalesced         = sender->coalesced;
    stats.inflight_max      = sender->inflight_max;
    stats.inflight          = sender->inflight;
    stats.pending_bytes     = sender->pending_bytes;
    stats.secure_accepted   = sender->secure_accepted;
    stats.fatal             = sender->fatal;
    return stats;
}

} // namespace

ClientAsyncTcpSender* client_async_tcp_sender_create(uint32_t entries, uint64_t max_pending_bytes) {
    if (entries < WD_ASYNC_MIN_RING_ENTRIES)
    {
        entries = WD_ASYNC_MIN_RING_ENTRIES;
    }

    auto* sender = new (std::nothrow) ClientAsyncTcpSender();
    if (!sender)
    {
        return nullptr;
    }

    const int rc = io_uring_queue_init(entries, &sender->ring, 0);
    if (rc < 0)
    {
        delete sender;
        return nullptr;
    }
    if (!wd_io_uring_require_operations(&sender->ring, WD_IO_URING_OPERATION_SEND | WD_IO_URING_OPERATION_ASYNC_CANCEL,
                                        "client TCP sender"))
    {
        WD_UP_EXIT(sender, "client_async_tcp");
        delete sender;
        return nullptr;
    }

    sender->ring_ready        = true;
    sender->max_pending_bytes = max_pending_bytes != 0 ? max_pending_bytes : WD_CLIENT_ASYNC_TCP_DEFAULT_PENDING_BYTES;
    return sender;
}

ClientAsyncTcpSenderStats client_async_tcp_sender_destroy(ClientAsyncTcpSender* sender) {
    ClientAsyncTcpSenderStats final_stats{};
    if (!sender)
    {
        return final_stats;
    }

    {
        std::lock_guard<std::mutex> lock(sender->mutex);
        if (!sender->secure_generation && !drain_locked(sender))
        {
            WD_LOG_WARN("client async TCP sender destroy timed out; forcing io_uring teardown");
        }
        fail_unsubmitted_locked(sender);
        if (sender->ring_ready)
        {
            /* queue_exit synchronizes cancellation before message buffers are
             * released, matching the server sender ownership rule. */
            WD_UP_EXIT(sender, "client_async_tcp");
            sender->ring_ready = false;
        }
        fail_all_after_ring_exit_locked(sender);
        final_stats = snapshot_stats_locked(sender);
        wd_socket_pin_reset(&sender->socket_pin);
    }

    delete sender;
    return final_stats;
}

void client_async_tcp_sender_reap(ClientAsyncTcpSender* sender) {
    if (!sender)
    {
        return;
    }
    std::lock_guard<std::mutex> lock(sender->mutex);
    reap_locked(sender);
    try_start_head_locked(sender);
}

ClientAsyncTcpSendResult client_async_tcp_try_send_message(ClientAsyncTcpSender* sender, int fd, uint16_t message_type, const void* payload,
                                                           uint32_t payload_size) {
    if (!sender || (sender->secure_generation ? fd != -1 : fd < 0))
    {
        return ClientAsyncTcpSendResult::Failed;
    }

    std::lock_guard<std::mutex> lock(sender->mutex);
    reap_locked(sender);
    if (sender->fatal)
    {
        return ClientAsyncTcpSendResult::Failed;
    }

    if (!sender->secure_generation && !bind_socket_locked(sender, fd))
    {
        sender->failed++;
        return ClientAsyncTcpSendResult::Failed;
    }

    uint32_t wire_payload_size = 0;
    if (!wd_protocol_payload_wire_size(message_type, payload, payload_size, &wire_payload_size))
    {
        sender->failed++;
        return ClientAsyncTcpSendResult::Failed;
    }

    const uint64_t total_size               = static_cast<uint64_t>(WD_TCP_HEADER_WIRE_SIZE) + static_cast<uint64_t>(wire_payload_size);
    const bool     coalesce_pointer_motion  = message_type == WD_MSG_POINTER_EVENT && payload_size == sizeof(wd_pointer_event_payload) &&
                                              payload &&
                                              static_cast<const wd_pointer_event_payload*>(payload)->event_type == WD_POINTER_EVENT_MOTION;
    const bool     coalesce_selection_state = is_selection_state_type(message_type);
    uint64_t       replaceable_bytes        = 0;
    if (coalesce_pointer_motion)
    {
        replaceable_bytes = replaceable_tail_pointer_motion_bytes_locked(sender, fd);
    }
    else if (coalesce_selection_state)
    {
        replaceable_bytes = replaceable_selection_state_bytes_locked(sender, fd, message_type);
    }

    if (!wd_async_tcp_can_enqueue_after_replacing(sender->pending_bytes, replaceable_bytes, total_size, sender->max_pending_bytes))
    {
        sender->overflows++;
        return ClientAsyncTcpSendResult::Backpressure;
    }

    Message* msg = create_message(fd, message_type, payload, payload_size);
    if (!msg)
    {
        sender->failed++;
        return ClientAsyncTcpSendResult::Failed;
    }

    if (coalesce_pointer_motion)
    {
        sender->coalesced += drop_replaceable_tail_pointer_motion_locked(sender, fd);
    }
    else if (coalesce_selection_state)
    {
        sender->coalesced += drop_replaceable_selection_state_locked(sender, fd, message_type);
    }

    pending_add(sender, msg);
    if (!try_start_head_locked(sender) || sender->fatal)
    {
        return ClientAsyncTcpSendResult::Failed;
    }

    sender->queued++;
    return ClientAsyncTcpSendResult::Queued;
}

bool client_async_tcp_send_message(ClientAsyncTcpSender* sender, int fd, uint16_t message_type, const void* payload,
                                   uint32_t payload_size) {
    return client_async_tcp_try_send_message(sender, fd, message_type, payload, payload_size) == ClientAsyncTcpSendResult::Queued;
}

uint64_t client_async_tcp_sender_take_inflight_max(ClientAsyncTcpSender* sender) {
    if (!sender)
    {
        return 0;
    }
    std::lock_guard<std::mutex> lock(sender->mutex);
    reap_locked(sender);
    const uint64_t value          = sender->inflight_interval_max;
    sender->inflight_interval_max = sender->inflight;
    return value;
}

ClientAsyncTcpSenderStats client_async_tcp_sender_stats(ClientAsyncTcpSender* sender) {
    if (!sender)
    {
        return {};
    }

    std::lock_guard<std::mutex> lock(sender->mutex);
    reap_locked(sender);
    return snapshot_stats_locked(sender);
}

bool client_async_tcp_sender_ring_active(ClientAsyncTcpSender* sender) {
    if (!sender)
        return false;
    std::lock_guard<std::mutex> lock(sender->mutex);
    return sender->ring_ready && !sender->syscall_fallback && !sender->fatal;
}

void client_async_tcp_sender_perf_snapshot(ClientAsyncTcpSender* owner, bool begin) {
#if WD_URING_PERF_ENABLED
    if (owner)
    {
        std::lock_guard<std::mutex> lock(owner->mutex);
        auto                        snapshot = owner->perf;
        wd_uring_perf_report(&snapshot, begin ? "client_tcp_begin" : "client_tcp_end");
    }
#else
    (void)owner;
    (void)begin;
#endif
}

ClientAsyncTcpSender* client_async_tcp_sender_create_secure(uint64_t generation, uint64_t max_pending_bytes) {
    if (!generation)
        return nullptr;
    auto* s = new (std::nothrow) ClientAsyncTcpSender();
    if (!s)
        return nullptr;
    s->secure_generation = generation;
    s->max_pending_bytes = max_pending_bytes ? max_pending_bytes : WD_CLIENT_ASYNC_TCP_DEFAULT_PENDING_BYTES;
    return s;
}
int client_async_tcp_sender_drain_secure(ClientAsyncTcpSender* s, uint64_t generation, wd_tcp_queue_sink_fn sink, void* context,
                                         uint64_t now) {
    if (!s || !sink || !generation || s->secure_generation != generation)
        return -ESTALE;
    std::lock_guard<std::mutex> lock(s->mutex);
    if (s->fatal)
        return -EPIPE;
    Message* msg = s->head;
    if (!msg)
        return 0;
    wd_buffer* frame = wd_buffer_alloc(msg->bytes.size());
    if (!frame)
        return -ENOMEM;
    std::memcpy(wd_buffer_data(frame), msg->bytes.data(), msg->bytes.size());
    int rc = sink(context, generation, frame, now);
    wd_buffer_release(frame);
    if (rc == -EAGAIN)
        return 0;
    if (rc)
    {
        s->fatal = true;
        return rc < 0 ? rc : -EPROTO;
    }
    pending_remove(s, msg);
    delete msg;
    ++s->secure_accepted;
    return 1;
}

} // namespace waydisplay
