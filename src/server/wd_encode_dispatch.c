#include "wd_encode_dispatch.h"

#include <errno.h>
#include <limits.h>
#include <stdlib.h>

/* The head is zero when empty, UINT_MAX for the single sleeping consumer,
 * or a one-based job index. Each job has its own single-use link. */
#define WD_DISPATCH_WAITING UINT_MAX
_Static_assert(WD_ENCODE_BATCH_LIMIT < UINT16_MAX, "completion links must fit their one-based indices");

bool wd_encode_dispatch_init(struct wd_encode_dispatch* dispatch) {
    atomic_init(&dispatch->head, 0);
    atomic_init(&dispatch->next, 0);
    dispatch->jobs = 0;
    dispatch->remaining = 0;
    return sem_init(&dispatch->available, 0, 0) == 0;
}

void wd_encode_dispatch_destroy(struct wd_encode_dispatch* dispatch) {
    sem_destroy(&dispatch->available);
}

bool wd_encode_dispatch_start(struct wd_encode_dispatch* dispatch, uint16_t jobs) {
    if (!jobs || jobs > WD_ENCODE_BATCH_LIMIT || dispatch->remaining)
        return false;

    dispatch->jobs       = jobs;
    dispatch->remaining  = jobs;
    dispatch->depth_sum  = 0;
    dispatch->depth_peak = 0;
    atomic_store_explicit(&dispatch->next, 0, memory_order_relaxed);
    wd_encode_completion_queue_init(&dispatch->ready, dispatch->storage, jobs);
    return true;
}

bool wd_encode_dispatch_claim(struct wd_encode_dispatch* dispatch, uint16_t* index) {
    const unsigned job = atomic_fetch_add_explicit(&dispatch->next, 1, memory_order_relaxed);
    if (job >= dispatch->jobs)
        return false;
    *index = (uint16_t)job;
    return true;
}

void wd_encode_dispatch_publish(struct wd_encode_dispatch* dispatch, uint16_t index) {
    unsigned head = atomic_load_explicit(&dispatch->head, memory_order_relaxed);
    do
    {
        dispatch->previous[index] = head == WD_DISPATCH_WAITING ? 0 : (uint16_t)head;
    } while (!atomic_compare_exchange_weak_explicit(&dispatch->head, &head, (unsigned)index + 1,
                                                     memory_order_release, memory_order_relaxed));

    /* Exactly one post per armed wait. The pool owns the semaphore, so even
     * a delayed wake cannot touch a retired stack-allocated batch. */
    if (head == WD_DISPATCH_WAITING && sem_post(&dispatch->available) != 0)
        abort();
}

static void refill(struct wd_encode_dispatch* dispatch) {
    unsigned empty = 0;
    if (atomic_compare_exchange_strong_explicit(&dispatch->head, &empty, WD_DISPATCH_WAITING,
                                                memory_order_relaxed, memory_order_relaxed))
    {
        while (sem_wait(&dispatch->available) != 0)
        {
            if (errno != EINTR)
                abort();
        }
    }

    /* The acquire observes the release sequence of every producer in this
     * list, including its encoded bytes. New arrivals form a separate list.
     * Reverse the detached links to deliver results in publication order. */
    unsigned head = atomic_exchange_explicit(&dispatch->head, 0, memory_order_acquire);
    uint16_t reverse[WD_ENCODE_BATCH_LIMIT];
    uint16_t count = 0;
    while (head)
    {
        const uint16_t index = (uint16_t)(head - 1);
        reverse[count++] = index;
        head = dispatch->previous[index];
    }
    if (count > dispatch->depth_peak)
        dispatch->depth_peak = count;
    /* Each detach observes a queue which grew from depth one through count. */
    dispatch->depth_sum += (uint64_t)count * (count + 1u) / 2u;
    while (count)
    {
        if (!wd_encode_completion_queue_push(&dispatch->ready, reverse[--count]))
            abort(); /* One slot per job, and the private FIFO was empty. */
    }
}

uint16_t wd_encode_dispatch_drain(struct wd_encode_dispatch* dispatch, uint16_t* out, uint16_t limit) {
    if (!dispatch->remaining || !out || !limit)
        return 0;
    if (!wd_encode_completion_queue_size(&dispatch->ready))
        refill(dispatch);
    const uint16_t count = wd_encode_completion_queue_drain(&dispatch->ready, out, limit);
    dispatch->remaining -= count;
    return count;
}
