#pragma once

#include "waydisplay/wd_branch.h"
#include <SDL3/SDL.h>
#include <cstdint>
#include <cstring>

namespace waydisplay {

// SDL returns a pointer to the first pixel of the locked region. Its row
// pitch may include padding or the rest of the surrounding texture.
inline bool copy_frame_region(void* pixels, int pitch, const uint32_t* frame, uint32_t width, uint32_t height, const SDL_Rect& rect) {
    if (WD_UNLIKELY(!pixels || !frame || pitch <= 0 || rect.x < 0 || rect.y < 0 || rect.w <= 0 || rect.h <= 0 ||
                    static_cast<uint64_t>(rect.x) + rect.w > width || static_cast<uint64_t>(rect.y) + rect.h > height ||
                    static_cast<size_t>(rect.w) * sizeof(uint32_t) > static_cast<size_t>(pitch)))
        return false;

    const auto* source = frame + static_cast<size_t>(rect.y) * width + rect.x;
    const size_t row_bytes = static_cast<size_t>(rect.w) * sizeof(uint32_t);
    if (WD_LIKELY(static_cast<uint32_t>(rect.w) == width && static_cast<size_t>(pitch) == row_bytes))
    {
        std::memcpy(pixels, source, row_bytes * rect.h);
        return true;
    }
    auto* destination = static_cast<uint8_t*>(pixels);
    for (int y = 0; y < rect.h; ++y)
        std::memcpy(destination + static_cast<size_t>(y) * pitch, source + static_cast<size_t>(y) * width, row_bytes);
    return true;
}

// The wire framebuffer is already composited XRGB8888. Its high byte is
// padding, not alpha, and may vary between compositor backends.
inline SDL_Texture* create_opaque_frame_texture(SDL_Renderer* renderer, int width, int height) {
    SDL_Texture* texture = SDL_CreateTexture(renderer, SDL_PIXELFORMAT_XRGB8888, SDL_TEXTUREACCESS_STREAMING, width, height);
    if (texture && !SDL_SetTextureBlendMode(texture, SDL_BLENDMODE_NONE))
    {
        SDL_DestroyTexture(texture);
        return nullptr;
    }
    return texture;
}

} // namespace waydisplay
