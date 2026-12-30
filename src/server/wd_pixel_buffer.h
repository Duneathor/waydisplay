#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Zero-initialize before first use. Transfer ownership as a whole, including
 * when swapping readback storage or handing a snapshot to the encoder. */
struct wd_pixel_buffer {
    uint32_t* pixels;
    size_t    capacity; /* pixels */
    bool      mapped;
    bool      huge_advised, base_advised, prefaulted;
};

struct wd_framebuffers {
    struct wd_pixel_buffer live;
    struct wd_pixel_buffer readback;
    struct wd_pixel_buffer shadow;
};

/* Scratch storage. Growth discards old contents only after allocation succeeds. */
bool wd_pixel_buffer_reserve(struct wd_pixel_buffer* buffer, size_t pixels);
void wd_pixel_buffer_release(struct wd_pixel_buffer* buffer);

/* Create into an empty set. Failure leaves the destination unchanged. */
bool wd_framebuffers_create(struct wd_framebuffers* buffers, size_t pixels);
void wd_framebuffers_release(struct wd_framebuffers* buffers);
