#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "waydisplay/wd_endpoint.h"
#include "wd_async_udp.h"
#include <netinet/udp.h>

#include "waydisplay/wd_branch.h"
#include "waydisplay/wd_config.h"
#include "waydisplay/wd_io_uring.h"
#include "waydisplay/wd_io_uring_policy.h"
#include "waydisplay/wd_log.h"
#include "waydisplay/wd_protocol.h"
#include "waydisplay/wd_uring_perf.h"
#include "wd_async_udp_accounting.h"

#include <errno.h>
#include <liburing.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#ifndef WD_ASYNC_UDP_DRAIN_LIMIT
#define WD_ASYNC_UDP_DRAIN_LIMIT WD_ASYNC_SENDER_DRAIN_LIMIT
#endif
#ifndef WD_ASYNC_UDP_DRAIN_SLEEP_US
#define WD_ASYNC_UDP_DRAIN_SLEEP_US WD_ASYNC_SENDER_DRAIN_SLEEP_US
#endif
#define WD_ASYNC_UDP_PENDING_MULTIPLIER  WD_SERVER_ASYNC_UDP_PENDING_MULTIPLIER
#define WD_ASYNC_UDP_PENDING_MIN_PACKETS WD_SERVER_ASYNC_UDP_PENDING_MIN_PACKETS
#define WD_ASYNC_UDP_PENDING_MAX_PACKETS WD_SERVER_ASYNC_UDP_PENDING_MAX_PACKETS

struct wd_async_udp_packet {
    WD_UP_REQUEST
    struct wd_async_udp_packet* next;
    struct wd_async_udp_packet* prev;
    struct wd_async_udp_packet* free_next;
    struct wd_endpoint          addr;
    struct iovec                iov[2];
    struct msghdr               msg;
    int                         fd;
    size_t                      packet_size;
    struct wd_buffer*           payload_owner;
    uint8_t                     header[WD_UDP_TILE_HEADER_MAX_SIZE];
    int                         syscall_result; /* 0 pending, 1 sent, -1 failed */
    bool                        prepared;
    bool                        submitted;
    wd_async_udp_completion_fn  completion;
    void*                       completion_data;
    uint8_t*                    generated_payload;
    size_t                      generated_capacity;
};

struct wd_async_udp_sender {
    struct io_uring ring;
    WD_UP_OWNER
    bool ring_ready;
    bool syscall_fallback;
    bool gso, gso_reported;

    struct wd_async_udp_packet* pending_head;
    struct wd_async_udp_packet* pending_tail;
    /* Sent packets remain owned until reap. Flush resumes at the first unsent datagram. */
    struct wd_async_udp_packet* first_unsent;
    struct wd_async_udp_packet* free_packets;
    uint32_t                    free_packet_count;
    uint32_t                    free_packet_limit;
    uint64_t                    pending_packets;
    uint64_t                    pending_bytes;
    uint64_t                    max_pending_packets;
    uint64_t                    max_pending_bytes;

    struct wd_async_udp_accounting accounting;
    uint64_t                       inflight_max;
    uint64_t                       inflight_interval_max;
    uint64_t                       local_failures;
    uint64_t                       sqe_exhaustions;
    uint64_t                       submit_calls;
    uint64_t                       partial_submits;
    uint64_t                       saturation_count;
    uint64_t                       syscall_completed;
    uint64_t                       syscall_failed;
};

static bool wd_async_udp_progress_syscall_fallback(struct wd_async_udp_sender* sender, bool reap, uint32_t limit);

static bool wd_async_udp_sender_available(const struct wd_async_udp_sender* sender) {
    return sender && (sender->ring_ready || sender->syscall_fallback);
}

static void wd_async_udp_pending_add(struct wd_async_udp_sender* sender, struct wd_async_udp_packet* packet) {
    packet->next = NULL;
    packet->prev = sender->pending_tail;
    if (sender->pending_tail)
    {
        sender->pending_tail->next = packet;
    }
    else
    {
        sender->pending_head = packet;
    }
    sender->pending_tail = packet;
}

