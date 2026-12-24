#define _GNU_SOURCE
#include "wd_nvenc_prime.h"
#include "wd_cuda_driver.h"
#include "video_gpu_capture_policy.h"
#include "waydisplay/wd_config.h"
#include "waydisplay/wd_log.h"

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <dlfcn.h>
#include <drm_fourcc.h>
#include <fcntl.h>
#include <gbm.h>
#include <limits.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <unistd.h>

static const char conversion_ptx[] =
#include "nvenc_nv12.inc"
;

struct wd_nvenc_prime {
    int fd;
    struct gbm_device* gbm;
    EGLDisplay display;
    PFNEGLCREATEIMAGEKHRPROC create_image;
    PFNEGLDESTROYIMAGEKHRPROC destroy_image;
    bool modifiers;
    void* lib;
    struct wd_cuda_driver api;
    void* context;
    void* module;
    void* convert;
    AVBufferRef* frames;
};

static bool load_driver(struct wd_nvenc_prime* state) {
    state->lib = dlopen("libcuda.so.1", RTLD_NOW | RTLD_LOCAL);
    if (!state->lib)
        return false;
#define LOAD(name) do { \
    void* symbol = dlsym(state->lib, #name); \
    if (!symbol) return false; \
    memcpy(&state->api.name, &symbol, sizeof(symbol)); \
} while (0)
    LOAD(cuInit);
    LOAD(cuDeviceGetByPCIBusId);
    LOAD(cuCtxPushCurrent_v2);
    LOAD(cuCtxPopCurrent_v2);
    LOAD(cuCtxSynchronize);
    LOAD(cuModuleLoadData);
    LOAD(cuModuleGetFunction);
    LOAD(cuModuleUnload);
    LOAD(cuGraphicsEGLRegisterImage);
    LOAD(cuGraphicsResourceGetMappedEglFrame);
    LOAD(cuGraphicsUnregisterResource);
    LOAD(cuTexObjectCreate);
    LOAD(cuTexObjectDestroy);
    LOAD(cuLaunchKernel);
#undef LOAD
    return state->api.cuInit(0) == 0;
}

static bool open_display(struct wd_nvenc_prime* state) {
    /* Use an independent GBM device so eglTerminate never tears down wlroots. */
    PFNEGLGETPLATFORMDISPLAYEXTPROC get_display =
        (PFNEGLGETPLATFORMDISPLAYEXTPROC)eglGetProcAddress("eglGetPlatformDisplayEXT");
    state->create_image = (PFNEGLCREATEIMAGEKHRPROC)eglGetProcAddress("eglCreateImageKHR");
    state->destroy_image = (PFNEGLDESTROYIMAGEKHRPROC)eglGetProcAddress("eglDestroyImageKHR");
    state->gbm = gbm_create_device(state->fd);
    if (!state->gbm || !get_display || !state->create_image || !state->destroy_image)
        return false;
    state->display = get_display(EGL_PLATFORM_GBM_KHR, state->gbm, NULL);
    if (!state->display || !eglInitialize(state->display, NULL, NULL))
        return false;
    const char* extensions = eglQueryString(state->display, EGL_EXTENSIONS);
    if (!extensions || !strstr(extensions, "EGL_EXT_image_dma_buf_import"))
        return false;
    state->modifiers = strstr(extensions, "EGL_EXT_image_dma_buf_import_modifiers") != NULL;
    return true;
}

static bool open_pool(struct wd_nvenc_prime* state, int width, int height) {
    /* CUDA ordinals can change under CUDA_VISIBLE_DEVICES. Match PCI identity
     * before creating a context, never assume the renderer is CUDA device 0. */
    struct stat st;
    char path[96], physical[PATH_MAX], ordinal[24];
    if (fstat(state->fd, &st) != 0 || !S_ISCHR(st.st_mode))
        return false;
    snprintf(path, sizeof(path), "/sys/dev/char/%u:%u/device", major(st.st_rdev), minor(st.st_rdev));
    if (!realpath(path, physical))
        return false;
    const char* pci = strrchr(physical, '/');
    int device = -1;
    if (!pci || state->api.cuDeviceGetByPCIBusId(&device, pci + 1) != 0 || device < 0)
        return false;
    snprintf(ordinal, sizeof(ordinal), "%d", device);
    AVBufferRef* ref = NULL;
    if (av_hwdevice_ctx_create(&ref, AV_HWDEVICE_TYPE_CUDA, ordinal, NULL, 0) < 0)
        return false;
    AVHWDeviceContext* hw = (AVHWDeviceContext*)ref->data;
    /* AVCUDADeviceContext starts with CUcontext cuda_ctx. */
    if (hw->hwctx)
        memcpy(&state->context, hw->hwctx, sizeof(state->context));
    state->frames = av_hwframe_ctx_alloc(ref);
    av_buffer_unref(&ref);
    if (!state->frames || !state->context)
        return false;
    AVHWFramesContext* frames = (AVHWFramesContext*)state->frames->data;
    frames->format = AV_PIX_FMT_CUDA;
    frames->sw_format = AV_PIX_FMT_NV12;
    frames->width = width;
    frames->height = height;
    return av_hwframe_ctx_init(state->frames) >= 0;
}

