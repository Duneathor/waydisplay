// The compute benchmark keeps SDL input and the same software draw calls,
// but bypasses the GL blit used by SDL window surfaces on headless Wayland.
#define _GNU_SOURCE
#include "live_shm.h"

#include <errno.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>
#include <wayland-client.h>

enum { WIDTH = 1920, HEIGHT = 1080, STRIDE = WIDTH * 4, BYTES = HEIGHT * STRIDE, SLOTS = 3 };

struct slot {
    struct wl_buffer* buffer;
    SDL_Surface*      surface;
    SDL_Renderer*     renderer;
    bool              busy;
};
static struct slot        slots[SLOTS];
static struct wl_display* display;
static struct wl_surface* surface;
static struct wl_shm*     shm;
static void*              pixels = MAP_FAILED;

static void released(void* data, struct wl_buffer* buffer) {
    (void)buffer;
    ((struct slot*)data)->busy = false;
}

static void bind_shm(void* data, struct wl_registry* registry, uint32_t name, const char* interface, uint32_t version) {
    (void)data;
    (void)version;
    if (!shm && strcmp(interface, wl_shm_interface.name) == 0)
        shm = wl_registry_bind(registry, name, &wl_shm_interface, 1);
}

static void removed(void* data, struct wl_registry* registry, uint32_t name) {
    (void)data;
    (void)registry;
    (void)name;
}

bool live_shm_init(SDL_Window* window) {
    static const struct wl_registry_listener registry_events = {bind_shm, removed};
    static const struct wl_buffer_listener   buffer_events   = {released};
    if (!SDL_SyncWindow(window))
        return false;
    SDL_PropertiesID props = SDL_GetWindowProperties(window);
    display                = SDL_GetPointerProperty(props, SDL_PROP_WINDOW_WAYLAND_DISPLAY_POINTER, NULL);
    surface                = SDL_GetPointerProperty(props, SDL_PROP_WINDOW_WAYLAND_SURFACE_POINTER, NULL);
    int w, h;
    if (!display || !surface || !SDL_GetWindowSizeInPixels(window, &w, &h) || w != WIDTH || h != HEIGHT)
        return SDL_SetError("SHM workload requires a 1920x1080 Wayland window");
    struct wl_registry* registry = wl_display_get_registry(display);
    if (!registry)
        return false;
    wl_registry_add_listener(registry, &registry_events, NULL);
    const int sync = wl_display_roundtrip(display);
    wl_registry_destroy(registry);
    if (sync < 0 || !shm)
        return SDL_SetError("Wayland shared memory unavailable");
    const int fd = memfd_create("waydisplay-perf", MFD_CLOEXEC);
    if (fd < 0)
        return false;
    if (ftruncate(fd, BYTES * SLOTS) == 0)
        pixels = mmap(NULL, BYTES * SLOTS, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    struct wl_shm_pool* pool = pixels == MAP_FAILED ? NULL : wl_shm_create_pool(shm, fd, BYTES * SLOTS);
    close(fd);
    if (!pool)
        return false;
    bool ok = true;
    for (int i = 0; i < SLOTS && ok; ++i)
    {
        struct slot* slot = &slots[i];
        slot->buffer      = wl_shm_pool_create_buffer(pool, i * BYTES, WIDTH, HEIGHT, STRIDE, WL_SHM_FORMAT_XRGB8888);
        slot->surface     = SDL_CreateSurfaceFrom(WIDTH, HEIGHT, SDL_PIXELFORMAT_XRGB8888, (Uint8*)pixels + i * BYTES, STRIDE);
        slot->renderer    = slot->surface ? SDL_CreateSoftwareRenderer(slot->surface) : NULL;
        ok                = slot->renderer && slot->buffer && wl_buffer_add_listener(slot->buffer, &buffer_events, slot) == 0;
    }
    wl_shm_pool_destroy(pool);
    return ok;
}

SDL_Renderer* live_shm_acquire(void) {
    for (int i = 0; i < SLOTS; ++i)
        if (!slots[i].busy)
            return slots[i].renderer;
    return NULL;
}

bool live_shm_present(SDL_Renderer* renderer) {
    if (!SDL_FlushRenderer(renderer))
        return false;
    for (int i = 0; i < SLOTS; ++i)
    {
        if (slots[i].renderer == renderer && !slots[i].busy)
        {
            slots[i].busy = true;
            wl_surface_attach(surface, slots[i].buffer, 0, 0);
            wl_surface_damage(surface, 0, 0, WIDTH, HEIGHT);
            wl_surface_commit(surface);
            return wl_display_flush(display) >= 0 || errno == EAGAIN;
        }
    }
    return false;
}

void live_shm_finish(void) {
    for (int i = 0; i < SLOTS; ++i)
    {
        if (slots[i].renderer)
            SDL_DestroyRenderer(slots[i].renderer);
        if (slots[i].surface)
            SDL_DestroySurface(slots[i].surface);
        if (slots[i].buffer)
            wl_buffer_destroy(slots[i].buffer);
    }
    if (shm)
        wl_shm_destroy(shm);
    if (pixels != MAP_FAILED)
        munmap(pixels, BYTES * SLOTS);
}
