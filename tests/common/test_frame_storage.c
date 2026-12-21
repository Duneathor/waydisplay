#include "waydisplay/wd_frame.h"

#include <fcntl.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#define CHECK(x)                                                                                                                           \
    do                                                                                                                                     \
    {                                                                                                                                      \
        if (!(x))                                                                                                                          \
        {                                                                                                                                  \
            fprintf(stderr, "FAIL:%d: %s\n", __LINE__, #x);                                                                                \
            return 1;                                                                                                                      \
        }                                                                                                                                  \
    } while (0)

static void record_release(void* data, uint8_t* bytes, size_t size) {
    (void)bytes;
    (void)size;
    ++*(unsigned int*)data;
}

int main(void) {
    struct wd_frame frame;
    struct wd_frame clone;
    wd_frame_init(&frame);
    wd_frame_init(&clone);

    struct wd_buffer* pixels = wd_buffer_alloc(4u * 4u * 4u);
    CHECK(pixels != NULL);
    memset(wd_buffer_data(pixels), 0x5a, wd_buffer_size(pixels));
    CHECK(wd_frame_set_cpu_xrgb8888(&frame, pixels, 0, 4, 4, 16, 0x34325258u, 99));
    CHECK(!wd_frame_set_cpu_xrgb8888(&frame, pixels, 1, 3, 4, 16, 0x34325258u, 100));
    CHECK(frame.pts_usec == 99);
    CHECK(!wd_frame_set_cpu_xrgb8888(&frame, pixels, 0, 4, 4, 15, 0x34325258u, 101));
    CHECK(!wd_frame_set_cpu_xrgb8888(&frame, pixels, 4, 4, 4, 16, 0x34325258u, 102));
    CHECK(!wd_frame_set_cpu_xrgb8888(&frame, pixels, SIZE_MAX - 3, 1, 1, 4, 0x34325258u, 103));
    CHECK(!wd_frame_clone(&frame, &frame));
    CHECK(!wd_frame_wait_acquire(&frame, 0));
    CHECK(frame.pts_usec == 99 && wd_frame_cpu_data(&frame) == wd_buffer_const_data(pixels));
    wd_buffer_release(pixels);
    CHECK(wd_frame_valid(&frame));
    CHECK(wd_frame_cpu_data(&frame)[0] == 0x5a);
    CHECK(wd_frame_clone(&clone, &frame));
    wd_frame_reset(&frame);
    CHECK(wd_frame_valid(&clone));
    CHECK(wd_frame_cpu_data(&clone)[63] == 0x5a);
    wd_frame_reset(&clone);

    int pipefd[2];
    CHECK(pipe(pipefd) == 0);
    struct wd_frame_drm_plane plane = {.fd = pipefd[0], .stride = 256, .offset = 32, .modifier = 0x1122334455667788ull};
    CHECK(wd_frame_set_drm_prime_dup(&frame, 64, 32, 0x34325258u, 1234, &plane, 1));
    CHECK(wd_frame_wait_acquire(&frame, 0));
    // A second plane can fail after the first plane was duplicated. Keep
    // both the previously installed frame and the caller's descriptor alive.
    const int installed_fd = frame.data.drm.planes[0].fd;
    struct wd_frame_drm_plane planes[2] = {plane, plane};
    planes[1].stride = 0;
    CHECK(!wd_frame_set_drm_prime_dup(&frame, 64, 32, 0x34325258u, 2345, planes, 2));
    planes[1] = plane;
    planes[1].fd = INT_MAX;
    CHECK(!wd_frame_set_drm_prime_dup(&frame, 64, 32, 0x34325258u, 2345, planes, 2));
    CHECK(frame.pts_usec == 1234 && frame.data.drm.planes[0].fd == installed_fd);
    CHECK(fcntl(installed_fd, F_GETFD) >= 0 && fcntl(plane.fd, F_GETFD) >= 0);
    CHECK(wd_frame_cpu_data(&frame) == NULL && !wd_frame_wait_acquire(&frame, -1));
    int fence[2];
    CHECK(pipe(fence) == 0);
    frame.data.drm.acquire_fence_fd = fence[0];
    CHECK(!wd_frame_wait_acquire(&frame, 0));
    unsigned int releases = 0;
    frame.data.drm.lifetime = wd_buffer_wrap(NULL, 0, record_release, &releases);
    CHECK(frame.data.drm.lifetime != NULL);
    close(pipefd[0]);
    close(pipefd[1]);
    CHECK(wd_frame_valid(&frame));
    CHECK(frame.data.drm.planes[0].fd >= 0);
    CHECK((fcntl(frame.data.drm.planes[0].fd, F_GETFD) & FD_CLOEXEC) != 0);
    CHECK(wd_frame_clone(&clone, &frame));
    CHECK(clone.data.drm.planes[0].fd != frame.data.drm.planes[0].fd);
    wd_frame_reset(&frame);
    CHECK(wd_frame_valid(&clone));
    CHECK(releases == 0);
    CHECK(clone.data.drm.acquire_fence_fd != fence[0]);
    CHECK(fcntl(fence[0], F_GETFD) == -1);
    CHECK((fcntl(clone.data.drm.acquire_fence_fd, F_GETFD) & FD_CLOEXEC) != 0);
    CHECK(!wd_frame_wait_acquire(&clone, 0));
    CHECK(write(fence[1], "x", 1) == 1);
    CHECK(wd_frame_wait_acquire(&clone, 0));
    close(fence[1]);
    CHECK((fcntl(clone.data.drm.planes[0].fd, F_GETFD) & FD_CLOEXEC) != 0);
    wd_frame_reset(&clone);

    CHECK(releases == 1);
    CHECK(!wd_frame_valid(&clone));
    puts("wd_frame ownership: PASS");
    return 0;
}
