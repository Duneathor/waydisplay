#pragma once
#include <stdbool.h>

enum wd_encoder_path {
    WD_ENCODE_NONE,
    WD_ENCODE_NVENC_PRIME,
    WD_ENCODE_VAAPI_PRIME,
    WD_ENCODE_NVENC_UPLOAD,
    WD_ENCODE_VAAPI_UPLOAD,
    WD_ENCODE_SOFTWARE,
};

/* Remove failed paths from the candidates, then choose again. Import failure
 * must leave the same encoder's host-input path available. */
struct wd_encoder_candidates {
    bool nvenc_prime, vaapi_prime, nvenc, vaapi, software;
};

static inline enum wd_encoder_path wd_encoder_preferred_path(struct wd_encoder_candidates paths) {
    if (paths.nvenc && paths.nvenc_prime)
        return WD_ENCODE_NVENC_PRIME;
    if (paths.vaapi && paths.vaapi_prime)
        return WD_ENCODE_VAAPI_PRIME;
    if (paths.nvenc)
        return WD_ENCODE_NVENC_UPLOAD;
    if (paths.vaapi)
        return WD_ENCODE_VAAPI_UPLOAD;
    return paths.software ? WD_ENCODE_SOFTWARE : WD_ENCODE_NONE;
}
