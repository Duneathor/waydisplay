#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* This queue is not internally synchronized. All access to one instance must
 * be externally serialized. capacity is also the valid job-index domain, so
 * push() rejects job_index >= capacity. */
struct wd_encode_completion_queue {
    uint16_t* storage;
    uint16_t  capacity;
    uint16_t  read_index;
    uint16_t  write_index;
    uint16_t  count;
};

void     wd_encode_completion_queue_init(struct wd_encode_completion_queue* queue, uint16_t* storage, uint16_t capacity);
bool     wd_encode_completion_queue_push(struct wd_encode_completion_queue* queue, uint16_t job_index);
bool     wd_encode_completion_queue_pop(struct wd_encode_completion_queue* queue, uint16_t* out_job_index);
uint16_t wd_encode_completion_queue_drain(struct wd_encode_completion_queue* queue, uint16_t* jobs, uint16_t limit);
uint16_t wd_encode_completion_queue_size(const struct wd_encode_completion_queue* queue);
uint16_t wd_encode_completion_queue_capacity(const struct wd_encode_completion_queue* queue);

#ifdef __cplusplus
}
#endif
