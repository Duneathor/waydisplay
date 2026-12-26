#pragma once
#include "waydisplay/wd_protocol.h"
#include <zstd.h>

/* v5. The identity/count header is never compressed. Exactly 10*n bytes
 * means raw entries. A shorter body is one bounded Zstd frame containing
 * modular 16-bit ID differences, then the original 64-bit generations.
 * No dictionary, previous packet or previous content epoch is required. */

#define WD_GENERATION_BYTES (WD_GENERATION_BATCH * 10u)

static inline size_t wd_generation_pack(void* destination, const void* source, size_t count) {
    if (!count || count > WD_GENERATION_BATCH)
        return 0;
    const size_t   bytes = count * 10u;
    const uint8_t* src   = (const uint8_t*)source;
    if (count >= 8)
    {
        uint8_t  columns[WD_GENERATION_BYTES];
        uint16_t last = 0;
        for (size_t i = 0; i < count; i++)
        {
            uint16_t id;
            memcpy(&id, src + i * 10, 2);
            uint16_t delta = (uint16_t)(id - last);
            last           = id;
            memcpy(columns + 2 * i, &delta, 2);
            memcpy(columns + 2 * count + 8 * i, src + i * 10 + 2, 8);
        }
        size_t n = ZSTD_compress(destination, bytes, columns, bytes, 1);
        if (!ZSTD_isError(n) && n < bytes)
            return n;
    }
    memcpy(destination, source, bytes);
    return bytes;
}

static inline bool wd_generation_unpack(void* destination, const void* body, size_t size, size_t count) {
    if (!count || count > WD_GENERATION_BATCH || !size || size > count * 10u)
        return false;
    if (size == count * 10u)
    {
        memcpy(destination, body, size);
        return true;
    }
    uint8_t columns[WD_GENERATION_BYTES];
    if (ZSTD_getFrameContentSize(body, size) != count * 10u || ZSTD_findFrameCompressedSize(body, size) != size ||
        ZSTD_decompress(columns, count * 10u, body, size) != count * 10u)
        return false;
    uint16_t id  = 0;
    uint8_t* dst = (uint8_t*)destination;
    for (size_t i = 0; i < count; i++)
    {
        uint16_t delta;
        memcpy(&delta, columns + 2 * i, 2);
        id = (uint16_t)(id + delta);
        memcpy(dst + i * 10, &id, 2);
        memcpy(dst + i * 10 + 2, columns + 2 * count + 8 * i, 8);
    }
    return true;
}
