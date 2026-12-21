#include "waydisplay/wd_tile.h"
#include "waydisplay/wd_branch.h"

#include <string.h>

uint16_t wd_tiles_for_width_with_tile(uint32_t width, uint16_t tile_width) {
    if (width == 0 || tile_width == 0)
    {
        return 0;
    }

    const uint64_t count = ((uint64_t)width + tile_width - 1u) / tile_width;
    return count == 0 || count > UINT16_MAX ? 0 : (uint16_t)count;
}

uint16_t wd_tiles_for_height_with_tile(uint32_t height, uint16_t tile_height) {
    if (height == 0 || tile_height == 0)
    {
        return 0;
    }

    const uint64_t count = ((uint64_t)height + tile_height - 1u) / tile_height;
    return count == 0 || count > UINT16_MAX ? 0 : (uint16_t)count;
}

uint16_t wd_total_tiles_for_size_with_tile(uint32_t width, uint32_t height, uint16_t tile_width, uint16_t tile_height) {
    const uint16_t tiles_x = wd_tiles_for_width_with_tile(width, tile_width);
    const uint16_t tiles_y = wd_tiles_for_height_with_tile(height, tile_height);
    const uint32_t total   = (uint32_t)tiles_x * (uint32_t)tiles_y;
    return tiles_x == 0 || tiles_y == 0 || total == 0 || total > UINT16_MAX ? 0 : (uint16_t)total;
}

uint16_t wd_tiles_for_width(uint32_t width) {
    return wd_tiles_for_width_with_tile(width, WD_TILE_WIDTH);
}

uint16_t wd_tiles_for_height(uint32_t height) {
    return wd_tiles_for_height_with_tile(height, WD_TILE_HEIGHT);
}

uint16_t wd_total_tiles_for_size(uint32_t width, uint32_t height) {
    return wd_total_tiles_for_size_with_tile(width, height, WD_TILE_WIDTH, WD_TILE_HEIGHT);
}

bool wd_tile_id_valid_for(uint16_t tile_id, uint16_t total_tiles) {
    return tile_id < total_tiles;
}

uint16_t wd_tile_x_for(uint16_t tile_id, uint16_t tiles_x) {
    if (tiles_x == 0)
    {
        return 0;
    }

    return (uint16_t)(tile_id % tiles_x);
}

uint16_t wd_tile_y_for(uint16_t tile_id, uint16_t tiles_x) {
    if (tiles_x == 0)
    {
        return 0;
    }

    return (uint16_t)(tile_id / tiles_x);
}

uint32_t wd_tile_start_x_for_tile(uint16_t tile_id, uint16_t tiles_x, uint16_t tile_width) {
    return (uint32_t)wd_tile_x_for(tile_id, tiles_x) * tile_width;
}

uint32_t wd_tile_start_y_for_tile(uint16_t tile_id, uint16_t tiles_x, uint16_t tile_height) {
    return (uint32_t)wd_tile_y_for(tile_id, tiles_x) * tile_height;
}

uint32_t wd_tile_visible_width_for_tile(uint32_t display_width, uint16_t tile_id, uint16_t tiles_x, uint16_t tile_width) {
    const uint32_t start_x = wd_tile_start_x_for_tile(tile_id, tiles_x, tile_width);

    if (start_x >= display_width)
    {
        return 0;
    }

    const uint32_t remaining = display_width - start_x;
    return remaining < tile_width ? remaining : tile_width;
}

uint32_t wd_tile_visible_height_for_tile(uint32_t display_height, uint16_t tile_id, uint16_t tiles_x, uint16_t tile_height) {
    const uint32_t start_y = wd_tile_start_y_for_tile(tile_id, tiles_x, tile_height);

    if (start_y >= display_height)
    {
        return 0;
    }

    const uint32_t remaining = display_height - start_y;
    return remaining < tile_height ? remaining : tile_height;
}

bool wd_tile_id_for_pixel(uint32_t x, uint32_t y, uint16_t tiles_x, uint16_t total_tiles, uint16_t tile_width, uint16_t tile_height,
                          uint16_t* out_tile_id) {
    if (!out_tile_id || tiles_x == 0 || total_tiles == 0 || tile_width == 0 || tile_height == 0)
    {
        return false;
    }

    const uint64_t tile_x  = (uint64_t)x / tile_width;
    const uint64_t tile_y  = (uint64_t)y / tile_height;
    const uint64_t tile_id = tile_y * tiles_x + tile_x;
    if (tile_x >= tiles_x || tile_id >= total_tiles || tile_id > UINT16_MAX)
    {
        return false;
    }

    *out_tile_id = (uint16_t)tile_id;
    return true;
}

