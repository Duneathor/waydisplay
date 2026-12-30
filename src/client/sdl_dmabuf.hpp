#pragma once

#include "video_decoder.hpp"
#include <SDL3/SDL.h>
#include <memory>
#include <cstring>
#include <cstdlib>
#ifdef WD_DMABUF_VIEW
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES2/gl2.h>
#include <GLES2/gl2ext.h>
#include <drm_fourcc.h>
#endif

namespace waydisplay {
using OwnedVideoTexture = std::unique_ptr<SDL_Texture, decltype(&SDL_DestroyTexture)>;

#ifdef WD_DMABUF_VIEW
inline bool dmabuf_requested() {
    const char* value = std::getenv("WAYDISPLAY_DMABUF");
    return value && !std::strcmp(value, "1");
}

inline bool dmabuf_supported(SDL_Renderer* renderer) {
    const char* name = renderer ? SDL_GetRendererName(renderer) : nullptr;
    if (!name || !dmabuf_requested() || std::strcmp(name, "opengles2"))
        return false;
    EGLDisplay d = eglGetCurrentDisplay();
    if (d == EGL_NO_DISPLAY || eglGetCurrentContext() == EGL_NO_CONTEXT)
        return false;
    const char* extensions = eglQueryString(d, EGL_EXTENSIONS);
    if (!extensions || !std::strstr(extensions, "EGL_EXT_image_dma_buf_import_modifiers") ||
        !SDL_GL_ExtensionSupported("GL_OES_EGL_image_external"))
        return false;
    OwnedVideoTexture probe(SDL_CreateTexture(renderer, SDL_PIXELFORMAT_EXTERNAL_OES, SDL_TEXTUREACCESS_STATIC, 16, 16),
                            SDL_DestroyTexture);
    return probe && SDL_GetNumberProperty(SDL_GetTextureProperties(probe.get()), SDL_PROP_TEXTURE_OPENGLES2_TEXTURE_TARGET_NUMBER, 0) ==
                        GL_TEXTURE_EXTERNAL_OES;
}

inline void SDLCALL release_dma_surface(void*, void* value) {
    // Keep the VA surface out of the decoder pool until the last submitted draw finishes.
    if (eglGetCurrentContext() != EGL_NO_CONTEXT)
        glFinish();
    delete static_cast<std::shared_ptr<void>*>(value);
}

inline SDL_Texture* import_dmabuf(SDL_Renderer* renderer, const ClientVideoFrameBuffer& frame) {
    if (!frame.gpu_valid() || !frame.hardware_surface || frame.gpu_frame.fourcc != DRM_FORMAT_NV12 ||
        frame.gpu_frame.data.drm.plane_count != 2 || !SDL_FlushRenderer(renderer))
        return nullptr;
    const auto create  = reinterpret_cast<PFNEGLCREATEIMAGEKHRPROC>(eglGetProcAddress("eglCreateImageKHR"));
    const auto destroy = reinterpret_cast<PFNEGLDESTROYIMAGEKHRPROC>(eglGetProcAddress("eglDestroyImageKHR"));
    const auto bind    = reinterpret_cast<PFNGLEGLIMAGETARGETTEXTURE2DOESPROC>(eglGetProcAddress("glEGLImageTargetTexture2DOES"));
    EGLDisplay display = eglGetCurrentDisplay();
    if (!create || !destroy || !bind || display == EGL_NO_DISPLAY)
        return nullptr;
    EGLint attrs[32] = {EGL_WIDTH,
                        int(frame.width),
                        EGL_HEIGHT,
                        int(frame.height),
                        EGL_LINUX_DRM_FOURCC_EXT,
                        DRM_FORMAT_NV12,
                        EGL_YUV_COLOR_SPACE_HINT_EXT,
                        frame.bt709 ? EGL_ITU_REC709_EXT : EGL_ITU_REC601_EXT,
                        EGL_SAMPLE_RANGE_HINT_EXT,
                        frame.full_range ? EGL_YUV_FULL_RANGE_EXT : EGL_YUV_NARROW_RANGE_EXT};
    int    j         = 10;
    for (int i = 0; i < 2; i++)
    {
        const auto& p = frame.gpu_frame.data.drm.planes[i];
        if (p.offset > INT32_MAX || p.stride > INT32_MAX)
            return nullptr;
        attrs[j++] = EGL_DMA_BUF_PLANE0_FD_EXT + 3 * i;
        attrs[j++] = p.fd;
        attrs[j++] = EGL_DMA_BUF_PLANE0_OFFSET_EXT + 3 * i;
        attrs[j++] = int(p.offset);
        attrs[j++] = EGL_DMA_BUF_PLANE0_PITCH_EXT + 3 * i;
        attrs[j++] = int(p.stride);
        if (p.modifier != DRM_FORMAT_MOD_INVALID)
        {
            attrs[j++] = EGL_DMA_BUF_PLANE0_MODIFIER_LO_EXT + 2 * i;
            attrs[j++] = EGLint(p.modifier);
            attrs[j++] = EGL_DMA_BUF_PLANE0_MODIFIER_HI_EXT + 2 * i;
            attrs[j++] = EGLint(p.modifier >> 32);
        }
    }
    attrs[j] = EGL_NONE;
    OwnedVideoTexture texture(
        SDL_CreateTexture(renderer, SDL_PIXELFORMAT_EXTERNAL_OES, SDL_TEXTUREACCESS_STATIC, int(frame.width), int(frame.height)),
        SDL_DestroyTexture);
    if (!texture)
        return nullptr;
    auto       props = SDL_GetTextureProperties(texture.get());
    const auto id    = GLuint(SDL_GetNumberProperty(props, SDL_PROP_TEXTURE_OPENGLES2_TEXTURE_NUMBER, 0));
    if (!id || SDL_GetNumberProperty(props, SDL_PROP_TEXTURE_OPENGLES2_TEXTURE_TARGET_NUMBER, 0) != GL_TEXTURE_EXTERNAL_OES)
        return nullptr;
    auto image = create(display, EGL_NO_CONTEXT, EGL_LINUX_DMA_BUF_EXT, nullptr, attrs);
    if (image == EGL_NO_IMAGE_KHR)
        return nullptr;
    GLint previous = 0;
    glGetIntegerv(GL_TEXTURE_BINDING_EXTERNAL_OES, &previous);
    glBindTexture(GL_TEXTURE_EXTERNAL_OES, id);
    bind(GL_TEXTURE_EXTERNAL_OES, image);
    bool ok = glGetError() == GL_NO_ERROR;
    glBindTexture(GL_TEXTURE_EXTERNAL_OES, GLuint(previous));
    destroy(display, image);
    if (!ok)
        return nullptr;
    auto* hold = new (std::nothrow) std::shared_ptr<void>(frame.hardware_surface);
    if (!hold || !SDL_SetPointerPropertyWithCleanup(props, "waydisplay.surface", hold, release_dma_surface, nullptr))
        return nullptr;
    return texture.release();
}
#else
inline bool dmabuf_requested() {
    return false;
}
inline bool dmabuf_supported(SDL_Renderer*) {
    return false;
}
inline SDL_Texture* import_dmabuf(SDL_Renderer*, const ClientVideoFrameBuffer&) {
    return nullptr;
}
#endif
} // namespace waydisplay
