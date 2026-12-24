#pragma once

#include <stddef.h>
#include <stdint.h>

/* Linux 64-bit CUDA Driver API ABI subset. Keep the CUDA SDK optional, as
 * with FFmpeg's own runtime loader. No CUDA runtime or SDK code is linked.
 * These layouts match CUeglFrame_v1, CUDA_RESOURCE_DESC_v1 and
 * CUDA_TEXTURE_DESC_v1. Opaque CUDA handles are pointers except CUtexObject. */
struct wd_cuda_image {
    void* plane[3];
    unsigned width, height, depth, pitch, count, channels, type, color, format;
};

struct wd_cuda_resource {
    unsigned type;
    union {
        void* array;
        struct {
            uint64_t address;
            unsigned format, channels;
            size_t width, height, pitch;
        } linear;
        int reserved[32];
    } data;
    unsigned flags;
};

struct wd_cuda_texture {
    unsigned address[3], filter, flags;
    unsigned unused[21];
};

_Static_assert(sizeof(struct wd_cuda_image) == 64 && offsetof(struct wd_cuda_image, type) == 48, "CUeglFrame ABI");
_Static_assert(sizeof(struct wd_cuda_resource) == 144 && offsetof(struct wd_cuda_resource, flags) == 136, "CUDA_RESOURCE_DESC ABI");
_Static_assert(sizeof(struct wd_cuda_texture) == 104, "CUDA_TEXTURE_DESC ABI");

enum {
    WD_CUDA_ARRAY = 0, WD_CUDA_PITCH = 1, WD_CUDA_U8 = 1,
    WD_CUDA_ARGB = 6, WD_CUDA_ABGR = 14, WD_CUDA_RESOURCE_PITCH2D = 3,
    WD_CUDA_READ_ONLY = 1, WD_CUDA_CLAMP = 1, WD_CUDA_READ_INTEGER = 1,
};

struct wd_cuda_driver {
    int (*cuInit)(unsigned);
    int (*cuDeviceGetByPCIBusId)(int*, const char*);
    int (*cuCtxPushCurrent_v2)(void*);
    int (*cuCtxPopCurrent_v2)(void**);
    int (*cuCtxSynchronize)(void);
    int (*cuModuleLoadData)(void**, const void*);
    int (*cuModuleGetFunction)(void**, void*, const char*);
    int (*cuModuleUnload)(void*);
    int (*cuGraphicsEGLRegisterImage)(void**, void*, unsigned);
    int (*cuGraphicsResourceGetMappedEglFrame)(struct wd_cuda_image*, void*, unsigned, unsigned);
    int (*cuGraphicsUnregisterResource)(void*);
    int (*cuTexObjectCreate)(uint64_t*, const struct wd_cuda_resource*, const struct wd_cuda_texture*, const void*);
    int (*cuTexObjectDestroy)(uint64_t);
    int (*cuLaunchKernel)(void*, unsigned, unsigned, unsigned, unsigned, unsigned, unsigned, unsigned, void*, void**, void**);
};