static void wd_async_udp_pending_remove(struct wd_async_udp_sender* sender, struct wd_async_udp_packet* packet) {
    if (packet->prev)
    {
        packet->prev->next = packet->next;
    }
    else
    {
        sender->pending_head = packet->next;
    }

    if (packet->next)
    {
        packet->next->prev = packet->prev;
    }
    else
    {
        sender->pending_tail = packet->prev;
    }

    packet->next = NULL;
    packet->prev = NULL;
    if (sender->pending_packets > 0)
    {
        sender->pending_packets--;
    }
    if (sender->pending_bytes >= packet->packet_size)
    {
        sender->pending_bytes -= packet->packet_size;
    }
    else
    {
        sender->pending_bytes = 0;
    }
}

static void wd_async_udp_packet_free(struct wd_async_udp_packet* packet) {
    free(packet->generated_payload);
    free(packet);
}

static struct wd_async_udp_packet* wd_async_udp_packet_acquire(struct wd_async_udp_sender* sender) {
    struct wd_async_udp_packet* packet = sender->free_packets;
    if (WD_LIKELY(packet))
    {
        sender->free_packets = packet->free_next;
        packet->free_next    = NULL;
        if (sender->free_packet_count > 0)
        {
            sender->free_packet_count--;
        }
        memset(packet, 0, offsetof(struct wd_async_udp_packet, generated_payload));
        return packet;
    }
    return calloc(1, sizeof(*packet));
}

static void wd_async_udp_packet_release(struct wd_async_udp_sender* sender, struct wd_async_udp_packet* packet) {
    if (!packet)
    {
        return;
    }

    wd_buffer_release(packet->payload_owner);
    packet->payload_owner = NULL;
    packet->next          = NULL;
    packet->prev          = NULL;
    packet->prepared      = false;
    packet->submitted     = false;
    if (sender && sender->free_packet_count < sender->free_packet_limit)
    {
        packet->free_next    = sender->free_packets;
        sender->free_packets = packet;
        sender->free_packet_count++;
    }
    else
    {
        wd_async_udp_packet_free(packet);
    }
}

bool wd_async_udp_sender_create(struct wd_async_udp_sender** out_sender, uint32_t entries) {
    if (!out_sender)
    {
        return false;
    }

    *out_sender = NULL;

    if (entries < WD_ASYNC_MIN_RING_ENTRIES)
    {
        entries = WD_ASYNC_MIN_RING_ENTRIES;
    }

    struct wd_async_udp_sender* sender = calloc(1, sizeof(*sender));
    if (!sender)
    {
        return false;
    }

#ifdef UDP_SEGMENT
    const char* gso = getenv("WAYDISPLAY_UDP_GSO");
    sender->gso     = gso && strcmp(gso, "1") == 0;
#endif
    sender->ring_ready = !sender->gso && wd_io_uring_try_init(&sender->ring, entries, WD_IO_URING_OPERATION_SENDMSG, "server UDP sender");
    sender->syscall_fallback = !sender->ring_ready;
    sender->free_packet_limit    = entries;
    uint64_t max_pending_packets = (uint64_t)entries * WD_ASYNC_UDP_PENDING_MULTIPLIER;
    if (max_pending_packets < WD_ASYNC_UDP_PENDING_MIN_PACKETS)
    {
        max_pending_packets = WD_ASYNC_UDP_PENDING_MIN_PACKETS;
    }
    if (max_pending_packets > WD_ASYNC_UDP_PENDING_MAX_PACKETS)
    {
        max_pending_packets = WD_ASYNC_UDP_PENDING_MAX_PACKETS;
    }
    sender->max_pending_packets = max_pending_packets;
    sender->max_pending_bytes   = max_pending_packets * (uint64_t)(WD_UDP_TILE_HEADER_MAX_SIZE + WD_UDP_TILE_PAYLOAD_MAX);
    *out_sender                 = sender;
    return true;
}

void wd_async_udp_sender_reap(struct wd_async_udp_sender* sender) {
    wd_async_udp_sender_reap_up_to(sender, UINT32_MAX);
}

