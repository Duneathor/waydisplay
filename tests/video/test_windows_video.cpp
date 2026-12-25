// Exercise the same threaded decoder and XRGB conversion as the Win32 viewer.
#include "video.hpp"
#include "../test_check.h"

#include <fstream>
#include <iterator>
#include <string>

using namespace waydisplay;

static void checkCodec(uint32_t codec, const char* extension) {
    const std::string file = std::string(WAYDISPLAY_TEST_FIXTURE_DIR) + "/video_keyframe_128x128." + extension;
    std::ifstream stream(file, std::ios::binary);
    std::vector<uint8_t> data{std::istreambuf_iterator<char>(stream), {}};
    WD_TEST_CHECK(!data.empty());
    wd_video_frame_payload_header h{};
    h.codec = codec;
    h.width = 127;
    h.height = 125;
    h.coded_width = h.coded_height = 128;
    h.data_size = uint32_t(data.size());
    h.frame_id = 1;

    VideoWorker worker;
    VideoWorker::Presentation info;
    std::vector<uint32_t> image;
    worker.start();
    worker.submit(h, data.data());
    WD_TEST_CHECK(worker.takeFeedback() & WD_VIDEO_FEEDBACK_NEEDS_KEYFRAME);
    WD_TEST_CHECK(!worker.take(image, info));

    h.flags = WD_VIDEO_FRAME_KEYFRAME;
    worker.submit(h, data.data());
    worker.reset();
    WD_TEST_CHECK(!worker.take(image, info));
    // A resize must invalidate even a frame already inside avcodec.
    h.width = 123;
    h.frame_id = 2;
    worker.submit(h, data.data());
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (!worker.take(image, info)) {
        WD_TEST_CHECK(!worker.takeFeedback() && std::chrono::steady_clock::now() < deadline);
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    WD_TEST_CHECK(info.id == 2 && image.size() == size_t(h.width) * h.height);
    const auto range = std::minmax_element(image.begin(), image.end());
    WD_TEST_CHECK(*range.first != *range.second);
    worker.reset();
    h.data_size = 1;
    worker.submit(h, data.data());
    uint32_t flags = 0;
    while (!(flags = worker.takeFeedback())) {
        WD_TEST_CHECK(std::chrono::steady_clock::now() < deadline);
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    WD_TEST_CHECK((flags & WD_VIDEO_FEEDBACK_DECODE_FAILURE) && !worker.take(image, info));
}

int main() {
    const auto mask = softwareCodecs();
    if (mask & WD_VIDEO_CODEC_H264) checkCodec(WD_VIDEO_CODEC_H264, "h264");
    if (mask & WD_VIDEO_CODEC_H265) checkCodec(WD_VIDEO_CODEC_H265, "h265");
    if (mask & WD_VIDEO_CODEC_AV1) checkCodec(WD_VIDEO_CODEC_AV1, "obu");
    return mask ? 0 : 77;
}
