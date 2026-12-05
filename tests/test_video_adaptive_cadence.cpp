#include "wd_video_transition.h"

#include <cstdio>
#include <cstdlib>
#define CHECK(x)                                                                                                                           \
    do                                                                                                                                     \
    {                                                                                                                                      \
        if (!(x))                                                                                                                          \
        {                                                                                                                                  \
            std::fprintf(stderr, "FAIL %s:%d %s\n", __FILE__, __LINE__, #x);                                                               \
            std::exit(1);                                                                                                                  \
        }                                                                                                                                  \
    } while (0)
int main() {
    CHECK(wd_video_safe_decode_fps(0, 30, 85) == 30);
    CHECK(wd_video_safe_decode_fps(34000000ull, 30, 85) == 25);
    CHECK(wd_video_safe_decode_fps(50000000ull, 30, 85) == 17);
    CHECK(wd_video_safe_decode_fps(10000000ull, 30, 85) == 30);
    CHECK(wd_video_decode_ewma_update(0, 34000000ull, 1, 4) == 34000000ull);
    CHECK(wd_video_decode_ewma_update(30000000ull, 34000000ull, 1, 4) == 31000000ull);
    CHECK(wd_video_cadence_downshift_target(30, 30, 25, false, 5, 2, 75) == 25);
    CHECK(wd_video_cadence_downshift_target(26, 30, 25, false, 5, 2, 75) == 26);
    CHECK(wd_video_cadence_downshift_target(30, 30, 25, true, 5, 2, 75) == 22);
    CHECK(wd_video_cadence_upshift_target(19, 30, 25, 2, 1) == 20);
    CHECK(wd_video_cadence_upshift_target(24, 30, 25, 2, 1) == 24);
    CHECK(wd_video_cadence_upshift_target(28, 30, 30, 2, 1) == 29);
    CHECK(wd_video_failure_resume_fps(60, 21) == 21);
    CHECK(wd_video_failure_resume_fps(60, 0) == 60);
    CHECK(wd_video_failure_resume_fps(30, 45) == 30);
    uint16_t stable_fps = wd_video_cadence_downshift_target(30, 30, 25, false, 5, 2, 75);
    CHECK(stable_fps == 25);
    for (unsigned i = 0; i < 120; ++i)
    {
        stable_fps = wd_video_cadence_upshift_target(stable_fps, 30, 25, 2, 1);
        CHECK(stable_fps == 25);
        stable_fps = wd_video_cadence_downshift_target(stable_fps, 30, 25, false, 5, 2, 75);
        CHECK(stable_fps == 25);
    }
    uint16_t recovering_fps = 25;
    for (unsigned i = 0; i < 5; ++i)
    {
        recovering_fps = wd_video_cadence_upshift_target(recovering_fps, 30, 30, 2, 1);
    }
    CHECK(recovering_fps == 30);
    // A queue peak calls for a cadence decrease, not a decoder reset.
    CHECK(!wd_video_decode_queue_pressure(0, 0));
    CHECK(!wd_video_decode_queue_pressure(4, 0));
    CHECK(!wd_video_decode_queue_pressure(3, 4));
    CHECK(wd_video_decode_queue_pressure(4, 4));
    CHECK(wd_video_cadence_downshift_target(60, 60, 60, wd_video_decode_queue_pressure(4, 4), 5, 2, 75) == 45);
    // Foreground peaks can downshift; an unfocused high-water mark alone cannot.
    CHECK(!wd_video_cadence_window_pressure(true, false, false, true, false));
    CHECK(wd_video_cadence_window_pressure(true, false, true, false, false));
    CHECK(wd_video_cadence_window_pressure(true, false, false, false, true));
    CHECK(!wd_video_cadence_window_can_upshift(true, false));
    CHECK(wd_video_cadence_window_can_upshift(true, true));
    // A few already-decoded pictures replaced before display are not decoder overload.
    CHECK(!wd_video_present_overflow_pressure(0, 3000));
    CHECK(!wd_video_present_overflow_pressure(2, 3000));
    CHECK(!wd_video_present_overflow_pressure(5, 3000));
    CHECK(wd_video_present_overflow_pressure(4, 60));
    CHECK(wd_video_present_overflow_pressure(8, 100));
    CHECK(!wd_video_present_overflow_pressure(3, 0));
    CHECK(wd_video_present_overflow_pressure(4, 0));
    wd_client_video_health_metrics m{};
    m.server_frames_tx              = 1;
    m.client_reports                = 1;
    m.client_frames_presented       = 1;
    m.client_decode_queue_capacity  = 4;
    m.client_decode_queue_depth_max = 4;
    CHECK(wd_client_video_health_classify(&m) == WD_CLIENT_VIDEO_HEALTH_NORMAL);
    m.client_decode_queue_drops = 1;
    CHECK(wd_client_video_health_classify(&m) == WD_CLIENT_VIDEO_HEALTH_DECODER_OVERLOADED);
    m.client_decode_queue_drops  = 0;
    m.client_need_keyframe_drops = 1;
    CHECK(wd_client_video_health_classify(&m) == WD_CLIENT_VIDEO_HEALTH_AWAITING_KEYFRAME);
    m.client_need_keyframe_drops = 0;
    m.client_decode_failures     = 1;
    CHECK(wd_client_video_health_classify(&m) == WD_CLIENT_VIDEO_HEALTH_HARD_FAILURE);
    return 0;
}