void wd_async_udp_sender_reap_up_to(struct wd_async_udp_sender* sender, uint32_t max_completions) {
    if (!sender)
    {
        return;
    }

    if (sender->syscall_fallback)
    {
        (void)wd_async_udp_progress_syscall_fallback(sender, true, max_completions);
        return;
    }

    if (!sender->ring_ready)
    {
        return;
    }

    /* A partial or temporarily failed submit must not require another tile to
     * arrive before the remaining SQEs are retried. */
    if (sender->accounting.prepared != 0)
    {
        (void)wd_async_udp_sender_flush(sender);
        if (!sender->ring_ready || sender->syscall_fallback)
        {
            return;
        }
    }

    while (max_completions)
    {
        struct io_uring_cqe* batch[64];
        unsigned             n = WD_UP_BATCH(sender, batch, max_completions < 64 ? max_completions : 64);
        if (!n)
            break;
        for (unsigned i = 0; i < n; ++i)
        {
            struct io_uring_cqe*        cqe    = batch[i];
            struct wd_async_udp_packet* packet = io_uring_cqe_get_data(cqe);
            WD_UP_COMPLETE(sender, packet, cqe);
            const bool success = packet && cqe->res == (int)packet->packet_size;
            (void)wd_async_udp_accounting_complete(&sender->accounting, success);
            if (packet)
            {
                if (packet->completion)
                {
                    packet->completion(packet->completion_data, success);
                }
                packet->submitted = false;
                wd_async_udp_pending_remove(sender, packet);
                wd_async_udp_packet_release(sender, packet);
            }
        }
        WD_UP_ADVANCE(sender, n);
        max_completions -= n;
    }
}

static uint32_t wd_async_udp_mark_submitted(struct wd_async_udp_sender* sender, uint32_t submitted_count) {
    uint32_t marked = 0;
    for (struct wd_async_udp_packet* packet = sender ? sender->pending_head : NULL; packet && marked < submitted_count;
         packet                             = packet->next)
    {
        if (packet->prepared && !packet->submitted)
        {
            packet->prepared  = false;
            packet->submitted = true;
            marked++;
        }
    }
    if (sender && sender->accounting.submitted > sender->inflight_max)
    {
        sender->inflight_max = sender->accounting.submitted;
    }
    if (sender && sender->accounting.submitted > sender->inflight_interval_max)
    {
        sender->inflight_interval_max = sender->accounting.submitted;
    }
    return marked;
}

static void wd_async_udp_fail_submitted_after_ring_exit(struct wd_async_udp_sender* sender) {
    if (!sender || sender->ring_ready)
    {
        return;
    }

    struct wd_async_udp_packet* packet = sender->pending_head;
    while (packet)
    {
        struct wd_async_udp_packet* next = packet->next;
        if (packet->submitted)
        {
            (void)wd_async_udp_accounting_complete(&sender->accounting, false);
            packet->submitted = false;
            if (packet->completion)
            {
                packet->completion(packet->completion_data, false);
            }
            wd_async_udp_pending_remove(sender, packet);
            wd_async_udp_packet_release(sender, packet);
        }
        else
        {
            packet->prepared = false;
        }
        packet = next;
    }
    (void)wd_async_udp_accounting_cancel_prepared(&sender->accounting);
}

static void wd_async_udp_retire_ring_to_syscall_fallback(struct wd_async_udp_sender* sender) {
    if (!sender || sender->syscall_fallback)
    {
        return;
    }
    if (sender->ring_ready)
    {
        WD_UP_EXIT(sender, "wd_async_udp");
        sender->ring_ready = false;
    }
    wd_async_udp_fail_submitted_after_ring_exit(sender);
    sender->first_unsent     = sender->pending_head;
    sender->syscall_fallback = true;
}

/* Mark only the prefix accepted by the kernel. Completion callbacks and
 * payload releases stay in the ordered reap loop, including on short sends. */
