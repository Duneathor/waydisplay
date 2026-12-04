#include "wd_readback_pixels.h"

#include <string.h>

void wd_readback_normalize_pixels(uint32_t* pixels, size_t count) {
    for (size_t i = 0; i < count; ++i)
    {
        pixels[i] |= UINT32_C(0xff000000);
    }
}

void wd_readback_clear_pixels(uint32_t* pixels, size_t count) {
    for (size_t i = 0; i < count; ++i)
    {
        pixels[i] = UINT32_C(0xff000000);
    }
}

bool wd_readback_copy_pixels(uint32_t* destination, size_t destination_bytes,
                             uint32_t destination_width, uint32_t destination_height,
                             const void* source, size_t source_stride,
                             int source_width, int source_height,
                             enum wd_readback_pixel_layout layout) {
    if (!destination || !source || !destination_width || !destination_height ||
        source_width <= 0 || source_height <= 0 ||
        (layout != WD_READBACK_RGB8888 && layout != WD_READBACK_BGR8888))
    {
        return false;
    }

    const size_t pixel_bytes = sizeof(uint32_t);
    /* Divide before multiplying to validate both the destination allocation
     * and the complete source row, even when the copy itself is clipped. */
    if ((size_t)destination_width > destination_bytes / pixel_bytes / destination_height ||
        (size_t)source_width > source_stride / pixel_bytes)
    {
        return false;
    }

    const size_t copy_width = (uint32_t)source_width < destination_width ? (uint32_t)source_width : destination_width;
    const size_t copy_height = (uint32_t)source_height < destination_height ? (uint32_t)source_height : destination_height;
    const size_t copy_bytes = copy_width * pixel_bytes;
    if (copy_height > 1 && source_stride > (SIZE_MAX - copy_bytes) / (copy_height - 1))
    {
        return false;
    }

    if (copy_width < destination_width || copy_height < destination_height)
    {
        wd_readback_clear_pixels(destination, (size_t)destination_width * destination_height);
    }

    for (size_t y = 0; y < copy_height; ++y)
    {
        const uint8_t* src = (const uint8_t*)source + y * source_stride;
        uint32_t* dst = destination + y * destination_width;

        /* Fixed-size memcpy handles unaligned mappings without introducing
         * an extra row copy; compilers can inline/vectorize these loads. */
        if (layout == WD_READBACK_RGB8888)
        {
            for (size_t x = 0; x < copy_width; ++x)
            {
                uint32_t pixel;
                memcpy(&pixel, src + x * pixel_bytes, pixel_bytes);
                dst[x] = pixel | UINT32_C(0xff000000);
            }
        }
        else
        {
            for (size_t x = 0; x < copy_width; ++x)
            {
                uint32_t pixel;
                memcpy(&pixel, src + x * pixel_bytes, pixel_bytes);
                dst[x] = UINT32_C(0xff000000) | ((pixel & UINT32_C(0x000000ff)) << 16) |
                         (pixel & UINT32_C(0x0000ff00)) | ((pixel & UINT32_C(0x00ff0000)) >> 16);
            }
        }
    }
    return true;
}
