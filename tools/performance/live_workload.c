#include <SDL3/SDL.h>
#include <SDL3/SDL_main.h>
#include <stdio.h>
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
    SDL_Window* window = SDL_CreateWindow("WayDisplay benchmark", 960, 540, SDL_WINDOW_FULLSCREEN);
    SDL_Renderer* renderer = window ? SDL_CreateRenderer(window, SDL_SOFTWARE_RENDERER) : NULL;
    const SDL_AudioSpec spec = {SDL_AUDIO_F32, 1, 48000};
    SDL_AudioStream* audio = tone ? SDL_OpenAudioDeviceStream(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &spec, NULL, NULL) : NULL;
    bool running = renderer != NULL && (!tone || (audio && SDL_ResumeAudioStreamDevice(audio)));
    bool success = running;
    bool dirty = true;
    bool toggle = false;
    bool ready = false;
    const Uint64 origin = SDL_GetTicksNS();
    const Uint64 step_ns = SDL_NS_PER_SECOND / 60;
    Uint64 previous_step = 0;
    while (running) {
        SDL_Event event;
        while (SDL_PollEvent(&event)) {
            if (event.type == SDL_EVENT_QUIT) running = false;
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
            if (!success || !SDL_RenderPresent(renderer)) {
                success = false;
                break;
            }
            if (!ready) {
                fprintf(stderr, "perf-workload-ready\n");
                ready = true;
            }
            dirty = false;
            previous_step = step;
        }
        SDL_Delay(motion ? 1 : 8);
    }
    if (!success) fprintf(stderr, "perf-workload-error: %s\n", SDL_GetError());
    if (audio) SDL_DestroyAudioStream(audio);
    SDL_DestroyRenderer(renderer);
    SDL_DestroyWindow(window);
    SDL_Quit();
    return success ? 0 : 1;
}