static bool wd_async_udp_send_prefix(struct wd_async_udp_sender* sender, struct wd_async_udp_packet* packet, uint32_t limit) {
    const int flags = MSG_DONTWAIT | MSG_NOSIGNAL;
    if (limit > 1 && packet->next && packet->next->fd == packet->fd)
    {
        enum { burst = 16 };
        struct mmsghdr messages[burst];
        unsigned count = 0;
        for (struct wd_async_udp_packet* it = packet; it && count < limit && count < burst && it->fd == packet->fd; it = it->next)
        {
            messages[count++] = (struct mmsghdr){.msg_hdr = it->msg};
        }
#ifdef UDP_SEGMENT
        // The kernel splits at exact wire boundaries. Never pad a tile or
        // coalesce across a destination, even if addresses share the same fd.
        if (sender->gso && count > 1 && packet->packet_size <= UINT16_MAX)
        {
            struct iovec                vec[burst * 2];
            unsigned                    n = 0, used = 0;
            struct wd_async_udp_packet* it = packet;
            for (; n < count && it && it->packet_size == packet->packet_size && it->msg.msg_namelen == packet->msg.msg_namelen &&
                   memcmp(&it->addr, &packet->addr, packet->msg.msg_namelen) == 0 && (n + 1) * packet->packet_size <= 65507;
                 ++n, it = it->next)
            {
                for (size_t j = 0; j < it->msg.msg_iovlen; ++j)
                    vec[used++] = it->iov[j];
            }
            if (n >= 2)
            {
                union {
                    struct cmsghdr align;
                    unsigned char  data[CMSG_SPACE(sizeof(uint16_t))];
                } control              = {0};
                struct msghdr grouped  = packet->msg;
                grouped.msg_iov        = vec;
                grouped.msg_iovlen     = used;
                grouped.msg_control    = control.data;
                grouped.msg_controllen = sizeof(control.data);
                struct cmsghdr* c      = CMSG_FIRSTHDR(&grouped);
                c->cmsg_level          = IPPROTO_UDP;
                c->cmsg_type           = UDP_SEGMENT;
                c->cmsg_len            = CMSG_LEN(sizeof(uint16_t));
                uint16_t segment       = (uint16_t)packet->packet_size;
                memcpy(CMSG_DATA(c), &segment, sizeof(segment));
                const ssize_t bytes = sendmsg(packet->fd, &grouped, flags);
                if (bytes >= 0)
                {
                    const bool success = (size_t)bytes == n * packet->packet_size;
                    if (success && !sender->gso_reported)
                    {
                        WD_LOG_INFO("UDP GSO active: segments=%u", (unsigned)n);
                        sender->gso_reported = true;
                    }
                    for (unsigned j = 0; j < n; ++j, packet = packet->next)
                        packet->syscall_result = success ? 1 : -1;
                    sender->first_unsent = packet;
                    return true;
                }
                if (errno == EAGAIN || errno == EINTR)
                    return false;
                sender->gso = false;
                WD_LOG_INFO("UDP segmentation unavailable, using sendmmsg");
            }
        }
#endif
        const int sent = sendmmsg(packet->fd, messages, count, flags);
        if (WD_LIKELY(sent > 0))
        {
            for (int i = 0; i < sent; ++i)
            {
                packet->syscall_result = messages[i].msg_len == packet->packet_size ? 1 : -1;
                packet = packet->next;
            }
            sender->first_unsent = packet;
            return true;
        }
        if (sent < 0 && (errno == EINTR || errno == EAGAIN))
            return false;
        if (sent < 0 && errno != ENOSYS && errno != EPERM)
        {
            packet->syscall_result = -1;
            sender->first_unsent = packet->next;
            return true;
        }
    }
    const ssize_t sent = sendmsg(packet->fd, &packet->msg, flags);
    if (sent < 0 && (errno == EINTR || errno == EAGAIN))
        return false;
    sender->first_unsent = packet->next;
    packet->syscall_result = sent >= 0 && (size_t)sent == packet->packet_size ? 1 : -1;
    return true;
}

static bool wd_async_udp_progress_syscall_fallback(struct wd_async_udp_sender* sender, bool reap, uint32_t limit) {
    if (!sender || !sender->syscall_fallback)
    {
        return true;
    }

    struct wd_async_udp_packet* packet = reap ? sender->pending_head : sender->first_unsent;
    for (uint32_t i = 0; packet && i < limit; ++i)
    {
        struct wd_async_udp_packet* next = packet->next;
        if (packet->syscall_result == 0 && !wd_async_udp_send_prefix(sender, packet, limit - i))
            return false;
        if (!reap)
        {
            packet = next;
            continue;
        }
        const bool success = packet->syscall_result > 0;
        if (WD_LIKELY(success))
        {
            sender->syscall_completed++;
        }
        else
        {
            sender->syscall_failed++;
        }
        if (packet->completion)
        {
            packet->completion(packet->completion_data, success);
        }
        wd_async_udp_pending_remove(sender, packet);
        wd_async_udp_packet_release(sender, packet);
        packet = next;
    }
    return true;
}

