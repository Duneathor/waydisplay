#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Packed 32-bit pixel layouts after removing the DRM format distinction
 * between an unused high byte and alpha. The input is already composited. */
enum wd_readback_pixel_layout {
    WD_READBACK_RGB8888,
    WD_READBACK_BGR8888,
};

/* Copy the intersection of the source and destination dimensions into a
 * tightly packed XRGB8888 destination. Uncovered pixels become opaque black.
 * The source is borrowed from a mapped buffer and must contain its declared
 * rows; source and destination must not overlap. The source can have padded
 * or unaligned rows. On invalid layout, geometry, stride or destination
 * capacity, return false without writing anything. */
bool wd_readback_copy_pixels(uint32_t* destination, size_t destination_bytes,
                             uint32_t destination_width, uint32_t destination_height,
                             const void* source, size_t source_stride,
                             int source_width, int source_height,
                             enum wd_readback_pixel_layout layout);

/* Canonical wire representation, including the unused high byte. */
void wd_readback_normalize_pixels(uint32_t* pixels, size_t count);
void wd_readback_clear_pixels(uint32_t* pixels, size_t count);
