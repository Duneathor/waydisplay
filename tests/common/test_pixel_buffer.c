#include "../test_check.h"
#include "wd_pixel_buffer.h"

static void check_fresh(const struct wd_pixel_buffer* buffer, size_t count) {
    WD_TEST_CHECK(buffer->pixels && buffer->capacity == count);
    WD_TEST_CHECK(buffer->pixels[0] == 0 && buffer->pixels[count - 1] == 0);
    buffer->pixels[count - 1] = UINT32_MAX;
}

int main(void) {
    struct wd_framebuffers frames = {0};
    struct wd_pixel_buffer snapshot = {0};
    const size_t small = 19u * 15u;
    const size_t large = 1921u * 1081u; /* Partial last page and multiple huge pages. */

    WD_TEST_CHECK(!wd_framebuffers_create(&frames, 0));
    WD_TEST_CHECK(!wd_framebuffers_create(&frames, SIZE_MAX));
    WD_TEST_CHECK(wd_framebuffers_create(&frames, large));
    check_fresh(&frames.live, large);
    check_fresh(&frames.shadow, large);
    check_fresh(&frames.readback, large);
    WD_TEST_CHECK(wd_pixel_buffer_reserve(&snapshot, small));
    check_fresh(&snapshot, small);

    uint32_t* original = snapshot.pixels;
    WD_TEST_CHECK(!wd_pixel_buffer_reserve(&snapshot, SIZE_MAX / sizeof(uint32_t) + 1));
    WD_TEST_CHECK(wd_pixel_buffer_reserve(&snapshot, small - 1));
    WD_TEST_CHECK(snapshot.pixels == original && snapshot.pixels[small - 1] == UINT32_MAX);
    WD_TEST_CHECK(wd_pixel_buffer_reserve(&snapshot, large + 1));
    check_fresh(&snapshot, large + 1);

    struct wd_pixel_buffer spare = frames.live;
    frames.live = snapshot;
    snapshot = spare;
    wd_framebuffers_release(&frames);
    WD_TEST_CHECK(snapshot.pixels[large - 1] == UINT32_MAX);
    WD_TEST_CHECK(!frames.live.pixels && !frames.readback.pixels && !frames.shadow.pixels);
    wd_pixel_buffer_release(&snapshot);
    WD_TEST_CHECK(!snapshot.pixels && !snapshot.mapped && snapshot.capacity == 0);
    wd_pixel_buffer_release(&snapshot);
    wd_framebuffers_release(&frames);
    return 0;
}
