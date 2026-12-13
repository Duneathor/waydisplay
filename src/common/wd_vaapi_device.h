#pragma once

/* Internal FFmpeg VAAPI device discovery. */

#ifdef __cplusplus
extern "C" {
#endif
#include <libavutil/buffer.h>
#include <libavutil/error.h>
#include <libavutil/hwcontext.h>
#ifdef __cplusplus
}
#endif

#include <ctype.h>
#include <errno.h>
#include <glob.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>

#ifndef PATH_MAX
#define PATH_MAX 4096
#endif

static bool wd_vaapi_render_node_path_is_valid(const char* path) {
    if (!path)
    {
        return false;
    }

    const char* name           = strrchr(path, '/');
    name                       = name ? name + 1 : path;
    static const char prefix[] = "renderD";
    if (strncmp(name, prefix, sizeof(prefix) - 1u) != 0)
    {
        return false;
    }

    name += sizeof(prefix) - 1u;
    if (*name == '\0')
    {
        return false;
    }
    for (; *name != '\0'; ++name)
    {
        if (!isdigit((unsigned char)*name))
        {
            return false;
        }
    }
    return true;
}

typedef bool (*wd_vaapi_device_predicate)(const AVBufferRef* device, void* userdata);

static int wd_vaapi_open_matching_device(AVBufferRef** out_device, char* selected_path, size_t selected_path_size,
                                         const char* preferred_path, wd_vaapi_device_predicate predicate, void* userdata) {
    if (!out_device)
    {
        return AVERROR(EINVAL);
    }

    *out_device = NULL;
    if (selected_path && selected_path_size != 0)
    {
        selected_path[0] = '\0';
    }

    int last_error = AVERROR(ENODEV);
    if (wd_vaapi_render_node_path_is_valid(preferred_path))
    {
        AVBufferRef* device = NULL;
        const int rc = av_hwdevice_ctx_create(&device, AV_HWDEVICE_TYPE_VAAPI, preferred_path, NULL, 0);
        if (rc >= 0 && (!predicate || predicate(device, userdata)))
        {
            *out_device = device;
            if (selected_path && selected_path_size != 0)
            {
                (void)snprintf(selected_path, selected_path_size, "%s", preferred_path);
            }
            return 0;
        }
        last_error = rc < 0 ? rc : AVERROR(ENOTSUP);
        av_buffer_unref(&device);
    }
    else
    {
        preferred_path = NULL;
    }

    glob_t matches;
    memset(&matches, 0, sizeof(matches));
    const int glob_result = glob("/dev/dri/renderD*", 0, NULL, &matches);
    if (glob_result == 0)
    {
        for (size_t index = 0; index < matches.gl_pathc; ++index)
        {
            const char* candidate = matches.gl_pathv[index];
            if (!wd_vaapi_render_node_path_is_valid(candidate) || (preferred_path && strcmp(candidate, preferred_path) == 0))
            {
                continue;
            }

            AVBufferRef* device = NULL;
            const int    rc     = av_hwdevice_ctx_create(&device, AV_HWDEVICE_TYPE_VAAPI, candidate, NULL, 0);
            if (rc >= 0)
            {
                if (!predicate || predicate(device, userdata))
                {
                    *out_device = device;
                    if (selected_path && selected_path_size != 0)
                    {
                        (void)snprintf(selected_path, selected_path_size, "%s", candidate);
                    }
                    globfree(&matches);
                    return 0;
                }
                last_error = AVERROR(ENOTSUP);
            }
            else
            {
                last_error = rc;
            }
            av_buffer_unref(&device);
        }
    }
    globfree(&matches);

    /* Preserve FFmpeg/libva's platform-specific automatic fallback for hosts
     * that expose a VA display without a conventional DRM render-node path. */
    AVBufferRef* automatic_device = NULL;
    const int    automatic_rc     = av_hwdevice_ctx_create(&automatic_device, AV_HWDEVICE_TYPE_VAAPI, NULL, NULL, 0);
    if (automatic_rc >= 0)
    {
        if (!predicate || predicate(automatic_device, userdata))
        {
            *out_device = automatic_device;
            if (selected_path && selected_path_size != 0)
            {
                (void)snprintf(selected_path, selected_path_size, "%s", "automatic");
            }
            return 0;
        }
        av_buffer_unref(&automatic_device);
        return last_error != AVERROR(ENODEV) ? last_error : AVERROR(ENOTSUP);
    }
    av_buffer_unref(&automatic_device);
    return last_error != AVERROR(ENODEV) ? last_error : automatic_rc;
}
