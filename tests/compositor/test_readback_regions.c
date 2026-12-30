#include "wd_readback_regions.h"

#include <stdbool.h>
#include <stdio.h>
#include <string.h>

#define CHECK(expr)                                                                                                                        \
    do                                                                                                                                     \
    {                                                                                                                                      \
        if (!(expr))                                                                                                                       \
        {                                                                                                                                  \
            fprintf(stderr, "FAIL: %s:%d: %s\n", __FILE__, __LINE__, #expr);                                                               \
            return 1;                                                                                                                      \
        }                                                                                                                                  \
    } while (0)

/* Exercise every damage mask on a clipped 3 by 3 tile grid. Keep the previous
 * published frame and poison unread scratch pixels on each capture. */
static int check_frame_sequence(void) {
    enum { width = 11, height = 9, tile_size = 4 };
    uint32_t reference[height][width] = {0};
    uint32_t live[height][width] = {0};
    uint32_t scratch[height][width];
    for (unsigned mask = 1; mask < 512; ++mask)
    {
        bool damage[9];
        unsigned dirty = 0;
        for (unsigned tile = 0; tile < 9; ++tile)
        {
            damage[tile] = (mask & (1u << tile)) != 0;
            dirty += damage[tile];
        }
        for (int y = 0; y < height; ++y)
        {
            for (int x = 0; x < width; ++x)
            {
                if (damage[(y / tile_size) * 3 + x / tile_size])
                {
                    reference[y][x] = mask * 1000 + y * width + x;
                }
            }
        }

        struct wd_readback_region regions[9];
        bool full = false;
        size_t count = wd_readback_plan_regions(false, damage, dirty, 9, 3, tile_size, tile_size, width, height, regions,
                                                mask % 2 ? 1 : 9, &full);
        CHECK(count != 0);
        memset(scratch, 0xff, sizeof(scratch));
        for (size_t i = 0; i < count; ++i)
        {
            const struct wd_readback_region r = regions[i];
            for (int y = r.y; y < r.y + r.height; ++y)
            {
                memcpy(&scratch[y][r.x], &reference[y][r.x], r.width * sizeof(uint32_t));
            }
        }
        wd_readback_publish_regions(&live[0][0], &scratch[0][0], width, regions, count);
        CHECK(memcmp(reference, live, sizeof(live)) == 0);
    }
    return 0;
}

int main(void) {
    const uint32_t                  src[2][4] = {{1, 2, 3, 0}, {4, 5, 6, 0}};
    uint32_t                        dst[6]    = {0};
    const struct wd_readback_region rects[]   = {{1, 0, 1, 2}, {2, 1, 1, 1}};
    CHECK(wd_readback_copy_regions(dst, 3, 2, (const uint8_t*)src, sizeof(src[0]), 3, 2, rects, 2));
    CHECK(dst[0] == 0 && dst[2] == 0 && dst[3] == 0);
    CHECK(dst[1] == 0xff000002 && dst[4] == 0xff000005 && dst[5] == 0xff000006);
    CHECK(!wd_readback_copy_regions(dst, 3, 2, (const uint8_t*)src, 8, 3, 2, rects, 2));
    CHECK(!wd_readback_copy_regions(dst, 2, 2, (const uint8_t*)src, 16, 3, 2, rects, 2));
    CHECK(!wd_readback_copy_regions(dst, 3, 2, (const uint8_t*)src, 16, 3, 1, rects, 2));
    CHECK(check_frame_sequence() == 0);
    /* Guard the readback work budget independently of renderer speed. */
    bool desktop_damage[120 * 64] = {false};
    desktop_damage[0] = desktop_damage[120 * 64 - 1] = true;
    struct wd_readback_region desktop_regions[8];
    bool desktop_full = false;
    const size_t planned = wd_readback_plan_regions(false, desktop_damage, 2, 120 * 64, 120, 16, 16, 1920, 1022,
                                                    desktop_regions, 8, &desktop_full);
    CHECK(!desktop_full && planned == 2);
    CHECK(desktop_regions[0].width * desktop_regions[0].height +
          desktop_regions[1].width * desktop_regions[1].height == 16 * (16 + 14));
    struct wd_readback_region regions[8];
    bool                      full = false;
    bool                      damage[16];

    memset(damage, 0, sizeof(damage));
    damage[0]    = true;
    damage[15]   = true;
    size_t count = wd_readback_plan_regions(false, damage, 2, 16, 4, 64, 64, 256, 256, regions, 8, &full);
    CHECK(count == 2);
    CHECK(!full);
    CHECK(regions[0].x == 0 && regions[0].y == 0 && regions[0].width == 64 && regions[0].height == 64);
    CHECK(regions[1].x == 192 && regions[1].y == 192 && regions[1].width == 64 && regions[1].height == 64);

    memset(damage, 0, sizeof(damage));
    damage[1] = true;
    damage[5] = true;
    count     = wd_readback_plan_regions(false, damage, 2, 16, 4, 64, 64, 256, 256, regions, 8, &full);
    CHECK(count == 1);
    CHECK(regions[0].x == 64 && regions[0].y == 0 && regions[0].width == 64 && regions[0].height == 128);

    memset(damage, 0, sizeof(damage));
    damage[0]  = true;
    damage[2]  = true;
    damage[8]  = true;
    damage[10] = true;
    count      = wd_readback_plan_regions(false, damage, 4, 16, 4, 64, 64, 256, 256, regions, 2, &full);
    CHECK(count == 1);
    CHECK(regions[0].x == 0 && regions[0].y == 0 && regions[0].width == 192 && regions[0].height == 192);

    count = wd_readback_plan_regions(true, damage, 4, 16, 4, 64, 64, 256, 256, regions, 8, &full);
    CHECK(count == 1 && full);
    CHECK(regions[0].width == 256 && regions[0].height == 256);

    /* Partial edge tiles must be clipped to the actual framebuffer. */
    bool edge_damage[9] = {false};
    edge_damage[8]      = true;
    full                = true;
    count               = wd_readback_plan_regions(false, edge_damage, 1, 9, 3, 64, 64, 150, 130, regions, 8, &full);
    CHECK(count == 1 && !full);
    CHECK(regions[0].x == 128 && regions[0].y == 128 && regions[0].width == 22 && regions[0].height == 2);

    /* Capacity one degrades to the exact dirty bounding rectangle. */
    memset(damage, 0, sizeof(damage));
    damage[0]  = true;
    damage[10] = true;
    full       = true;
    count      = wd_readback_plan_regions(false, damage, 2, 16, 4, 64, 64, 256, 256, regions, 1, &full);
    CHECK(count == 1 && !full);
    CHECK(regions[0].x == 0 && regions[0].y == 0 && regions[0].width == 192 && regions[0].height == 192);

    /* Inconsistent count/bitmap input is conservative rather than silently empty. */
    memset(damage, 0, sizeof(damage));
    full  = false;
    count = wd_readback_plan_regions(false, damage, 1, 16, 4, 64, 64, 256, 256, regions, 8, &full);
    CHECK(count == 1 && full);
    CHECK(regions[0].x == 0 && regions[0].y == 0 && regions[0].width == 256 && regions[0].height == 256);

    /* Invalid arguments do not mutate the caller's full-readback state. */
    full = true;
    CHECK(wd_readback_plan_regions(false, damage, 1, 16, 4, 64, 64, 256, 256, NULL, 8, &full) == 0);
    CHECK(full);
    CHECK(wd_readback_plan_regions(false, damage, 1, 16, 4, 64, 64, 0, 256, regions, 8, &full) == 0);
    CHECK(full);

    /* Only damaged pixels exist in scratch. Compare with a full reference frame. */
    uint32_t live[15] = {0}, scratch[15], reference[15] = {0};
    for (unsigned i = 0; i < 15; ++i)
        scratch[i] = i + 1;
    const struct wd_readback_region sparse[] = {{1, 0, 2, 2}, {4, 2, 1, 1}};
    reference[1] = 2;
    reference[2] = 3;
    reference[6] = 7;
    reference[7] = 8;
    reference[14] = 15;
    wd_readback_publish_regions(live, scratch, 5, sparse, 2);
    CHECK(memcmp(reference, live, sizeof(live)) == 0);

    return 0;
}
