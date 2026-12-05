#pragma once
#include "waydisplay/wd_buffer.h"
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
/* Owner-thread synchronous submission; retain frame on success. No callbacks,
 * queue reentry or retirement during submission. Reap the registry afterwards.
 * Return 0 accepted, -EAGAIN blocked, other negative errno terminal. */
typedef int (*wd_tcp_queue_sink_fn)(void* context, uint64_t generation,
                                    struct wd_buffer* frame, uint64_t now);
#ifdef __cplusplus
}
#endif
