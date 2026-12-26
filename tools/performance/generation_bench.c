// cc -O3 -Iinclude tools/performance/generation_bench.c -lzstd -o /tmp/genbench
#include "waydisplay/wd_generation.h"
#include <stdio.h>
#include <time.h>
#include <stdlib.h>
static double us(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1e6 + t.tv_nsec * 1e-3;
}
int main(void) {
    struct wd_tile_generation_entry src[WD_GENERATION_BATCH], decoded[WD_GENERATION_BATCH];
    unsigned char                   packed[WD_GENERATION_BYTES], direct[WD_GENERATION_BYTES + 512];
    printf("shape,count,raw_bytes,zstd1_bytes,v6_bytes,pack_us,unpack_us\n");
    for (int shape = 0; shape < 4; shape++)
    {
        for (size_t n = 4; n <= WD_GENERATION_BATCH; n *= 8)
        {
            for (size_t i = 0; i < n; i++)
            {
                src[i].tile_id         = (uint16_t)(shape >= 2 ? (i * 941u) % 8192 : i);
                src[i].tile_generation = shape == 0   ? 700u
                                         : shape == 1 ? 700u + i / 32
                                         : shape == 2 ? 700u + rand() % 200u
                                                      : ((uint64_t)rand() << 32) | (unsigned)rand();
            }
            if (shape >= 2)
            {
                for (size_t i = n; i > 1; --i)
                {
                    size_t   j         = (size_t)rand() % i;
                    uint16_t id        = src[i - 1].tile_id;
                    src[i - 1].tile_id = src[j].tile_id;
                    src[j].tile_id     = id;
                }
            }
            size_t raw = n * sizeof(*src), z = ZSTD_compress(direct, sizeof(direct), src, raw, 1);
            int    reps  = 2000;
            double start = us();
            size_t size  = 0;
            for (int i = 0; i < reps; i++)
                size = wd_generation_pack(packed, src, n);
            double mid = us();
            for (int i = 0; i < reps; i++)
                if (!wd_generation_unpack(decoded, packed, size, n))
                    return 1;
            double end = us();
            if (memcmp(decoded, src, raw) || ZSTD_isError(z))
                return 1;
            printf("%s,%zu,%zu,%zu,%zu,%.3f,%.3f\n", (const char*[]){"uniform", "bands", "scattered", "random64"}[shape], n, raw, z, size,
                   (mid - start) / reps, (end - mid) / reps);
        }
    }
}
