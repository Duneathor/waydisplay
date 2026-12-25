/* A normal resizable toplevel. Report keyboard delivery from inside each
 * application so the regression verifies real focus changes over the wire. */
#include <SDL3/SDL.h>
#include <stdio.h>
#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <stdlib.h>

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
