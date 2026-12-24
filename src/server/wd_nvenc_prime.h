#pragma once

#include "waydisplay/wd_frame.h"
#include <libavutil/hwcontext.h>
#include <libavutil/frame.h>

struct wd_nvenc_prime;

/* A private GBM/EGL display and FFmpeg CUDA pool on the renderer's GPU.
 * All calls are serialized by the encoder lock, possibly on different threads. */
struct wd_nvenc_prime* wd_nvenc_prime_create(const char* node, int width, int height);
AVBufferRef* wd_nvenc_prime_frames(struct wd_nvenc_prime* state);
bool wd_nvenc_prime_convert(struct wd_nvenc_prime* state, const struct wd_frame* input, AVFrame* output);
void wd_nvenc_prime_destroy(struct wd_nvenc_prime* state);
