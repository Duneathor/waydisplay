#include "../test_check.h"
#include "wd_nvenc_prime.h"
#include "wd_video_encoder.h"

#include <fcntl.h>
#include <gbm.h>
#include <string.h>
#include <unistd.h>

/* The production conversion never downloads frames. Read back just this
 * fixture to catch swapped channels, flipped rows, bad strides and padding. */
enum { WIDTH = 321, HEIGHT = 257 };
static const uint32_t colors[] = {0xffff0000u, 0xff00ff00u, 0xff0000ffu, 0xffffffffu};
static const uint8_t yuv[][3] = {{82,90,240}, {144,54,34}, {41,240,110}, {235,128,128}};

static unsigned quadrant(unsigned x, unsigned y) {
    return (unsigned)(x >= 160) + 2u * (unsigned)(y >= 128);
}

int main(void) {
    const char* node = getenv("WLR_RENDER_DRM_DEVICE");
    if (!node || !*node)
    {
        fprintf(stderr, "SKIP: set WLR_RENDER_DRM_DEVICE to the NVIDIA render node\n");
        return 77;
    }
    struct wd_nvenc_prime* state = wd_nvenc_prime_create(node, WIDTH + 1, HEIGHT + 1);
    if (!state)
    {
        fprintf(stderr, "SKIP: no matching CUDA/EGL device\n");
        return 77;
    }
    const int fd = open(node, O_RDWR | O_CLOEXEC);
    WD_TEST_CHECK(fd >= 0);
    struct gbm_device* dev = gbm_create_device(fd);
    WD_TEST_CHECK(dev);
    struct gbm_bo* bo = gbm_bo_create(dev, WIDTH, HEIGHT, GBM_FORMAT_XRGB8888, GBM_BO_USE_RENDERING | GBM_BO_USE_LINEAR);
    uint32_t stride = 0;
    void* map = NULL;
    uint8_t* pixels = bo ? gbm_bo_map(bo, 0, 0, WIDTH, HEIGHT, GBM_BO_TRANSFER_WRITE, &stride, &map) : NULL;
    if (!pixels)
    {
        fprintf(stderr, "SKIP: no CPU-mappable linear GBM test surface\n");
        if (bo)
            gbm_bo_destroy(bo);
        gbm_device_destroy(dev);
        close(fd);
        wd_nvenc_prime_destroy(state);
        return 77;
    }
    for (unsigned y = 0; y < HEIGHT; ++y)
        for (unsigned x = 0; x < WIDTH; ++x)
            memcpy(pixels + y * stride + x * 4u, &colors[quadrant(x, y)], 4);
    gbm_bo_unmap(bo, map);
    struct wd_frame_drm_plane plane = {.fd = gbm_bo_get_fd(bo), .stride = gbm_bo_get_stride(bo),
                                       .offset = gbm_bo_get_offset(bo, 0), .modifier = gbm_bo_get_modifier(bo)};
    struct wd_frame input;
    wd_frame_init(&input);
    WD_TEST_CHECK(wd_frame_set_drm_prime_dup(&input, WIDTH, HEIGHT, GBM_FORMAT_XRGB8888, 1000000, &plane, 1));
    close(plane.fd);
    AVFrame* gpu = av_frame_alloc();
    AVFrame* cpu = av_frame_alloc();
    WD_TEST_CHECK(gpu && cpu);
    for (int i = 0; i < 3; ++i)
    {
        WD_TEST_CHECK(wd_nvenc_prime_convert(state, &input, gpu));
        WD_TEST_CHECK(av_hwframe_transfer_data(cpu, gpu, 0) >= 0 && cpu->format == AV_PIX_FMT_NV12);
        for (unsigned y = 0; y <= HEIGHT; ++y)
            for (unsigned x = 0; x <= WIDTH; ++x)
            {
                const uint8_t* expected = yuv[quadrant(x,y)];
                WD_TEST_CHECK(cpu->data[0][y * cpu->linesize[0] + x] == expected[0]);
                WD_TEST_CHECK(cpu->data[1][(y / 2) * cpu->linesize[1] + x] == expected[1 + x % 2]);
            }
        av_frame_unref(cpu);
    }
    av_frame_free(&gpu);
    av_frame_free(&cpu);
    wd_frame_reset(&input);
    gbm_bo_destroy(bo);
    gbm_device_destroy(dev);
    close(fd);
    wd_nvenc_prime_destroy(state);
    return 0;
}
