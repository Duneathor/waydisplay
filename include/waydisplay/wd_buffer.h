#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

struct wd_buffer;

typedef void (*wd_buffer_release_fn)(void* user_data, uint8_t* data, size_t size);

/*
 * Reference-counted shared byte storage.
 *
 * Reference-count lifetime operations are thread-safe, but payload access is
 * not synchronized: callers must provide their own synchronization for any
 * concurrent mutation/read of the bytes. wd_buffer_retain() requires an
 * already-live reference and must not race the final release.
 *
 * wd_buffer_alloc() stores bytes in the same allocation as the control block.
 * wd_buffer_wrap() adopts externally managed bytes and invokes release exactly
 * once, synchronously on the thread that drops the final reference.
 */
struct wd_buffer* wd_buffer_alloc(size_t size);
/* Single-producer scratch slot, initially NULL. Release the slot on teardown.
 * Each returned copy has its own reference. Readers must retain a reference
 * for their entire access. Only use for ordinary, unpadded byte strings. */
struct wd_buffer* wd_buffer_copy_cached(struct wd_buffer** slot, const void* data, size_t size);
/* Allocate logical size bytes plus zero-filled tail padding. Padding is not
 * included in wd_buffer_size(), but remains addressable storage for consumers
 * that require bounded over-read space (for example FFmpeg bitstream parsers). */
struct wd_buffer* wd_buffer_alloc_padded(size_t size, size_t padding);
/* Inline storage, explicitly erased (including padding) on final release.
 * Ordinary buffers and externally owned storage are unchanged. */
struct wd_buffer* wd_buffer_alloc_sensitive(size_t size, size_t padding);
struct wd_buffer* wd_buffer_wrap(uint8_t* data, size_t size, wd_buffer_release_fn release, void* user_data);

struct wd_buffer* wd_buffer_retain(struct wd_buffer* buffer);
void              wd_buffer_release(struct wd_buffer* buffer);

uint8_t*       wd_buffer_data(struct wd_buffer* buffer);
const uint8_t* wd_buffer_const_data(const struct wd_buffer* buffer);
size_t         wd_buffer_size(const struct wd_buffer* buffer);
size_t         wd_buffer_capacity(const struct wd_buffer* buffer);

/* Validate a byte range without forming an out-of-bounds pointer. */
bool wd_buffer_range_valid(const struct wd_buffer* buffer, size_t offset, size_t size);

#ifdef __cplusplus
}
#endif
