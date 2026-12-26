#define _GNU_SOURCE
#include "waydisplay/wd_endpoint.h"
#include "wd_connection_admission.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <string.h>
#include <unistd.h>

static uint64_t deadline_after(uint64_t now_ns, uint64_t duration_ns) {
    return duration_ns > UINT64_MAX - now_ns ? UINT64_MAX : now_ns + duration_ns;
}

void wd_admission_init(struct wd_connection_admission* pool) {
    memset(pool, 0, sizeof(*pool));
    pool->frame_lifetime_ns = WD_TCP_NEGOTIATION_FRAME_MAX_LIFETIME_NS;
    for (size_t i = 0; i < WD_NET_PENDING_CONNECTIONS; ++i)
    {
        pool->entries[i].fd = -1;
    }
}

static void retire(struct wd_connection_admission* pool, struct wd_pending_connection* entry, bool transferred) {
    if (!transferred)
    {
        close(entry->fd);
    }
    wd_tcp_message_release(&entry->hello);
#if WD_SECURITY_BACKEND_BUILT
    memset(&entry->exchange, 0, sizeof(entry->exchange));
#endif
    wd_tcp_reader_destroy(&entry->reader);
    entry->fd = -1;
    --pool->count;
}

void wd_admission_clear(struct wd_connection_admission* pool) {
    for (size_t i = 0; i < WD_NET_PENDING_CONNECTIONS && pool->count; ++i)
    {
        if (pool->entries[i].fd >= 0)
        {
            retire(pool, &pool->entries[i], false);
        }
    }
    pool->accept_retry_ns = 0;
}

nfds_t wd_admission_pollfds(const struct wd_connection_admission* pool, int listen_fd, uint64_t now_ns, struct pollfd* pfds) {
    pfds[0]      = (struct pollfd){.fd = now_ns >= pool->accept_retry_ns ? listen_fd : -1, .events = POLLIN};
    nfds_t count = 1;
    for (size_t i = 0; i < WD_NET_PENDING_CONNECTIONS && count <= pool->count; ++i)
    {
        if (pool->entries[i].fd >= 0)
        {
            short events = POLLIN;
#if WD_SECURITY_BACKEND_BUILT
            if (pool->entries[i].exchange.events)
                events = pool->entries[i].exchange.events;
#endif
            pfds[count++] = (struct pollfd){.fd = pool->entries[i].fd, .events = events};
        }
    }
    return count;
}

static int limit_timeout(int timeout_ms, uint64_t deadline_ns, uint64_t now_ns) {
    const uint64_t remaining = deadline_ns > now_ns ? deadline_ns - now_ns : 0;
    const uint64_t ms        = remaining / WD_NSEC_PER_MSEC + (remaining % WD_NSEC_PER_MSEC != 0);
    const int      bounded   = ms > INT_MAX ? INT_MAX : (int)ms;
    return timeout_ms < 0 || bounded < timeout_ms ? bounded : timeout_ms;
}

int wd_admission_timeout_ms(const struct wd_connection_admission* pool, uint64_t now_ns, int timeout_ms) {
    if (pool->accept_retry_ns > now_ns)
    {
        timeout_ms = limit_timeout(timeout_ms, pool->accept_retry_ns, now_ns);
    }
    size_t remaining = pool->count;
    for (size_t i = 0; i < WD_NET_PENDING_CONNECTIONS && remaining; ++i)
    {
        const struct wd_pending_connection* entry = &pool->entries[i];
        if (entry->fd < 0)
        {
            continue;
        }
        --remaining;
        timeout_ms = limit_timeout(timeout_ms, entry->deadline_ns, now_ns);
    }
    return timeout_ms;
}

static bool restore_blocking(int fd) {
    const int flags = fcntl(fd, F_GETFL);
    return flags >= 0 && fcntl(fd, F_SETFL, flags & ~O_NONBLOCK) == 0;
}