uint32_t wd_tile_start_x_for(uint16_t tile_id, uint16_t tiles_x) {
    return wd_tile_start_x_for_tile(tile_id, tiles_x, WD_TILE_WIDTH);
}

uint32_t wd_tile_start_y_for(uint16_t tile_id, uint16_t tiles_x) {
    return wd_tile_start_y_for_tile(tile_id, tiles_x, WD_TILE_HEIGHT);
}

uint32_t wd_tile_visible_width_for(uint32_t display_width, uint16_t tile_id, uint16_t tiles_x) {
    return wd_tile_visible_width_for_tile(display_width, tile_id, tiles_x, WD_TILE_WIDTH);
}

uint32_t wd_tile_visible_height_for(uint32_t display_height, uint16_t tile_id, uint16_t tiles_x) {
    return wd_tile_visible_height_for_tile(display_height, tile_id, tiles_x, WD_TILE_HEIGHT);
}

/* A tile ID is meaningful only relative to the framebuffer's actual grid. */
static bool wd_tile_layout_is_valid(uint32_t framebuffer_width, uint32_t framebuffer_height, uint16_t tiles_x, uint16_t total_tiles,
                                    uint16_t tile_id, uint16_t tile_width, uint16_t tile_height) {
    if (tile_width == 0 || tile_height == 0 || !wd_tile_id_valid_for(tile_id, total_tiles) ||
        tiles_x != wd_tiles_for_width_with_tile(framebuffer_width, tile_width) ||
        total_tiles != wd_total_tiles_for_size_with_tile(framebuffer_width, framebuffer_height, tile_width, tile_height))
    {
        return false;
    }

    /* Extraction uses a uint32_t tile byte count, while framebuffer pointer
     * arithmetic must remain representable by size_t on this architecture. */
    const uint64_t tile_bytes         = (uint64_t)tile_width * tile_height * WD_BYTES_PER_PIXEL;
    const uint64_t framebuffer_pixels = (uint64_t)framebuffer_width * framebuffer_height;
    return tile_bytes <= UINT32_MAX && framebuffer_pixels <= SIZE_MAX / sizeof(uint32_t);
}

bool wd_fnv1a_tile_hash_xrgb8888_for_tile(const uint32_t* framebuffer_xrgb8888, uint32_t framebuffer_width, uint32_t framebuffer_height,
                                          uint16_t tiles_x, uint16_t total_tiles, uint16_t tile_id, uint16_t tile_width,
                                          uint16_t tile_height, uint32_t* out_hash) {
    if (!framebuffer_xrgb8888 || !out_hash ||
        !wd_tile_layout_is_valid(framebuffer_width, framebuffer_height, tiles_x, total_tiles, tile_id, tile_width, tile_height))
    {
        return false;
    }

    const uint32_t start_x        = wd_tile_start_x_for_tile(tile_id, tiles_x, tile_width);
    const uint32_t start_y        = wd_tile_start_y_for_tile(tile_id, tiles_x, tile_height);
    const uint32_t visible_width  = wd_tile_visible_width_for_tile(framebuffer_width, tile_id, tiles_x, tile_width);
    const uint32_t visible_height = wd_tile_visible_height_for_tile(framebuffer_height, tile_id, tiles_x, tile_height);

    uint32_t h = 2166136261u;

    for (uint32_t y = 0; y < visible_height; ++y)
    {
        const size_t    row_index = (size_t)(start_y + y) * framebuffer_width + start_x;
        const uint32_t* row       = framebuffer_xrgb8888 + row_index;

        for (uint32_t x = 0; x < visible_width; ++x)
        {
            h ^= row[x];
            h *= 16777619u;
        }
    }

    *out_hash = h;
    return true;
}

