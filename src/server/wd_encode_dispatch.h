#pragma once

#include "waydisplay/wd_config.h"
#include "wd_encode_completion_queue.h"

#include <semaphore.h>
#include <stdatomic.h>

#define WD_DENSE_QUEUE_WAVES  24u
#define WD_ENCODE_BATCH_LIMIT (WD_STREAM_ENCODER_MAX_THREADS * WD_DENSE_QUEUE_WAVES)

/* One pool, one batch at a time. The owner starts the batch under the work
 * mutex and drains every completion before reusing any job or dispatch slot.
 * Each claimant must publish its index exactly once, even for an empty job. */
struct wd_encode_dispatch {
    _Alignas(64) atomic_uint next;
    unsigned                 jobs;
    atomic_uint              head;
    uint16_t                 previous[WD_ENCODE_BATCH_LIMIT];
    sem_t                    available;

    /* Only the consumer touches these fields. */
    _Alignas(64) struct wd_encode_completion_queue ready;
    uint16_t storage[WD_ENCODE_BATCH_LIMIT];
    uint16_t remaining;
    uint16_t depth_peak;
    uint64_t depth_sum;
};

bool wd_encode_dispatch_init(struct wd_encode_dispatch* dispatch);
void wd_encode_dispatch_destroy(struct wd_encode_dispatch* dispatch);
bool wd_encode_dispatch_start(struct wd_encode_dispatch* dispatch, uint16_t jobs);
bool wd_encode_dispatch_claim(struct wd_encode_dispatch* dispatch, uint16_t* index);
void wd_encode_dispatch_publish(struct wd_encode_dispatch* dispatch, uint16_t index);
/* Wait for at least one result, never for the output buffer to fill. Returns
 * zero once the consumer has received every job in the batch. */
uint16_t wd_encode_dispatch_drain(struct wd_encode_dispatch* dispatch, uint16_t* out, uint16_t limit);
