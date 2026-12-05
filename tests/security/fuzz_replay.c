#include "../test_check.h"
#include "waydisplay/wd_config.h"
#include "waydisplay/wd_protocol.h"
#include "wd_security_replay.h"

#include <errno.h>

/* Independent sparse oracle: retain committed numbers, not bitmap slots. */
int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size);
int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
    struct wd_security_replay r = {0};
    uint64_t                  seen[512], highest = 0, lower = 0;
    size_t                    count = 0, window = WD_SECURITY_REPLAY_MIN_PACKETS;
    int                       initialized = 0;
    WD_TEST_CHECK(!wd_security_replay_init(&r, window));
    for (size_t i = 0; i + 4 <= size && i / 4 < 512; i += 4)
    {
        const unsigned op    = data[i];
        const uint64_t delta = (uint64_t)data[i + 1] | ((uint64_t)data[i + 2] << 8);
        uint64_t       n;
        switch (op & 7u)
        {
        case 0:
            n = highest + delta;
            break;
        case 1:
            n = highest > delta ? highest - delta : 0;
            break;
        case 2:
            n = lower;
            break;
        case 3:
            n = lower ? lower - 1 : 0;
            break;
        case 4:
            n = highest;
            break;
        case 5:
            n = WD_SECURITY_UDP_PACKET_NUMBER_LIMIT - 1 + (delta & 3u);
            break;
        case 6:
            n = delta;
            break;
        default:
            n = highest + 1;
            break;
        }
        if ((op & 16u) && window < WD_SECURITY_REPLAY_MAX_PACKETS)
        {
            window *= 2;
            WD_TEST_CHECK(!wd_security_replay_grow(&r, window));
        }
        int expected = n >= WD_SECURITY_UDP_PACKET_NUMBER_LIMIT ? -EPROTO : n < lower ? -ERANGE : 0;
        if (!expected)
            for (size_t j = 0; j < count; ++j)
                if (seen[j] == n)
                {
                    expected = -EALREADY;
                    break;
                }
        WD_TEST_CHECK(wd_security_replay_check(&r, n) == expected);
        WD_TEST_CHECK(r.highest == highest && r.lower == lower && r.initialized == initialized);
        if (data[i + 3] & 1u)
        {
            WD_TEST_CHECK(wd_security_replay_commit(&r, n) == expected);
            if (!expected)
            {
                seen[count++] = n;
                if (!initialized || n > highest)
                {
                    initialized          = 1;
                    highest              = n;
                    const uint64_t floor = n >= window - 1 ? n - (window - 1) : 0;
                    if (floor > lower)
                        lower = floor;
                }
            }
        }
        WD_TEST_CHECK(r.highest == highest && r.lower == lower && r.initialized == initialized);
    }
    wd_security_replay_destroy(&r);
    return 0;
}