bool wd_async_udp_sender_flush(struct wd_async_udp_sender* sender) {
    if (!sender)
    {
        return false;
    }
    if (sender->syscall_fallback)
    {
        return wd_async_udp_progress_syscall_fallback(sender, false, UINT32_MAX);
    }
    if (!sender->ring_ready || sender->accounting.prepared == 0)
    {
        return true;
    }

    const uint32_t prepared_before = sender->accounting.prepared;
    sender->submit_calls++;
    const int                              rc              = WD_UP_SUBMIT(sender);
    const enum wd_io_uring_submit_progress submit_progress = wd_io_uring_submit_result(rc);
    const uint32_t                         submitted       = wd_async_udp_accounting_submit_result(&sender->accounting, rc);
    if (submit_progress == WD_IO_URING_SUBMIT_ACCEPTED && submitted < prepared_before)
    {
        sender->partial_submits++;
    }
    if (WD_UNLIKELY(submit_progress == WD_IO_URING_SUBMIT_FAILED))
    {
        WD_LOG_WARN("server io_uring UDP submit failed: result=%d; switching to nonblocking syscall fallback", rc);
        wd_async_udp_retire_ring_to_syscall_fallback(sender);
        return wd_async_udp_progress_syscall_fallback(sender, false, UINT32_MAX);
    }
    if (submitted != 0)
    {
        const uint32_t marked = wd_async_udp_mark_submitted(sender, submitted);
        if (WD_UNLIKELY(marked != submitted))
        {
            /* The accounting and packet list must move in lockstep. Treat a
             * mismatch as fatal to the sender rather than guessing ownership. */
            sender->local_failures++;
            return false;
        }
    }

    return sender->accounting.prepared == 0;
}

