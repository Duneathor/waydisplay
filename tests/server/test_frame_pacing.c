#include "waydisplay/wd_linux.h"
#include "../../src/server/wd_frame_pacing.h"
#include "waydisplay/wd_config.h"
#include "waydisplay/wd_time.h"

#include <stdio.h>

#define CHECK(expr)                                                                                                                        \
    do                                                                                                                                     \
    {                                                                                                                                      \
        if (!(expr))                                                                                                                       \
        {                                                                                                                                  \
            fprintf(stderr, "FAIL: %s:%d: %s\n", __FILE__, __LINE__, #expr);                                                               \
            return 1;                                                                                                                      \
        }                                                                                                                                  \
    } while (0)

static int check_rate(uint16_t fps) {
    struct wd_frame_pacing_state state  = {0};
    const uint64_t               start  = 10u * WD_NSEC_PER_SEC;
    uint64_t                     frames = 0;

    /* Poll twice per millisecond to model frequent unrelated eventfd wakeups.
     * The absolute deadline must remain authoritative regardless of call rate. */
    for (uint64_t offset = 0; offset < WD_NSEC_PER_SEC; offset += WD_NSEC_PER_MSEC / 2u)
    {
        if (wd_frame_pacing_due(&state, start + offset, fps))
        {
            frames++;
        }
    }

    CHECK(frames <= fps);
    CHECK(frames + 1u >= fps);
    return 0;
}

int main(void) {
    CHECK(wd_linux_worker_count(1, 0, 2, 4) == 1);
    CHECK(wd_linux_worker_count(32, 4, 2, 4) == 2);
    CHECK(wd_linux_worker_count(16, 0, 2, 4) == 4);
    CHECK(wd_linux_worker_count(5, 8, 2, 4) == 3);
    CHECK(!wd_linux_tcp_full(30, 60, 10, 100));
    CHECK(wd_linux_tcp_full(30, 61, 10, 100));
    CHECK(wd_linux_tcp_full(1, UINT64_MAX, 10, 100));
    CHECK(wd_linux_tcp_full(UINT64_MAX, 1, 10, 100));
    const unsigned rates[] = {24, 60, 120};
    for (unsigned i = 0; i < 3; ++i)
    {
        struct wd_frame_pacing_state paced = {0};
        const unsigned               rate  = rates[i];
        CHECK(wd_frame_pacing_admit(&paced, WD_NSEC_PER_SEC, rate, false));
        const uint64_t delta = paced.next_deadline_ns - WD_NSEC_PER_SEC;
        const uint64_t early = paced.next_deadline_ns - delta / 2;
        CHECK(!wd_frame_pacing_admit(&paced, early - 1, rate, true));
        CHECK(!wd_frame_pacing_admit(&paced, early, rate, false));
        CHECK(wd_frame_pacing_admit(&paced, early, rate, true));
        CHECK(!wd_frame_pacing_admit(&paced, WD_NSEC_PER_SEC + delta, rate, true));
        CHECK(paced.next_deadline_ns == WD_NSEC_PER_SEC + 2 * delta);
        CHECK(wd_frame_pacing_admit(&paced, paced.next_deadline_ns, rate, false));
    }
    CHECK(wd_frame_rate_normalize_client_request(0) == WD_DEFAULT_SESSION_FPS);
    CHECK(wd_frame_rate_normalize_client_request(1) == 1);
    CHECK(wd_frame_rate_normalize_client_request(75) == 75);
    CHECK(wd_frame_rate_normalize_client_request(WD_MAX_SESSION_FPS) == WD_MAX_SESSION_FPS);
    CHECK(wd_frame_rate_normalize_client_request(UINT16_MAX) == WD_MAX_SESSION_FPS);

    CHECK(wd_frame_service_interval_ms(60, 1, 8) == 8);
    CHECK(wd_frame_service_interval_ms(120, 1, 8) == 8);
    CHECK(wd_frame_service_interval_ms(144, 1, 8) == 6);
    CHECK(wd_frame_service_interval_ms(240, 1, 8) == 4);
    CHECK(wd_frame_service_interval_ms(2000, 1, 8) == 1);

    struct wd_frame_pacing_state state = {0};
    const uint64_t               start = 100u * WD_NSEC_PER_SEC;
    CHECK(wd_frame_pacing_due(&state, start, 60));
    CHECK(!wd_frame_pacing_due(&state, start + 16u * WD_NSEC_PER_MSEC, 60));
    CHECK(wd_frame_pacing_due(&state, start + 17u * WD_NSEC_PER_MSEC, 60));
    CHECK(!wd_frame_pacing_due(&state, start + 20u * WD_NSEC_PER_MSEC, 60));

    wd_frame_pacing_reset(&state);
    CHECK(wd_frame_pacing_due(&state, start, 240));
    CHECK(!wd_frame_pacing_due(&state, start + 4u * WD_NSEC_PER_MSEC, 240));
    CHECK(wd_frame_pacing_due(&state, start + 5u * WD_NSEC_PER_MSEC, 240));

    wd_frame_pacing_reset(&state);
    CHECK(wd_frame_pacing_due(&state, start, 60));
    CHECK(wd_frame_pacing_due(&state, start + 10u * WD_NSEC_PER_SEC, 60));
    CHECK(!wd_frame_pacing_due(&state, start + 10u * WD_NSEC_PER_SEC + 1u * WD_NSEC_PER_MSEC, 60));

    wd_frame_pacing_reset(&state);
    CHECK(wd_frame_pacing_due(&state, start, 30));
    CHECK(!wd_frame_pacing_due(&state, start + 1u * WD_NSEC_PER_MSEC, 240));
    CHECK(wd_frame_pacing_due(&state, start + 5u * WD_NSEC_PER_MSEC, 240));

    CHECK(check_rate(30) == 0);
    CHECK(check_rate(60) == 0);
    CHECK(check_rate(120) == 0);
    CHECK(check_rate(144) == 0);
    CHECK(check_rate(165) == 0);
    CHECK(check_rate(240) == 0);

    return 0;
}
