#include "wd_readback_pixels.h"
#include "test_check.h"

#include <string.h>

#define CHECK WD_TEST_CHECK

static void test_layouts(void) {
    /* The high byte can be zero, alpha, or arbitrary padding. The already
     * composited RGB channels must survive without any alpha blending. */
    const uint32_t rgb[] = {0x00123456u, 0x80112233u, 0xffabcdefu, 0x0100ff00u};
    const uint32_t bgr[] = {0x00563412u, 0x80332211u, 0xffefcdabu, 0x0100ff00u};
    const uint32_t expected[] = {0xff123456u, 0xff112233u, 0xffabcdefu, 0xff00ff00u};
    uint32_t output[4];
    CHECK(wd_readback_copy_pixels(output, sizeof(output), 2, 2, rgb, 8, 2, 2, WD_READBACK_RGB8888));
    CHECK(memcmp(output, expected, sizeof(expected)) == 0);
    CHECK(wd_readback_copy_pixels(output, sizeof(output), 2, 2, bgr, 8, 2, 2, WD_READBACK_BGR8888));
    CHECK(memcmp(output, expected, sizeof(expected)) == 0);
}

static void test_stride_and_clipping(void) {
    const uint32_t pixels[] = {0x00112233u, 0x80445566u, 0x01778899u, 0xffaabbccu};
    /* Deliberately unaligned source and rows. Padding must never be copied. */
    uint8_t storage[23];
    memset(storage, 0xd7, sizeof(storage));
    memcpy(storage + 1, pixels, 8);
    memcpy(storage + 12, pixels + 2, 8);
    uint8_t original[sizeof(storage)];
    memcpy(original, storage, sizeof(storage));
    uint32_t guarded[11];
    for (size_t i = 0; i < 11; ++i)
        guarded[i] = 0xdeadbeefu;
    const uint32_t expected[] = {
        0xff112233u, 0xff445566u, 0xff000000u,
        0xff778899u, 0xffaabbccu, 0xff000000u,
        0xff000000u, 0xff000000u, 0xff000000u,
    };
    CHECK(wd_readback_copy_pixels(guarded + 1, sizeof(expected), 3, 3,
                                  storage + 1, 11, 2, 2, WD_READBACK_RGB8888));
    CHECK(memcmp(guarded + 1, expected, sizeof(expected)) == 0);
    CHECK(guarded[0] == 0xdeadbeefu && guarded[10] == 0xdeadbeefu);
    CHECK(memcmp(storage, original, sizeof(storage)) == 0);

    /* Crop both source dimensions, then crop just one axis at a time. */
    CHECK(wd_readback_copy_pixels(guarded + 1, 4, 1, 1, storage + 1, 11, 2, 2, WD_READBACK_RGB8888));
    CHECK(guarded[1] == 0xff112233u && guarded[2] == 0xff445566u);
    CHECK(wd_readback_copy_pixels(guarded + 1, 12, 1, 3, storage + 1, 11, 2, 2, WD_READBACK_BGR8888));
    CHECK(guarded[1] == 0xff332211u && guarded[2] == 0xff998877u && guarded[3] == 0xff000000u);
    CHECK(wd_readback_copy_pixels(guarded + 1, 12, 3, 1, storage + 1, 11, 2, 2, WD_READBACK_RGB8888));
    CHECK(guarded[1] == 0xff112233u && guarded[2] == 0xff445566u && guarded[3] == 0xff000000u);
    CHECK(guarded[0] == 0xdeadbeefu && guarded[10] == 0xdeadbeefu);
}

static void test_rejected_inputs(void) {
    const uint32_t source[4] = {1, 2, 3, 4};
    uint32_t output[4] = {5, 6, 7, 8};
    const uint32_t original[4] = {5, 6, 7, 8};
    CHECK(!wd_readback_copy_pixels(output, sizeof(output), 2, 2, source, 8, 2, 2,
                                   (enum wd_readback_pixel_layout)99));
    CHECK(!wd_readback_copy_pixels(output, sizeof(output), 2, 2, source, 7, 2, 2, WD_READBACK_RGB8888));
    CHECK(!wd_readback_copy_pixels(output, sizeof(output), 1, 2, source, 4, 2, 2, WD_READBACK_RGB8888));
    CHECK(!wd_readback_copy_pixels(output, sizeof(output) - 1, 2, 2, source, 8, 2, 2, WD_READBACK_RGB8888));
    CHECK(!wd_readback_copy_pixels(output, sizeof(output), 0, 2, source, 8, 2, 2, WD_READBACK_RGB8888));
    CHECK(!wd_readback_copy_pixels(output, sizeof(output), 2, 0, source, 8, 2, 2, WD_READBACK_RGB8888));
    CHECK(!wd_readback_copy_pixels(output, sizeof(output), 2, 2, source, 8, -1, 2, WD_READBACK_RGB8888));
    CHECK(!wd_readback_copy_pixels(output, sizeof(output), 2, 2, source, 8, 2, 0, WD_READBACK_RGB8888));
    CHECK(!wd_readback_copy_pixels(output, sizeof(output), 2, 2, NULL, 8, 2, 2, WD_READBACK_RGB8888));
    CHECK(!wd_readback_copy_pixels(NULL, sizeof(output), 2, 2, source, 8, 2, 2, WD_READBACK_RGB8888));
    CHECK(!wd_readback_copy_pixels(output, sizeof(output), 2, 2, source, SIZE_MAX, 2, 2, WD_READBACK_RGB8888));
    CHECK(!wd_readback_copy_pixels(output, SIZE_MAX, UINT32_MAX, UINT32_MAX, source, 8, 2, 2, WD_READBACK_RGB8888));
    CHECK(memcmp(output, original, sizeof(output)) == 0);
}

static void test_texture_region_normalization(void) {
    /* The hardware texture path normalizes just the updated spans. */
    uint32_t pixels[] = {0x00123456u, 0x80112233u, 0x01abcdefu, 0x00445566u};
    wd_readback_normalize_pixels(pixels + 1, 2);
    CHECK(pixels[0] == 0x00123456u && pixels[1] == 0xff112233u);
    CHECK(pixels[2] == 0xffabcdefu && pixels[3] == 0x00445566u);
    wd_readback_clear_pixels(pixels + 1, 2);
    CHECK(pixels[0] == 0x00123456u && pixels[1] == 0xff000000u);
    CHECK(pixels[2] == 0xff000000u && pixels[3] == 0x00445566u);
}

int main(void) {
    test_layouts();
    test_stride_and_clipping();
    test_rejected_inputs();
    test_texture_region_normalization();
    return 0;
}