bool wd_extract_tile_xrgb8888_for_tile_sized(const uint32_t* framebuffer_xrgb8888, uint32_t framebuffer_width, uint32_t framebuffer_height,
                                             uint16_t tiles_x, uint16_t total_tiles, uint16_t tile_id, uint16_t tile_width,
                                             uint16_t tile_height, uint8_t* out_tile_bytes, size_t out_capacity) {
    if (!framebuffer_xrgb8888 || !out_tile_bytes ||
        !wd_tile_layout_is_valid(framebuffer_width, framebuffer_height, tiles_x, total_tiles, tile_id, tile_width, tile_height) ||
        out_capacity < (size_t)tile_width * tile_height * WD_BYTES_PER_PIXEL)
    {
        return false;
    }

    const uint32_t start_x        = wd_tile_start_x_for_tile(tile_id, tiles_x, tile_width);
    const uint32_t start_y        = wd_tile_start_y_for_tile(tile_id, tiles_x, tile_height);
    const uint32_t visible_width  = wd_tile_visible_width_for_tile(framebuffer_width, tile_id, tiles_x, tile_width);
    const uint32_t visible_height = wd_tile_visible_height_for_tile(framebuffer_height, tile_id, tiles_x, tile_height);

    /* Interior tiles are completely overwritten. Only the clipped right
     * and bottom edges need deterministic padding. */
    const size_t stride = (size_t)tile_width * WD_BYTES_PER_PIXEL;
    const size_t copied = (size_t)visible_width * WD_BYTES_PER_PIXEL;

    for (uint32_t y = 0; y < visible_height; ++y)
    {
        const size_t   row_index = (size_t)(start_y + y) * framebuffer_width + start_x;
        const uint8_t* src       = (const uint8_t*)(framebuffer_xrgb8888 + row_index);
        uint8_t*       dst       = out_tile_bytes + y * stride;

        memcpy(dst, src, copied);
        if (WD_UNLIKELY(copied < stride))
        {
            memset(dst + copied, 0, stride - copied);
        }
    }
    if (WD_UNLIKELY(visible_height < tile_height))
    {
        memset(out_tile_bytes + visible_height * stride, 0, (tile_height - visible_height) * stride);
    }

    return true;
}

bool wd_blit_tile_xrgb8888_for_tile_sized(uint32_t* framebuffer_xrgb8888, uint32_t framebuffer_width, uint32_t framebuffer_height,
                                          uint16_t tiles_x, uint16_t total_tiles, uint16_t tile_id, uint16_t tile_width,
                                          uint16_t tile_height, const uint8_t* tile_bytes, size_t tile_capacity) {
    if (!framebuffer_xrgb8888 || !tile_bytes ||
        !wd_tile_layout_is_valid(framebuffer_width, framebuffer_height, tiles_x, total_tiles, tile_id, tile_width, tile_height) ||
        tile_capacity < (size_t)tile_width * tile_height * WD_BYTES_PER_PIXEL)
    {
        return false;
    }

    const uint32_t start_x        = wd_tile_start_x_for_tile(tile_id, tiles_x, tile_width);
    const uint32_t start_y        = wd_tile_start_y_for_tile(tile_id, tiles_x, tile_height);
    const uint32_t visible_width  = wd_tile_visible_width_for_tile(framebuffer_width, tile_id, tiles_x, tile_width);
    const uint32_t visible_height = wd_tile_visible_height_for_tile(framebuffer_height, tile_id, tiles_x, tile_height);

    for (uint32_t y = 0; y < visible_height; ++y)
    {
        const size_t   row_index = (size_t)(start_y + y) * framebuffer_width + start_x;
        uint8_t*       dst       = (uint8_t*)(framebuffer_xrgb8888 + row_index);
        const uint8_t* src       = tile_bytes + y * tile_width * WD_BYTES_PER_PIXEL;

        memcpy(dst, src, visible_width * WD_BYTES_PER_PIXEL);
    }

    return true;
}

bool wd_extract_tile_xrgb8888_for_tile(const uint32_t* framebuffer_xrgb8888, uint32_t framebuffer_width, uint32_t framebuffer_height,
                                       uint16_t tiles_x, uint16_t total_tiles, uint16_t tile_id, uint16_t tile_width, uint16_t tile_height,
                                       uint8_t* out_tile_bytes) {
    return wd_extract_tile_xrgb8888_for_tile_sized(framebuffer_xrgb8888, framebuffer_width, framebuffer_height, tiles_x, total_tiles,
                                                   tile_id, tile_width, tile_height, out_tile_bytes,
                                                   (size_t)tile_width * tile_height * WD_BYTES_PER_PIXEL);
}

