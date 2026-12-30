#pragma once
// Private to the Linux UDP owner. One ring per reader, never shared with TCP owners.
#include <liburing.h>
#include <algorithm>
#include <cerrno>
#include <new>
#include <vector>
#include <cstdint>
#include <cstring>
#include "waydisplay/wd_log.h"
#include "waydisplay/wd_endpoint.h"

namespace waydisplay {
#ifdef WD_MODERN_URING
class UdpMultishot {
    static constexpr int group = 1;
    io_uring             ring{};
    io_uring_buf_ring*   pool = nullptr;
    std::vector<uint8_t> storage;
    msghdr               layout{};
    unsigned             capacity = 0, stride = 0;
    bool                 initialized = false, registered = false, active = false, deferred = false;
    void                 give(unsigned id, unsigned offset) {
        io_uring_buf_ring_add(pool, storage.data() + id * stride, stride, static_cast<unsigned short>(id), io_uring_buf_ring_mask(capacity),
                              static_cast<int>(offset));
    }
    bool arm(int fd) {
        auto* sqe = io_uring_get_sqe(&ring);
        if (!sqe)
            return false;
        io_uring_prep_recvmsg_multishot(sqe, registered ? 0 : fd, &layout, 0);
        sqe->flags     = IOSQE_BUFFER_SELECT | (registered ? IOSQE_FIXED_FILE : 0);
        sqe->buf_group = group;
        io_uring_sqe_set_data(sqe, this);
        active = io_uring_submit(&ring) == 1;
        return active;
    }

  public:
    int poll_fd() const {
        return initialized ? ring.ring_fd : -1;
    }
    bool start(int fd, unsigned entries, size_t bytes, bool defer) {
        if (!entries || entries > 32768 || (entries & (entries - 1)) || !bytes || bytes > 65536)
            return false;
        deferred              = defer;
        capacity              = entries;
        layout.msg_namelen    = sizeof(sockaddr_storage);
        layout.msg_controllen = CMSG_SPACE(sizeof(uint32_t));
        stride =
            static_cast<unsigned>((sizeof(io_uring_recvmsg_out) + layout.msg_namelen + layout.msg_controllen + bytes + 63) & ~size_t(63));
        if (size_t(capacity) * stride > 128u * 1024 * 1024)
            return false;
        try
        { storage.resize(size_t(capacity) * stride); }
        catch (const std::bad_alloc&)
        { return false; }
        // The reader initializes this ring on first service, not on the connecting thread.
        unsigned flags = IORING_SETUP_SINGLE_ISSUER | (defer ? IORING_SETUP_DEFER_TASKRUN : IORING_SETUP_COOP_TASKRUN);
        if (io_uring_queue_init(entries, &ring, flags) < 0)
            return false;
        initialized = true;
        registered  = io_uring_register_files(&ring, &fd, 1) == 0;
        int error   = 0;
        pool        = io_uring_setup_buf_ring(&ring, capacity, group, 0, &error);
        if (!pool)
            return false;
        for (unsigned i = 0; i < capacity; ++i)
            give(i, i);
        io_uring_buf_ring_advance(pool, static_cast<int>(capacity));
        if (!arm(fd))
            return false;
        WD_LOG_INFO("UDP multishot armed: entries=%u registered=%d deferred=%d", entries, registered, deferred);
        return true;
    }
    template <class Deliver> bool drain(int fd, unsigned budget, size_t maximum, bool with_source, Deliver deliver) {
        // External poll reports pending task work. Explicitly enter on the issuer.
        if (deferred)
        {
            int rc = io_uring_get_events(&ring);
            if (rc < 0)
                return rc == -EINTR;
        }
        io_uring_cqe* cq[64];
        while (budget)
        {
            unsigned count = io_uring_peek_batch_cqe(&ring, cq, std::min(budget, 64u));
            if (!count)
                break;
            unsigned returned = 0;
            bool     ok       = true;
            for (unsigned i = 0; i < count; ++i)
            {
                const auto* c = cq[i];
                if (!(c->flags & IORING_CQE_F_MORE))
                    active = false;
                if (c->res < 0 && c->res != -ENOBUFS && c->res != -EAGAIN && c->res != -EINTR)
                    ok = false;
                if (!(c->flags & IORING_CQE_F_BUFFER))
                    continue;
                unsigned id = c->flags >> IORING_CQE_BUFFER_SHIFT;
                if (id >= capacity)
                    return false;
                auto* out = c->res > 0 && unsigned(c->res) <= stride
                                ? io_uring_recvmsg_validate(storage.data() + id * stride, c->res, &layout)
                                : nullptr;
                if (ok && out && !(out->flags & MSG_TRUNC) && out->payloadlen && out->payloadlen <= maximum &&
                    out->payloadlen <= io_uring_recvmsg_payload_length(out, c->res, &layout) && out->namelen <= sizeof(wd_endpoint))
                {
                    wd_endpoint source{};
                    memcpy(&source, io_uring_recvmsg_name(out), out->namelen);
                    for (auto* cm = io_uring_recvmsg_cmsg_firsthdr(out, &layout); cm; cm = io_uring_recvmsg_cmsg_nexthdr(out, &layout, cm))
                    {
                        if (cm->cmsg_level == SOL_SOCKET && cm->cmsg_type == SO_RXQ_OVFL && cm->cmsg_len >= CMSG_LEN(sizeof(uint32_t)))
                        {
                            uint32_t drops;
                            memcpy(&drops, CMSG_DATA(cm), sizeof(drops));
                            if (drops != last_drops)
                            {
                                WD_LOG_STATS("UDP socket drops=%u", drops);
                                last_drops = drops;
                            }
                        }
                    }
                    if (!with_source || wd_endpoint_valid(&source, out->namelen))
                        ok = deliver(source, static_cast<uint8_t*>(io_uring_recvmsg_payload(out, &layout)), out->payloadlen);
                }
                give(id, returned++);
            }
            io_uring_cq_advance(&ring, count);
            if (returned)
                io_uring_buf_ring_advance(pool, static_cast<int>(returned));
            if (!ok)
                return false;
            if (!active && !arm(fd))
                return false;
            budget -= count;
        }
        return true;
    }
    ~UdpMultishot() {
        if (!initialized)
            return;
        if (active)
        {
            io_uring_sync_cancel_reg cancel{};
            cancel.addr            = reinterpret_cast<uintptr_t>(this);
            cancel.timeout.tv_sec  = -1;
            cancel.timeout.tv_nsec = -1;
            int rc;
            do
            {
                rc = io_uring_register_sync_cancel(&ring, &cancel);
            } while (rc == -EINTR);
        }
        if (pool)
            (void)io_uring_free_buf_ring(&ring, pool, capacity, group);
        io_uring_queue_exit(&ring);
    }

  private:
    uint32_t last_drops = 0;
};
#endif
} // namespace waydisplay
