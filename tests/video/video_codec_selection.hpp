#pragma once

#include "waydisplay/wd_protocol.h"

#include <cstdio>
#include <cstring>

inline uint32_t test_video_codec_selection(int argc, char** argv) {
    if (argc == 1)
        return WD_VIDEO_CODEC_MASK;
    if (argc == 2)
    {
        if (std::strcmp(argv[1], "h264") == 0)
            return WD_VIDEO_CODEC_H264;
        if (std::strcmp(argv[1], "hevc") == 0)
            return WD_VIDEO_CODEC_H265;
        if (std::strcmp(argv[1], "av1") == 0)
            return WD_VIDEO_CODEC_AV1;
    }
    std::fprintf(stderr, "usage: %s [h264|hevc|av1]\n", argv[0]);
    return 0;
}