bool wd_blit_tile_xrgb8888_for_tile(uint32_t* framebuffer_xrgb8888, uint32_t framebuffer_width, uint32_t framebuffer_height,
                                    uint16_t tiles_x, uint16_t total_tiles, uint16_t tile_id, uint16_t tile_width, uint16_t tile_height,
                                    const uint8_t* tile_bytes) {
    return wd_blit_tile_xrgb8888_for_tile_sized(framebuffer_xrgb8888, framebuffer_width, framebuffer_height, tiles_x, total_tiles, tile_id,
                                                tile_width, tile_height, tile_bytes, (size_t)tile_width * tile_height * WD_BYTES_PER_PIXEL);
}

bool wd_fnv1a_tile_hash_xrgb8888_for(const uint32_t* framebuffer_xrgb8888, uint32_t framebuffer_width, uint32_t framebuffer_height,
                                     uint16_t tiles_x, uint16_t total_tiles, uint16_t tile_id, uint32_t* out_hash) {
    return wd_fnv1a_tile_hash_xrgb8888_for_tile(framebuffer_xrgb8888, framebuffer_width, framebuffer_height, tiles_x, total_tiles, tile_id,
                                                WD_TILE_WIDTH, WD_TILE_HEIGHT, out_hash);
}

bool wd_extract_tile_xrgb8888_for(const uint32_t* framebuffer_xrgb8888, uint32_t framebuffer_width, uint32_t framebuffer_height,
                                  uint16_t tiles_x, uint16_t total_tiles, uint16_t tile_id, uint8_t* out_tile_bytes) {
    return wd_extract_tile_xrgb8888_for_tile(framebuffer_xrgb8888, framebuffer_width, framebuffer_height, tiles_x, total_tiles, tile_id,
                                             WD_TILE_WIDTH, WD_TILE_HEIGHT, out_tile_bytes);
}

bool wd_blit_tile_xrgb8888_for(uint32_t* framebuffer_xrgb8888, uint32_t framebuffer_width, uint32_t framebuffer_height, uint16_t tiles_x,
                               uint16_t total_tiles, uint16_t tile_id, const uint8_t* tile_bytes) {
    return wd_blit_tile_xrgb8888_for_tile(framebuffer_xrgb8888, framebuffer_width, framebuffer_height, tiles_x, total_tiles, tile_id,
                                          WD_TILE_WIDTH, WD_TILE_HEIGHT, tile_bytes);
}

bool wd_tile_id_valid(uint16_t tile_id) {
    return wd_tile_id_valid_for(tile_id, WD_TOTAL_TILES);
}

uint16_t wd_tile_x(uint16_t tile_id) {
    return wd_tile_x_for(tile_id, WD_TILES_X);
}

uint16_t wd_tile_y(uint16_t tile_id) {
    return wd_tile_y_for(tile_id, WD_TILES_X);
}

uint32_t wd_tile_start_x(uint16_t tile_id) {
    return wd_tile_start_x_for(tile_id, WD_TILES_X);
}

uint32_t wd_tile_start_y(uint16_t tile_id) {
    return wd_tile_start_y_for(tile_id, WD_TILES_X);
}

bool wd_fnv1a_tile_hash_xrgb8888(const uint32_t* framebuffer_xrgb8888, uint16_t tile_id, uint32_t* out_hash) {
    return wd_fnv1a_tile_hash_xrgb8888_for(framebuffer_xrgb8888, WD_DISPLAY_WIDTH, WD_DISPLAY_HEIGHT, WD_TILES_X, WD_TOTAL_TILES, tile_id,
                                           out_hash);
}

bool wd_extract_tile_xrgb8888(const uint32_t* framebuffer_xrgb8888, uint16_t tile_id, uint8_t* out_tile_bytes) {
    return wd_extract_tile_xrgb8888_for(framebuffer_xrgb8888, WD_DISPLAY_WIDTH, WD_DISPLAY_HEIGHT, WD_TILES_X, WD_TOTAL_TILES, tile_id,
                                        out_tile_bytes);
}

bool wd_blit_tile_xrgb8888(uint32_t* framebuffer_xrgb8888, uint16_t tile_id, const uint8_t* tile_bytes) {
    return wd_blit_tile_xrgb8888_for(framebuffer_xrgb8888, WD_DISPLAY_WIDTH, WD_DISPLAY_HEIGHT, WD_TILES_X, WD_TOTAL_TILES, tile_id,
                                     tile_bytes);
}
