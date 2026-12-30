#pragma once

#include "waydisplay/wd_config.h"

#ifndef WD_URING_PERF_ENABLED
#define WD_URING_PERF_ENABLED 0
#endif

#if WD_URING_PERF_ENABLED
#include "waydisplay/wd_time.h"

#include <errno.h>
#include <liburing.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

/* Owner-local, under the existing transport serialization. No allocations. */
struct wd_uring_perf_timing {
    uint64_t count, total_ns, max_ns;
};
struct wd_uring_perf {
    uint64_t                    get_calls, sqe_full, prepared, cancel_prepared;
    uint64_t                    submit_calls, submitted, submit_errors, submit_zero, partial_batches;
    uint64_t                    polls, empty_polls, poll_errors, completions, errors, canceled, cancel_cqes, bytes;
    uint64_t                    pending, pending_peak, partial_tcp;
    uint64_t                    prep_start, cqe_start;
    struct wd_uring_perf_timing prep, submit, dispatch, residency;
};

static inline void wd_uring_perf_record(struct wd_uring_perf_timing* t, uint64_t start, uint64_t end) {
    if (!start || end < start)
        return;
    const uint64_t delta = end - start;
    ++t->count;
    t->total_ns += delta;
    if (delta > t->max_ns)
        t->max_ns = delta;
}
static inline uint64_t wd_uring_perf_sample(uint64_t index) {
    return index % WD_PERF_SAMPLE_INTERVAL == 0 ? wd_now_ns() : 0;
}
static inline struct io_uring_sqe* wd_uring_perf_get(struct wd_uring_perf* p, struct io_uring* ring) {
    p->prep_start            = wd_uring_perf_sample(p->get_calls++);
    struct io_uring_sqe* sqe = io_uring_get_sqe(ring);
    if (!sqe)
    {
        ++p->sqe_full;
        p->prep_start = 0;
    }
    return sqe;
}
static inline uint64_t wd_uring_perf_prepared(struct wd_uring_perf* p, bool cancel) {
    ++p->prepared;
    if (cancel)
        ++p->cancel_prepared;
    if (++p->pending > p->pending_peak)
        p->pending_peak = p->pending;
    const uint64_t start = p->prep_start;
    p->prep_start        = 0;
    if (start)
        wd_uring_perf_record(&p->prep, start, wd_now_ns());
    return start;
}
static inline int wd_uring_perf_submit(struct wd_uring_perf* p, struct io_uring* ring) {
    const unsigned ready = io_uring_sq_ready(ring);
    const uint64_t start = wd_uring_perf_sample(p->submit_calls++);
    const int      rc    = io_uring_submit(ring);
    if (start)
        wd_uring_perf_record(&p->submit, start, wd_now_ns());
    if (rc < 0)
        ++p->submit_errors;
    else if (!rc)
        ++p->submit_zero;
    else
    {
        p->submitted += (unsigned)rc;
        if ((unsigned)rc < ready)
            ++p->partial_batches;
    }
    return rc;
}
static inline int wd_uring_perf_peek(struct wd_uring_perf* p, struct io_uring* ring, struct io_uring_cqe** cqe) {
    ++p->polls;
    const int rc = io_uring_peek_cqe(ring, cqe);
    if (rc || !*cqe)
    {
        if (rc && rc != -EAGAIN)
            ++p->poll_errors;
        else
            ++p->empty_polls;
    }
    else
    {
        p->cqe_start = wd_uring_perf_sample(p->completions);
    }
    return rc;
}
static inline unsigned wd_uring_perf_batch(struct wd_uring_perf* p, struct io_uring* ring, struct io_uring_cqe** cq, unsigned count) {
    ++p->polls;
    unsigned n = io_uring_peek_batch_cqe(ring, cq, count);
    if (!n)
        ++p->empty_polls;
    else
        p->cqe_start = wd_uring_perf_sample(p->completions);
    return n;
}
static inline void wd_uring_perf_advance(struct wd_uring_perf* p, struct io_uring* ring, unsigned n) {
    io_uring_cq_advance(ring, n);
    if (p->cqe_start)
        wd_uring_perf_record(&p->dispatch, p->cqe_start, wd_now_ns());
    p->cqe_start = 0;
}
static inline void wd_uring_perf_completion(struct wd_uring_perf* p, int result, bool cancel, uint64_t start) {
    ++p->completions;
    if (p->pending)
        --p->pending;
    if (cancel)
        ++p->cancel_cqes;
    if (result < 0)
        ++p->errors;
    if (result == -ECANCELED)
        ++p->canceled;
    if (!cancel && result > 0)
        p->bytes += (unsigned)result;
    if (start)
        wd_uring_perf_record(&p->residency, start, wd_now_ns());
}
static inline void wd_uring_perf_seen(struct wd_uring_perf* p, struct io_uring* ring, struct io_uring_cqe* cqe) {
    io_uring_cqe_seen(ring, cqe);
    if (p->cqe_start)
        wd_uring_perf_record(&p->dispatch, p->cqe_start, wd_now_ns());
    p->cqe_start = 0;
}
static inline void wd_uring_perf_report(struct wd_uring_perf* p, const char* owner) {
    /* One record per ring lifetime, outside the steady-state packet path. */
    flockfile(stderr);
    fprintf(stderr, "wd_uring_perf owner=%s", owner);
#define WD_UP_PRINT(field) fprintf(stderr, " " #field "=%llu", (unsigned long long)p->field)
    WD_UP_PRINT(get_calls);
    WD_UP_PRINT(sqe_full);
    WD_UP_PRINT(prepared);
    WD_UP_PRINT(cancel_prepared);
    WD_UP_PRINT(submit_calls);
    WD_UP_PRINT(submitted);
    WD_UP_PRINT(submit_errors);
    WD_UP_PRINT(submit_zero);
    WD_UP_PRINT(partial_batches);
    WD_UP_PRINT(polls);
    WD_UP_PRINT(empty_polls);
    WD_UP_PRINT(poll_errors);
    WD_UP_PRINT(completions);
    WD_UP_PRINT(errors);
    WD_UP_PRINT(canceled);
    WD_UP_PRINT(cancel_cqes);
    WD_UP_PRINT(bytes);
    WD_UP_PRINT(pending);
    WD_UP_PRINT(pending_peak);
    WD_UP_PRINT(partial_tcp);
    WD_UP_PRINT(prep.count);
    WD_UP_PRINT(prep.total_ns);
    WD_UP_PRINT(prep.max_ns);
    WD_UP_PRINT(submit.count);
    WD_UP_PRINT(submit.total_ns);
    WD_UP_PRINT(submit.max_ns);
    WD_UP_PRINT(dispatch.count);
    WD_UP_PRINT(dispatch.total_ns);
    WD_UP_PRINT(dispatch.max_ns);
    WD_UP_PRINT(residency.count);
    WD_UP_PRINT(residency.total_ns);
    WD_UP_PRINT(residency.max_ns);
#undef WD_UP_PRINT
    fputc('\n', stderr);
    funlockfile(stderr);
    memset(p, 0, sizeof(*p));
}
#define WD_UP_BATCH(o, c, n)        wd_uring_perf_batch(&(o)->perf, &(o)->ring, (c), (n))
#define WD_UP_ADVANCE(o, n)         wd_uring_perf_advance(&(o)->perf, &(o)->ring, (n))
#define WD_UP_OWNER                 struct wd_uring_perf perf;
#define WD_UP_REQUEST               uint64_t perf_start;
#define WD_UP_GET(o)                wd_uring_perf_get(&(o)->perf, &(o)->ring)
#define WD_UP_SUBMIT(o)             wd_uring_perf_submit(&(o)->perf, &(o)->ring)
#define WD_UP_PEEK(o, c)            wd_uring_perf_peek(&(o)->perf, &(o)->ring, (c))
#define WD_UP_SEEN(o, c)            wd_uring_perf_seen(&(o)->perf, &(o)->ring, (c))
#define WD_UP_PREPARED(o, r)        ((r)->perf_start = wd_uring_perf_prepared(&(o)->perf, false))
#define WD_UP_CANCEL(o)             ((void)wd_uring_perf_prepared(&(o)->perf, true))
#define WD_UP_COMPLETE(o, r, c)     wd_uring_perf_completion(&(o)->perf, (c)->res, false, (r) ? (r)->perf_start : 0)
#define WD_UP_CANCEL_COMPLETE(o, c) wd_uring_perf_completion(&(o)->perf, (c)->res, true, 0)
#define WD_UP_PARTIAL(o)            (++(o)->perf.partial_tcp)
#define WD_UP_EXIT(o, name)                                                                                                                \
    do                                                                                                                                     \
    {                                                                                                                                      \
        io_uring_queue_exit(&(o)->ring);                                                                                                   \
        wd_uring_perf_report(&(o)->perf, name);                                                                                            \
    } while (0)
#else
#define WD_UP_OWNER
#define WD_UP_REQUEST
#define WD_UP_BATCH(o, c, n)        io_uring_peek_batch_cqe(&(o)->ring, (c), (n))
#define WD_UP_ADVANCE(o, n)         io_uring_cq_advance(&(o)->ring, (n))
#define WD_UP_GET(o)                io_uring_get_sqe(&(o)->ring)
#define WD_UP_SUBMIT(o)             io_uring_submit(&(o)->ring)
#define WD_UP_PEEK(o, c)            io_uring_peek_cqe(&(o)->ring, (c))
#define WD_UP_SEEN(o, c)            io_uring_cqe_seen(&(o)->ring, (c))
#define WD_UP_PREPARED(o, r)        ((void)0)
#define WD_UP_CANCEL(o)             ((void)0)
#define WD_UP_COMPLETE(o, r, c)     ((void)0)
#define WD_UP_CANCEL_COMPLETE(o, c) ((void)0)
#define WD_UP_PARTIAL(o)            ((void)0)
#define WD_UP_EXIT(o, name)         io_uring_queue_exit(&(o)->ring)
#endif