static void accept_batch(struct wd_connection_admission* pool, int listen_fd, uint64_t now_ns, uint32_t max_payload) {
    for (size_t attempt = 0; attempt < WD_NET_ADMISSION_ACCEPT_BUDGET; ++attempt)
    {
        struct wd_endpoint peer     = {0};
        socklen_t          peer_len = sizeof(peer);
        const int          fd       = accept4(listen_fd, (struct sockaddr*)&peer, &peer_len, SOCK_CLOEXEC | SOCK_NONBLOCK);
        if (fd < 0)
        {
            if (errno == EINTR || errno == ECONNABORTED)
            {
                continue;
            }
            if (errno != EAGAIN)
            {
                /* Avoid a ready-listener spin under descriptor exhaustion. */
                pool->accept_retry_ns = deadline_after(now_ns, WD_NET_ADMISSION_ACCEPT_RETRY_NS);
            }
            break;
        }
        size_t                        source_count = 0;
        struct wd_pending_connection* free_entry   = NULL;
        for (size_t i = 0; i < WD_NET_PENDING_CONNECTIONS; ++i)
        {
            struct wd_pending_connection* entry = &pool->entries[i];
            if (entry->fd < 0)
            {
                if (!free_entry)
                {
                    free_entry = entry;
                }
            }
            else if (wd_endpoint_same_host(&entry->peer, &peer))
            {
                ++source_count;
            }
        }
        if (!wd_endpoint_valid(&peer, peer_len) || !free_entry || source_count >= WD_NET_PENDING_PER_SOURCE)
        {
            close(fd);
            continue;
        }
        free_entry->fd          = fd;
        free_entry->peer        = peer;
        free_entry->deadline_ns = deadline_after(now_ns, pool->frame_lifetime_ns);
        wd_tcp_reader_init(&free_entry->reader, max_payload);
        ++pool->count;
    }
}

bool wd_admission_service(struct wd_connection_admission* pool, const struct pollfd* pfds, uint64_t now_ns, uint32_t max_payload,
                          wd_admission_ready_fn ready, void* context) {
    /* Retire the poll snapshot before accepting anything that might reuse a
     * descriptor or slot. Newly accepted sockets are read on the next turn. */
    size_t remaining = pool->count;
    nfds_t index     = 1;
    for (size_t i = 0; i < WD_NET_PENDING_CONNECTIONS && remaining; ++i)
    {
        struct wd_pending_connection* entry = &pool->entries[i];
        if (entry->fd < 0)
        {
            continue;
        }
        --remaining;
        const short events = pfds[index++].revents;
        if (now_ns >= entry->deadline_ns || (events & (POLLERR | POLLNVAL)))
        {
            retire(pool, entry, false);
            continue;
        }
        if (!(events & (POLLIN | POLLOUT | POLLHUP)))
        {
            continue;
        }
        if (!entry->hello.message_type)
        {
            const enum wd_tcp_reader_status status =
                wd_tcp_reader_receive(&entry->reader, entry->fd, now_ns, pool->frame_lifetime_ns, pool->frame_lifetime_ns, &entry->hello);
            if (status == WD_TCP_READER_NEED_MORE && !(events & POLLHUP))
                continue;
            if (status != WD_TCP_READER_MESSAGE || !entry->hello.message_type)
            {
                retire(pool, entry, false);
                continue;
            }
        }
#if WD_SECURITY_BACKEND_BUILT
        if (pool->lite)
        {
            int result = wd_lite_step(pool->lite, &entry->exchange, entry->fd, entry->hello.message_type,
                                      entry->hello.payload, entry->hello.payload_size);
            if (!result && !(events & POLLHUP))
                continue;
            if (result != 1)
            {
                retire(pool, entry, false);
                continue;
            }
        }
#endif
        const bool transferred = restore_blocking(entry->fd) && ready(context, entry->fd, &entry->peer, &entry->hello);
        retire(pool, entry, transferred);
    }
    if (pfds[0].revents & (POLLERR | POLLHUP | POLLNVAL))
    {
        return false;
    }
    if (pfds[0].revents & POLLIN)
    {
        accept_batch(pool, pfds[0].fd, now_ns, max_payload);
    }
    return true;
}
