#pragma once
#include <SDL3/SDL.h>

bool          live_shm_init(SDL_Window* window);
SDL_Renderer* live_shm_acquire(void);
bool          live_shm_present(SDL_Renderer* renderer);
void          live_shm_finish(void);
