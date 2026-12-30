#define _POSIX_C_SOURCE 200809L
#include "wd_pixel_buffer.h"
#include "waydisplay/wd_time.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int main(void) {
    const char*  modes[]    = {"default", "base", "huge", "prefault"};
    const size_t sizes[][2] = {{1920, 1080}, {800, 600}, {3840, 2160}};
    puts("width,height,trial,mode,mapped,huge_advised,base_advised,prefaulted,allocate_us,first_write_us,copy_us,checksum");
    for (unsigned trial = 0; trial < 5; ++trial)
    {
        for (unsigned s = 0; s < 3; ++s)
        {
            for (unsigned i = 0; i < 4; ++i)
            {
                const char* mode = modes[(i + trial) % 4];
                if (setenv("WAYDISPLAY_MEMORY", mode, 1))
                    return 1;
                size_t                 count = sizes[s][0] * sizes[s][1], bytes = count * sizeof(uint32_t);
                struct wd_framebuffers b     = {0};
                const uint64_t         start = wd_now_ns();
                if (!wd_framebuffers_create(&b, count))
                    return 1;
                const uint64_t allocated = wd_now_ns();
                memset(b.live.pixels, 0x35, bytes);
                memset(b.readback.pixels, 0x5a, bytes);
                memset(b.shadow.pixels, 0, bytes);
                const uint64_t written = wd_now_ns();
                uint32_t       check   = 0;
                for (unsigned k = 0; k < 12; ++k)
                {
                    const uint32_t* src = k % 2 ? b.live.pixels : b.readback.pixels;
                    memcpy(b.shadow.pixels, src, bytes);
                    check += b.shadow.pixels[(k * 1009) % count];
                }
                const uint64_t copied = wd_now_ns();
                printf("%zu,%zu,%u,%s,%d,%d,%d,%d,%.3f,%.3f,%.3f,%u\n", sizes[s][0], sizes[s][1], trial, mode, b.live.mapped,
                       b.live.huge_advised, b.live.base_advised, b.live.prefaulted, (allocated - start) / 1000.,
                       (written - allocated) / 1000., (copied - written) / 12000., check);
                wd_framebuffers_release(&b);
            }
        }
    }
    return 0;
}