static enum wd_async_udp_send_status wd_async_udp_send_packet_internal(struct wd_async_udp_sender* sender, int fd,
                                                                       const struct wd_endpoint* addr, const void* header,
                                                                       uint32_t header_size, const void* payload, uint32_t payload_size,
                                                                       struct wd_buffer* payload_owner, wd_async_udp_fill_fn fill,
                                                                       void* fill_data, wd_async_udp_completion_fn completion,
                                                                       void* completion_data) {
    if (WD_UNLIKELY(!wd_async_udp_sender_available(sender) || fd < 0))
    {
        return WD_ASYNC_UDP_SEND_FAILED;
    }
    if (WD_UNLIKELY(!addr || header_size > WD_UDP_TILE_HEADER_MAX_SIZE || (header_size != 0 && !header) ||
                    (payload_size != 0 && !payload && !fill) ||
                    (header_size == 0 && ((!payload_owner && !fill) || payload_size == 0))))
    {
        sender->local_failures++;
        return WD_ASYNC_UDP_SEND_FAILED;
    }

    size_t packet_size = (size_t)header_size + (size_t)payload_size;
    if (WD_UNLIKELY(packet_size > UINT32_MAX))
    {
        sender->local_failures++;
        return WD_ASYNC_UDP_SEND_FAILED;
    }

    if (!wd_async_udp_pending_within_limits(sender->pending_packets, sender->pending_bytes, packet_size, sender->max_pending_packets,
                                            sender->max_pending_bytes))
    {
        wd_async_udp_sender_reap(sender);
        if (!wd_async_udp_pending_within_limits(sender->pending_packets, sender->pending_bytes, packet_size, sender->max_pending_packets,
                                                sender->max_pending_bytes))
        {
            sender->saturation_count++;
            return WD_ASYNC_UDP_SEND_SATURATED;
        }
    }

    struct wd_async_udp_packet* packet = wd_async_udp_packet_acquire(sender);
    if (WD_UNLIKELY(!packet))
    {
        sender->local_failures++;
        return WD_ASYNC_UDP_SEND_FAILED;
    }

    if (fill)
    {
        if (packet->generated_capacity < payload_size)
        {
            uint8_t* storage = realloc(packet->generated_payload, payload_size);
            if (WD_UNLIKELY(!storage))
            {
                sender->local_failures++;
                wd_async_udp_packet_release(sender, packet);
                return WD_ASYNC_UDP_SEND_FAILED;
            }
            packet->generated_payload  = storage;
            packet->generated_capacity = payload_size;
        }

        size_t                              bytes  = 0;
        const enum wd_async_udp_send_status status = fill(fill_data, packet->generated_payload, payload_size, &bytes);
        if (WD_UNLIKELY(status != WD_ASYNC_UDP_SEND_QUEUED || bytes == 0 || bytes > payload_size))
        {
            wd_async_udp_packet_release(sender, packet);
            if (status == WD_ASYNC_UDP_SEND_SATURATED)
                return status;
            sender->local_failures++;
            return WD_ASYNC_UDP_SEND_FAILED;
        }
        payload      = packet->generated_payload;
        payload_size = (uint32_t)bytes;
        packet_size  = bytes;
    }

    if (payload_owner)
    {
        packet->payload_owner = wd_buffer_retain(payload_owner);
        if (WD_UNLIKELY(!packet->payload_owner))
        {
            sender->local_failures++;
            wd_async_udp_packet_release(sender, packet);
            return WD_ASYNC_UDP_SEND_FAILED;
        }
    }

    packet->fd              = fd;
    packet->addr            = *addr;
    packet->completion      = completion;
    packet->completion_data = completion_data;
    packet->packet_size     = packet_size;
    size_t iov_count        = 0;
    if (header_size != 0)
    {
        memcpy(packet->header, header, header_size);
        packet->iov[iov_count++] = (struct iovec){.iov_base = packet->header, .iov_len = header_size};
    }
    if (payload_size != 0)
    {
        packet->iov[iov_count++] = (struct iovec){.iov_base = (void*)payload, .iov_len = payload_size};
    }

    packet->syscall_result = 0;
    packet->msg.msg_name    = &packet->addr;
    packet->msg.msg_namelen = wd_endpoint_len(&packet->addr);
    packet->msg.msg_iov     = packet->iov;
    packet->msg.msg_iovlen  = iov_count;

    struct io_uring_sqe* sqe = sender->ring_ready ? WD_UP_GET(sender) : NULL;
    if (sender->ring_ready && !sqe)
    {
        (void)wd_async_udp_sender_flush(sender);
        wd_async_udp_sender_reap(sender);
        if (sender->ring_ready)
        {
            sqe = WD_UP_GET(sender);
            if (!sqe)
            {
                sender->sqe_exhaustions++;
                wd_async_udp_packet_release(sender, packet);
                return WD_ASYNC_UDP_SEND_FAILED;
            }
        }
    }

    wd_async_udp_pending_add(sender, packet);
    sender->pending_packets++;
    sender->pending_bytes += packet_size;

    if (sender->ring_ready)
    {
        io_uring_prep_sendmsg(sqe, fd, &packet->msg, 0);
        io_uring_sqe_set_data(sqe, packet);
        WD_UP_PREPARED(sender, packet);
        packet->prepared = true;
        wd_async_udp_accounting_queue(&sender->accounting);
    }
    else if (sender->syscall_fallback)
    {
        if (!sender->first_unsent)
        {
            sender->first_unsent = packet;
        }
        sender->accounting.queued_total++;
    }
    else
    {
        wd_async_udp_pending_remove(sender, packet);
        wd_async_udp_packet_release(sender, packet);
        sender->local_failures++;
        return WD_ASYNC_UDP_SEND_FAILED;
    }

    return WD_ASYNC_UDP_SEND_QUEUED;
}

enum wd_async_udp_send_status wd_async_udp_send_packet(struct wd_async_udp_sender* sender, int fd, const struct wd_endpoint* addr,
                                                       const void* header, uint32_t header_size, const void* payload, uint32_t payload_size,
                                                       wd_async_udp_completion_fn completion, void* completion_data) {
    return wd_async_udp_send_packet_internal(sender, fd, addr, header, header_size, payload, payload_size, NULL, NULL, NULL, completion,
                                             completion_data);
}