struct wd_nvenc_prime* wd_nvenc_prime_create(const char* node, int width, int height) {
    if (!node || !*node || width <= 0 || height <= 0 || (width & 1) || (height & 1))
        return NULL;
    struct wd_nvenc_prime* state = calloc(1, sizeof(*state));
    if (!state)
        return NULL;
    state->fd = open(node, O_RDWR | O_CLOEXEC);
    if (state->fd >= 0 && load_driver(state) && open_pool(state, width, height) && open_display(state) &&
        !state->api.cuCtxPushCurrent_v2(state->context))
    {
        void* previous = NULL;
        const bool loaded = !state->api.cuModuleLoadData(&state->module, conversion_ptx) &&
                            !state->api.cuModuleGetFunction(&state->convert, state->module, "convert");
        if (!state->api.cuCtxPopCurrent_v2(&previous) && loaded)
            return state;
    }
    wd_nvenc_prime_destroy(state);
    return NULL;
}

AVBufferRef* wd_nvenc_prime_frames(struct wd_nvenc_prime* state) {
    return state->frames;
}

void wd_nvenc_prime_destroy(struct wd_nvenc_prime* state) {
    if (!state)
        return;
    if (state->module && !state->api.cuCtxPushCurrent_v2(state->context))
    {
        void* previous = NULL;
        state->api.cuModuleUnload(state->module);
        state->api.cuCtxPopCurrent_v2(&previous);
    }
    av_buffer_unref(&state->frames);
    if (state->display)
        eglTerminate(state->display);
    if (state->gbm)
        gbm_device_destroy(state->gbm);
    if (state->fd >= 0)
        close(state->fd);
    if (state->lib)
        dlclose(state->lib);
    free(state);
}

static EGLImageKHR import_image(struct wd_nvenc_prime* state, const struct wd_frame* frame) {
    const struct wd_frame_drm_plane* p = frame->data.drm.planes;
    if (p->stride > INT_MAX || p->offset > INT_MAX)
        return EGL_NO_IMAGE_KHR;
    EGLint attrs[] = {
        EGL_WIDTH, (EGLint)frame->width, EGL_HEIGHT, (EGLint)frame->height,
        EGL_LINUX_DRM_FOURCC_EXT, (EGLint)frame->fourcc,
        EGL_DMA_BUF_PLANE0_FD_EXT, p->fd, EGL_DMA_BUF_PLANE0_OFFSET_EXT, (EGLint)p->offset,
        EGL_DMA_BUF_PLANE0_PITCH_EXT, (EGLint)p->stride,
        EGL_DMA_BUF_PLANE0_MODIFIER_LO_EXT, (EGLint)p->modifier,
        EGL_DMA_BUF_PLANE0_MODIFIER_HI_EXT, (EGLint)(p->modifier >> 32), EGL_NONE
    };
    if (p->modifier == DRM_FORMAT_MOD_INVALID || !state->modifiers)
    {
        if (p->modifier != DRM_FORMAT_MOD_INVALID && p->modifier != DRM_FORMAT_MOD_LINEAR)
            return EGL_NO_IMAGE_KHR;
        attrs[12] = EGL_NONE;
    }
    return state->create_image(state->display, EGL_NO_CONTEXT, EGL_LINUX_DMA_BUF_EXT, NULL, attrs);
}

