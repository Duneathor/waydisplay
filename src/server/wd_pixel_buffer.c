#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "wd_pixel_buffer.h"

#include <stdlib.h>
#include <sys/mman.h>
#include <unistd.h>

#define WD_THP_ALIGNMENT (2u * 1024u * 1024u)

/* Trim the reservation to whole base pages. Padding every persistent frame
 * to a huge page would retain unnecessary space, especially during resize. */
static void* map_aligned(size_t bytes) {
    const long page = sysconf(_SC_PAGESIZE);
    if (page <= 0 || WD_THP_ALIGNMENT % (size_t)page != 0 || bytes > SIZE_MAX - 2u * WD_THP_ALIGNMENT)
    {
        return MAP_FAILED;
    }
    const size_t span     = (bytes + (size_t)page - 1) / (size_t)page * (size_t)page;
    const size_t reserved = span + WD_THP_ALIGNMENT;
    unsigned char* base = mmap(NULL, reserved, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (base == MAP_FAILED)
    {
        return MAP_FAILED;
    }
    const size_t prefix = (-(uintptr_t)base) & (WD_THP_ALIGNMENT - 1u);
    unsigned char* aligned = base + prefix;
    if (prefix && munmap(base, prefix) != 0)
    {
        munmap(base, reserved);
        return MAP_FAILED;
    }
    if (munmap(aligned + span, reserved - prefix - span) != 0)
    {
        munmap(aligned, reserved - prefix);
        return MAP_FAILED;
    }
    return aligned;
}

static struct wd_pixel_buffer allocate_pixels(size_t pixels, bool prefault) {
    const size_t bytes     = pixels * sizeof(uint32_t);
    const size_t threshold = (size_t)WAYDISPLAY_SERVER_THP_MIN_MIB * 1024u * 1024u;
    const bool   huge      = threshold != 0 && bytes >= threshold;
    void*        data      = huge ? map_aligned(bytes) : MAP_FAILED;
    if (data == MAP_FAILED)
    {
        data = mmap(NULL, bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    }
    if (data == MAP_FAILED)
    {
        /* Never apply page advice to heap pages shared with other objects. */
        return (struct wd_pixel_buffer){.pixels = calloc(pixels, sizeof(uint32_t)), .capacity = pixels};
    }
    (void)madvise(data, bytes, MADV_DONTDUMP);
    if (huge)
    {
        (void)madvise(data, bytes, MADV_HUGEPAGE);
    }
#ifdef MADV_POPULATE_WRITE
    if (prefault)
    {
        (void)madvise(data, bytes, MADV_POPULATE_WRITE);
    }
#else
    (void)prefault;
#endif
    return (struct wd_pixel_buffer){.pixels = data, .capacity = pixels, .mapped = true};
}

void wd_pixel_buffer_release(struct wd_pixel_buffer* buffer) {
    if (buffer->mapped)
    {
        munmap(buffer->pixels, buffer->capacity * sizeof(*buffer->pixels));
    }
    else
    {
        free(buffer->pixels);
    }
    *buffer = (struct wd_pixel_buffer){0};
}

bool wd_pixel_buffer_reserve(struct wd_pixel_buffer* buffer, size_t pixels) {
    if (!pixels || pixels > SIZE_MAX / sizeof(uint32_t))
    {
        return false;
    }
    if (buffer->capacity >= pixels)
    {
        return true;
    }
    struct wd_pixel_buffer next = allocate_pixels(pixels, false);
    if (!next.pixels)
    {
        return false;
    }
    wd_pixel_buffer_release(buffer);
    *buffer = next;
    return true;
}

void wd_framebuffers_release(struct wd_framebuffers* buffers) {
    wd_pixel_buffer_release(&buffers->live);
    wd_pixel_buffer_release(&buffers->readback);
    wd_pixel_buffer_release(&buffers->shadow);
}

bool wd_framebuffers_create(struct wd_framebuffers* buffers, size_t pixels) {
    if (!pixels || pixels > SIZE_MAX / sizeof(uint32_t))
    {
        return false;
    }
    struct wd_framebuffers next = {0};
    next.live     = allocate_pixels(pixels, WAYDISPLAY_SERVER_PREFAULT);
    next.readback = allocate_pixels(pixels, WAYDISPLAY_SERVER_PREFAULT);
    next.shadow   = allocate_pixels(pixels, WAYDISPLAY_SERVER_PREFAULT);
    if (!next.live.pixels || !next.readback.pixels || !next.shadow.pixels)
    {
        wd_framebuffers_release(&next);
        return false;
    }
    *buffers = next;
    return true;
}