enum wd_async_udp_send_status wd_async_udp_send_packet_owned(struct wd_async_udp_sender* sender, int fd, const struct wd_endpoint* addr,
                                                             const void* header, uint32_t header_size, struct wd_buffer* payload,
                                                             size_t payload_offset, uint32_t payload_size,
                                                             wd_async_udp_completion_fn completion, void* completion_data) {
    if (WD_UNLIKELY((payload_size != 0 && !payload) || (payload && !wd_buffer_range_valid(payload, payload_offset, payload_size))))
    {
        if (sender)
        {
            sender->local_failures++;
        }
        return WD_ASYNC_UDP_SEND_FAILED;
    }

    const void* bytes = payload_size != 0 ? wd_buffer_const_data(payload) + payload_offset : NULL;
    return wd_async_udp_send_packet_internal(sender, fd, addr, header, header_size, bytes, payload_size, payload, NULL, NULL, completion,
                                             completion_data);
}

enum wd_async_udp_send_status wd_async_udp_send_packet_generated(struct wd_async_udp_sender* sender, int fd, const struct wd_endpoint* addr,
                                                                 uint32_t capacity, wd_async_udp_fill_fn fill, void* fill_data,
                                                                 wd_async_udp_completion_fn completion, void* completion_data) {
    return wd_async_udp_send_packet_internal(sender, fd, addr, NULL, 0, NULL, capacity, NULL, fill, fill_data, completion, completion_data);
}

uint64_t wd_async_udp_sender_inflight(const struct wd_async_udp_sender* sender) {
    return sender ? sender->accounting.submitted : 0;
}

uint64_t wd_async_udp_sender_queued(const struct wd_async_udp_sender* sender) {
    return sender ? sender->accounting.queued_total : 0;
}

uint64_t wd_async_udp_sender_completed(const struct wd_async_udp_sender* sender) {
    return sender ? sender->accounting.completed_total + sender->syscall_completed : 0;
}

uint64_t wd_async_udp_sender_failed(const struct wd_async_udp_sender* sender) {
    return sender ? sender->accounting.failed_total + sender->accounting.submit_failures + sender->local_failures + sender->syscall_failed
                  : 0;
}

uint64_t wd_async_udp_sender_sqe_exhaustions(const struct wd_async_udp_sender* sender) {
    return sender ? sender->sqe_exhaustions : 0;
}

uint64_t wd_async_udp_sender_inflight_max(const struct wd_async_udp_sender* sender) {
    return sender ? sender->inflight_max : 0;
}

uint64_t wd_async_udp_sender_take_inflight_max(struct wd_async_udp_sender* sender) {
    if (!sender)
    {
        return 0;
    }
    const uint64_t value          = sender->inflight_interval_max;
    sender->inflight_interval_max = sender->accounting.submitted;
    return value;
}

uint64_t wd_async_udp_sender_pending_packets(const struct wd_async_udp_sender* sender) {
    return sender ? sender->pending_packets : 0;
}

uint64_t wd_async_udp_sender_pending_bytes(const struct wd_async_udp_sender* sender) {
    return sender ? sender->pending_bytes : 0;
}

uint64_t wd_async_udp_sender_saturation_count(const struct wd_async_udp_sender* sender) {
    return sender ? sender->saturation_count : 0;
}

static void wd_async_udp_sender_cancel_unsubmitted_after_ring_exit(struct wd_async_udp_sender* sender) {
    if (!sender || sender->ring_ready)
    {
        return;
    }

    (void)wd_async_udp_accounting_cancel_prepared(&sender->accounting);
    struct wd_async_udp_packet* packet = sender->pending_head;
    while (packet)
    {
        struct wd_async_udp_packet* next = packet->next;
        if (!packet->submitted)
        {
            if (packet->completion)
            {
                packet->completion(packet->completion_data, false);
            }
            wd_async_udp_pending_remove(sender, packet);
            wd_async_udp_packet_release(sender, packet);
        }
        packet = next;
    }
}

static bool wd_async_udp_sender_has_submitted(const struct wd_async_udp_sender* sender) {
    return sender && sender->accounting.submitted != 0;
}