static bool convert_image(struct wd_nvenc_prime* state, const struct wd_cuda_image* img, AVFrame* frame) {
    if (img->count != 1 || img->channels != 4 || img->format != WD_CUDA_U8 || !img->plane[0] ||
        (img->color != WD_CUDA_ARGB && img->color != WD_CUDA_ABGR))
        return false;
    struct wd_cuda_resource res = {0};
    if (img->type == WD_CUDA_ARRAY)
        res.data.array = img->plane[0];
    else if (img->type == WD_CUDA_PITCH && img->pitch >= img->width * 4u)
    {
        res.type = WD_CUDA_RESOURCE_PITCH2D;
        res.data.linear.address = (uintptr_t)img->plane[0];
        res.data.linear.format = img->format;
        res.data.linear.channels = img->channels;
        res.data.linear.width = img->width;
        res.data.linear.height = img->height;
        res.data.linear.pitch = img->pitch;
    }
    else
        return false;

    const struct wd_cuda_texture desc = {.address = {WD_CUDA_CLAMP, WD_CUDA_CLAMP, WD_CUDA_CLAMP}, .flags = WD_CUDA_READ_INTEGER};
    uint64_t texture = 0;
    if (state->api.cuTexObjectCreate(&texture, &res, &desc, NULL))
        return false;
    unsigned rgba = img->color == WD_CUDA_ABGR;
    void* args[] = {&texture, &frame->data[0], &frame->data[1], &frame->linesize[0], &frame->linesize[1],
                    &frame->width, &frame->height, &rgba};
    /* Each 16x16 thread block writes 32x32 pixels directly into FFmpeg's
     * NV12 allocation. Complete reads before returning the swapchain buffer. */
    const bool ok = !state->api.cuLaunchKernel(state->convert, (frame->width + 31u) / 32u, (frame->height + 31u) / 32u,
                                               1, 16, 16, 1, 0, NULL, args, NULL) && !state->api.cuCtxSynchronize();
    state->api.cuTexObjectDestroy(texture);
    return ok;
}

bool wd_nvenc_prime_convert(struct wd_nvenc_prime* state, const struct wd_frame* input, AVFrame* output) {
    if (!state || !input || !output ||
        wd_video_gpu_capture_frame_eligibility(input, input->width, input->height) != WD_GPU_CAPTURE_ELIGIBLE)
        return false;
    const AVHWFramesContext* pool = (const AVHWFramesContext*)state->frames->data;
    if ((int)((input->width + 1u) & ~1u) != pool->width || (int)((input->height + 1u) & ~1u) != pool->height)
        return false;
    if (input->data.drm.acquire_fence_fd >= 0)
    {
        if (!wd_frame_wait_acquire(input, WD_CAPTURE_FENCE_TIMEOUT_MS))
            return false;
    }
    else
    {
        /* With implicit sync, wait for the DMA-BUF's outstanding writer. */
        struct pollfd fd = {.fd = input->data.drm.planes[0].fd, .events = POLLIN};
        if (poll(&fd, 1, WD_CAPTURE_FENCE_TIMEOUT_MS) != 1 || fd.revents != POLLIN)
            return false;
    }
    av_frame_unref(output);
    if (av_hwframe_get_buffer(state->frames, output, 0) < 0 || !output->data[0] || !output->data[1] ||
        output->linesize[0] < pool->width || output->linesize[1] < pool->width)
        return false;
    EGLImageKHR image = import_image(state, input);
    if (!image)
    {
        WD_LOG_WARN("NVENC EGL import rejected fourcc=0x%x modifier=0x%llx", input->fourcc,
                    (unsigned long long)input->data.drm.planes[0].modifier);
        return false;
    }
    bool ok = false;
    if (!state->api.cuCtxPushCurrent_v2(state->context))
    {
        void* handle = NULL;
        void* previous = NULL;
        struct wd_cuda_image mapped = {0};
        const int rc = state->api.cuGraphicsEGLRegisterImage(&handle, image, WD_CUDA_READ_ONLY);
        if (!rc)
        {
            ok = !state->api.cuGraphicsResourceGetMappedEglFrame(&mapped, handle, 0, 0) &&
                 mapped.width == input->width && mapped.height == input->height && convert_image(state, &mapped, output);
            if (!ok)
                WD_LOG_WARN("NVENC CUDA conversion failed type=%u color=%u channels=%u size=%ux%u",
                            mapped.type, mapped.color, mapped.channels, mapped.width, mapped.height);
            if (state->api.cuGraphicsUnregisterResource(handle))
                ok = false;
        }
        else
        {
            WD_LOG_WARN("NVENC CUDA EGL registration failed rc=%d", rc);
        }
        if (state->api.cuCtxPopCurrent_v2(&previous))
            ok = false;
    }
    state->destroy_image(state->display, image);
    return ok;
}
