/* A normal resizable toplevel. Report keyboard delivery from inside each
 * application so the regression verifies real focus changes over the wire. */
#include <SDL3/SDL.h>
#include <stdio.h>
#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <stdlib.h>
#include <string.h>

static const unsigned char image[] = {137, 80, 78, 71, 13, 10, 26,  10, 0,   0,   0, 13, 73, 72, 68, 82, 0,  0,  0,   1,   0,  0,   0,
                                      1,   8,  4,  0,  0,  0,  181, 28, 12,  2,   0, 0,  0,  11, 73, 68, 65, 84, 120, 218, 99, 100, 248,
                                      15,  0,  1,  5,  1,  1,  39,  24, 227, 102, 0, 0,  0,  0,  73, 69, 78, 68, 174, 66,  96, 130};

static const void* SDLCALL png_source(void* opaque, const char* mime, size_t* size) {
    (void)opaque;
    if (strcmp(mime, "image/png"))
        return NULL;
    *size = sizeof(image);
    return image;
}

static int verify_clipboard(void) {
    if (!SDL_Init(SDL_INIT_VIDEO))
        return 2;
    SDL_Window* w = SDL_CreateWindow("clipboard reader", 10, 10, SDL_WINDOW_HIDDEN);
    // SDL's X11 driver learns the initial selection formats via X events.
    for (int i = 0; i < 20 && !SDL_HasClipboardData("image/png"); ++i)
    {
        SDL_PumpEvents();
        SDL_Delay(10);
    }
    size_t n     = 0;
    void*  bytes = SDL_GetClipboardData("image/png", &n);
    int    ok    = bytes && n == sizeof(image) && !memcmp(bytes, image, n);
    SDL_free(bytes);
    SDL_DestroyWindow(w);
    SDL_Quit();
    return ok ? 0 : 1;
}

static int overlay(const char* id) {
    Display* display = XOpenDisplay(NULL);
    if (!display)
        return 2;
    XImage* img = XGetImage(display, strtoul(id, NULL, 10), 14, 13, 390, 28, AllPlanes, ZPixmap);
    if (!img)
        return 2;
    unsigned labels = 0;
    for (int y = 0; y < img->height; ++y)
        for (int x = 0; x < img->width; ++x)
        {
            unsigned long pixel = XGetPixel(img, x, y);
            if ((pixel >> 16 & 255) > 165 && (pixel >> 16 & 255) < 210 && (pixel >> 8 & 255) > 230 && (pixel & 255) > 215)
                ++labels;
        }
    XDestroyImage(img);
    XCloseDisplay(display);
    return labels > 75 ? 0 : 1;
}

/* Sample a stretch of the active underline in the viewer, away from the
 * pointer and labels. Xvfb is always 24-bit TrueColor in this suite. */
static int underline(const char* id, int offset) {
    Display* display = XOpenDisplay(NULL);
    if (!display)
    {
        return 2;
    }
    XImage* row = XGetImage(display, strtoul(id, NULL, 10), offset, 595, 20, 1, AllPlanes, ZPixmap);
    if (!row)
    {
        return 2;
    }
    int cyan = 0;
    for (int x = 0; x < row->width; ++x)
    {
        unsigned long pixel = XGetPixel(row, x, 0);
        if ((pixel >> 16 & 255) < 115 && (pixel >> 8 & 255) > 175 && (pixel & 255) > 205)
        {
            ++cyan;
        }
    }
    XDestroyImage(row);
    XCloseDisplay(display);
    return cyan >= 16 ? 0 : 1;
}

int main(int argc, char** argv) {
    if (argc == 2 && !strcmp(argv[1], "--read-png"))
        return verify_clipboard();
    if (argc == 3 && !strcmp(argv[1], "--overlay"))
        return overlay(argv[2]);
    if (argc == 3)
    {
        return underline(argv[1], atoi(argv[2]));
    }
    FILE* sequence = fopen("sequence", "a+");
    if (!sequence)
    {
        return 1;
    }
    fseek(sequence, 0, SEEK_END);
    int index = (int)ftell(sequence);
    fputc('x', sequence);
    fclose(sequence);
    if (index >= 3)
    {
        return 1;
    }
    const char* labels[] = {"Terminal", "Text Editor", "File Manager"};
    if (index == 1 && getenv("TEST_XWAYLAND"))
    {
        SDL_SetHintWithPriority(SDL_HINT_VIDEO_DRIVER, "x11", SDL_HINT_OVERRIDE);
    }
    if (!SDL_Init(SDL_INIT_VIDEO))
    {
        goto error;
    }
    SDL_Window* window = SDL_CreateWindow(labels[index], 480, 330, SDL_WINDOW_RESIZABLE);
    if (!window)
    {
        goto error;
    }
    SDL_Surface* surface = SDL_GetWindowSurface(window);
    if (!surface || !SDL_FillSurfaceRect(surface, NULL, SDL_MapSurfaceRGB(surface, 48, 65 + index * 38, 102)) ||
        !SDL_UpdateWindowSurface(window))
    {
        goto error;
    }
    FILE* events = fopen("events", "a");
    if (!events)
    {
        return 1;
    }
    fprintf(events, "app%d %s %s\n", index, SDL_GetCurrentVideoDriver(), getenv("DBUS_SESSION_BUS_ADDRESS"));
    fflush(events);
    SDL_Event event;
    while (SDL_WaitEvent(&event))
    {
        if (event.type == SDL_EVENT_QUIT)
        {
            break;
        }
        if (event.type == SDL_EVENT_WINDOW_FOCUS_GAINED)
        {
            fprintf(events, "focus%d\n", index);
        }
        if (event.type == SDL_EVENT_KEY_DOWN && event.key.key == SDLK_SPACE)
        {
            fprintf(events, "key%d\n", index);
        }
        if (event.type == SDL_EVENT_KEY_DOWN && event.key.key == SDLK_V && (event.key.mod & SDL_KMOD_CTRL))
        {
            char* text = SDL_GetClipboardText();
            if (text && !strcmp(text, "vfive"))
                fprintf(events, "compose-ok\n");
            SDL_free(text);
        }
        if (event.type == SDL_EVENT_KEY_DOWN && event.key.key == SDLK_F8)
        {
            static const char* formats[] = {"image/png"};
            if (SDL_SetClipboardData(png_source, NULL, NULL, formats, 1))
                fprintf(events, "png-offered\n");
        }
        if (event.type == SDL_EVENT_KEY_DOWN && event.key.key == SDLK_TAB)
        {
            fprintf(events, "unexpected-tab\n");
        }
        fflush(events);
    }
    fclose(events);
    SDL_DestroyWindow(window);
    SDL_Quit();
    return 0;
error:
    fprintf(stderr, "desktop fixture: %s\n", SDL_GetError());
    return 1;
}
