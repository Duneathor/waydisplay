#include <SDL3/SDL.h>
#include <SDL3/SDL_main.h>
#include <stdio.h>
#ifdef WD_PERF_SHM
#include "live_shm.h"
#endif
#include <string.h>

int main(int argc, char** argv) {
    const char* requested = SDL_getenv("WAYDISPLAY_PERF_TONE");
    const bool tone = requested && strcmp(requested, "1") == 0;
    if (argc != 2 || (strcmp(argv[1], "motion") != 0 && strcmp(argv[1], "input") != 0)) {
        fprintf(stderr, "Usage: %s motion|input\n", argv[0]);
        return 2;
    }
    const bool motion = strcmp(argv[1], "motion") == 0;
    if (!SDL_Init(SDL_INIT_VIDEO | (tone ? SDL_INIT_AUDIO : 0))) {
        fprintf(stderr, "SDL_Init: %s\n", SDL_GetError());
        return 1;
    }
    const char*         rate     = SDL_getenv("WAYDISPLAY_WORKLOAD_FPS");
    SDL_Window*         window   = SDL_CreateWindow("WayDisplay benchmark", rate ? 1920 : 960, rate ? 1080 : 540, SDL_WINDOW_FULLSCREEN);
    const bool          direct   = rate && motion && SDL_getenv("WAYDISPLAY_WORKLOAD_SHM");
    SDL_Renderer*       renderer    = window && !direct ? SDL_CreateRenderer(window, SDL_SOFTWARE_RENDERER) : NULL;
    bool                initialized = renderer != NULL;
#ifdef WD_PERF_SHM
    if (direct && window)
        initialized = live_shm_init(window);
#else
    if (direct)
        SDL_SetError("The SHM workload requires wayland-client development files at build time");
#endif
    const SDL_AudioSpec spec = {SDL_AUDIO_F32, 1, 48000};
    SDL_AudioStream* audio = tone ? SDL_OpenAudioDeviceStream(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &spec, NULL, NULL) : NULL;
    bool running = initialized && (!tone || (audio && SDL_ResumeAudioStreamDevice(audio)));
    bool success = running;
    bool dirty = true;
    bool toggle = false;
    bool ready = false;
    const Uint64 origin = SDL_GetTicksNS();
    int                 previous_width = 0, previous_height = 0;
    const int           fps = rate ? SDL_atoi(rate) : 60;
    if (fps < 1 || fps > 240)
        return 2;
    const Uint64 step_ns       = SDL_NS_PER_SECOND / (unsigned)fps;
    Uint64 previous_step = 0;
    while (running) {
        SDL_Event event;
        while (SDL_PollEvent(&event)) {
            if (event.type == SDL_EVENT_QUIT) running = false;
            if (!motion && (event.type == SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED || event.type == SDL_EVENT_WINDOW_EXPOSED))
                dirty = true;
            if (event.type == SDL_EVENT_MOUSE_MOTION)
                fprintf(stderr, "perf-workload-pointer\n");
            if (event.type == SDL_EVENT_KEY_DOWN && event.key.key == SDLK_SPACE && !event.key.repeat) {
                fprintf(stderr, "perf-workload-key\n");
                toggle = !toggle;
                dirty = true;
            }
        }
        if (!running) break;
        if (tone && SDL_GetAudioStreamQueued(audio) < (int)(sizeof(float) * 1920))
        {
            float samples[960];
            for (unsigned i = 0; i < 960; ++i)
                samples[i] = 0.15f * SDL_sinf((float)i * 2.0f * SDL_PI_F / 96.0f);
            if (!SDL_PutAudioStreamData(audio, samples, sizeof(samples)))
            {
                success = false;
                break;
            }
        }
        const Uint64 step = (SDL_GetTicksNS() - origin) / step_ns;
        if (dirty || (motion && step != previous_step)) {
#ifdef WD_PERF_SHM
            if (direct)
            {
                renderer = live_shm_acquire();
                if (!renderer)
                {
                    SDL_Delay(1);
                    continue;
                }
            }
#endif
            int width, height;
            if (!SDL_GetCurrentRenderOutputSize(renderer, &width, &height)) {
                success = false;
                break;
            }
            const float cell_width = (float)width / 16.0f;
            const float cell_height = (float)height / 9.0f;
            success = SDL_SetRenderDrawColor(renderer, 13, 21, 37, 255) && SDL_RenderClear(renderer);
            for (unsigned int y = 0; y < 9 && success; ++y) {
                for (unsigned int x = 0; x < 16 && success; ++x) {
                    const unsigned int phase = (unsigned int)(step % 256) * (motion ? 1u : 0u);
                    const Uint8 color = (Uint8)(x * 11 + y * 31 + phase * (1 + (x % 3)));
                    const SDL_FRect rect = {x * cell_width, y * cell_height, cell_width, cell_height};
                    success = SDL_SetRenderDrawColor(renderer, color, toggle ? 210 : 38, 255 - color, 255) &&
                              SDL_RenderFillRect(renderer, &rect);
                }
            }
#ifdef WD_PERF_SHM
            if (direct)
                success = success && live_shm_present(renderer);
            else
#endif
                success = success && SDL_RenderPresent(renderer);
            if (!success) break;
            if (ready && (width != previous_width || height != previous_height))
                fprintf(stderr, "perf-workload-size=%dx%d\n", width, height);
            previous_width  = width;
            previous_height = height;
            if (!ready) {
                fprintf(stderr, "perf-workload-ready size=%dx%d fps=%d source=%s\n", width, height, fps, direct ? "shm" : "sdl");
                ready = true;
            }
            dirty = false;
            if (rate)
                fprintf(stderr, "perf-workload-step=%llu ts=%llu\n", (unsigned long long)step, (unsigned long long)SDL_GetTicksNS());
            previous_step = step;
        }
        SDL_Delay(motion ? 1 : 8);
    }
    if (!success) fprintf(stderr, "perf-workload-error: %s\n", SDL_GetError());
    if (audio) SDL_DestroyAudioStream(audio);
#ifdef WD_PERF_SHM
    if (direct)
        live_shm_finish();
    else
#endif
        SDL_DestroyRenderer(renderer);
    SDL_DestroyWindow(window);
    SDL_Quit();
    return success ? 0 : 1;
}
