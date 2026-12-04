#pragma once

#include <SDL3/SDL.h>

namespace waydisplay {

// The wire framebuffer is already composited XRGB8888. Its high byte is
// padding, not alpha, and may vary between compositor backends.
inline SDL_Texture* create_opaque_frame_texture(SDL_Renderer* renderer, int width, int height) {
    SDL_Texture* texture = SDL_CreateTexture(renderer, SDL_PIXELFORMAT_XRGB8888,
                                             SDL_TEXTUREACCESS_STREAMING, width, height);
    if (texture && !SDL_SetTextureBlendMode(texture, SDL_BLENDMODE_NONE))
    {
        SDL_DestroyTexture(texture);
        return nullptr;
    }
    return texture;
}

} // namespace waydisplay