bool wd_async_udp_sender_drain(struct wd_async_udp_sender* sender) {
    if (!sender)
    {
        return true;
    }

    if (sender->syscall_fallback)
    {
        const uint32_t drain_limit = WD_ASYNC_UDP_DRAIN_LIMIT;
        for (uint32_t i = 0; sender->pending_head && i < drain_limit; ++i)
        {
            (void)wd_async_udp_progress_syscall_fallback(sender, true, UINT32_MAX);
            if (sender->pending_head)
            {
                usleep(WD_ASYNC_UDP_DRAIN_SLEEP_US);
            }
        }
        return sender->pending_head == NULL;
    }
    if (!sender->ring_ready)
    {
        return true;
    }

    const uint32_t drain_limit = WD_ASYNC_UDP_DRAIN_LIMIT;
    for (uint32_t i = 0; sender->pending_head && i < drain_limit; ++i)
    {
        (void)wd_async_udp_sender_flush(sender);
        wd_async_udp_sender_reap(sender);
        if (!wd_async_udp_sender_has_submitted(sender) && sender->accounting.prepared == 0)
        {
            break;
        }
        usleep(WD_ASYNC_UDP_DRAIN_SLEEP_US);
    }

    if (!wd_async_udp_sender_has_submitted(sender) && sender->accounting.prepared != 0)
    {
        /* Unsubmitted SQEs still reference packet storage. Drop the ring first,
         * then fail callbacks and recycle buffers. */
        WD_UP_EXIT(sender, "wd_async_udp");
        sender->ring_ready = false;
        wd_async_udp_sender_cancel_unsubmitted_after_ring_exit(sender);
    }
    return sender->pending_head == NULL;
}

static void wd_async_udp_sender_fail_all_after_ring_exit(struct wd_async_udp_sender* sender) {
    if (!sender || sender->ring_ready)
    {
        return;
    }

    (void)wd_async_udp_accounting_cancel_prepared(&sender->accounting);
    struct wd_async_udp_packet* packet = sender->pending_head;
    while (packet)
    {
        struct wd_async_udp_packet* next = packet->next;
        if (packet->submitted)
        {
            (void)wd_async_udp_accounting_complete(&sender->accounting, false);
        }
        if (packet->completion)
        {
            packet->completion(packet->completion_data, false);
        }
        wd_async_udp_pending_remove(sender, packet);
        wd_async_udp_packet_release(sender, packet);
        packet = next;
    }

    sender->accounting.submitted = 0;
}

void wd_async_udp_sender_abort(struct wd_async_udp_sender* sender) {
    if (!sender)
    {
        return;
    }

    if (sender->ring_ready)
    {
        /* queue_exit cancels submitted sends before packet storage is released. */
        WD_UP_EXIT(sender, "wd_async_udp");
        sender->ring_ready = false;
    }

    wd_async_udp_sender_fail_all_after_ring_exit(sender);

    struct wd_async_udp_packet* packet = sender->free_packets;
    while (packet)
    {
        struct wd_async_udp_packet* next = packet->free_next;
        wd_async_udp_packet_free(packet);
        packet = next;
    }

    free(sender);
}

void wd_async_udp_sender_destroy(struct wd_async_udp_sender* sender) {
    if (!wd_async_udp_sender_drain(sender))
    {
        WD_LOG_WARN("async UDP sender destroy timed out; forcing io_uring teardown");
    }
    wd_async_udp_sender_abort(sender);
}

uint64_t wd_async_udp_sender_submit_calls(const struct wd_async_udp_sender* sender) {
    return sender ? sender->submit_calls : 0;
}

uint64_t wd_async_udp_sender_partial_submits(const struct wd_async_udp_sender* sender) {
    return sender ? sender->partial_submits : 0;
}

bool wd_async_udp_sender_ring_active(const struct wd_async_udp_sender* sender) {
    return sender && sender->ring_ready && !sender->syscall_fallback;
}

void wd_async_udp_sender_perf_snapshot(const struct wd_async_udp_sender* sender, bool begin) {
#if WD_URING_PERF_ENABLED
    if (sender)
    {
        struct wd_uring_perf snapshot = sender->perf;
        wd_uring_perf_report(&snapshot, begin ? "server_udp_begin" : "server_udp_end");
    }
#else
    (void)sender;
    (void)begin;
#endif
}
