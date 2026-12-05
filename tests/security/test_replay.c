#include "../test_check.h"
#include "waydisplay/wd_config.h"
#include "waydisplay/wd_protocol.h"
#include "wd_security_replay.h"

#include <errno.h>
#include <string.h>

static void boundaries(void) {
    struct wd_security_replay r = {0};
    const size_t              w = WD_SECURITY_REPLAY_MIN_PACKETS;
    WD_TEST_CHECK(wd_security_replay_init(&r, w - 1u) == -EINVAL);
    WD_TEST_CHECK(wd_security_replay_init(&r, w + 1u) == -EINVAL);
    WD_TEST_CHECK(!wd_security_replay_init(&r, w));
    WD_TEST_CHECK(wd_security_replay_init(&r, w) == -EINVAL);
    WD_TEST_CHECK(!wd_security_replay_check(&r, WD_SECURITY_UDP_PACKET_NUMBER_LIMIT - 1u));
    WD_TEST_CHECK(!r.initialized);
    WD_TEST_CHECK(wd_security_replay_commit(&r, WD_SECURITY_UDP_PACKET_NUMBER_LIMIT) == -EPROTO);
    WD_TEST_CHECK(!wd_security_replay_commit(&r, 0));
    WD_TEST_CHECK(wd_security_replay_commit(&r, 0) == -EALREADY);
    WD_TEST_CHECK(!wd_security_replay_commit(&r, w - 1u));
    WD_TEST_CHECK(wd_security_replay_check(&r, 0) == -EALREADY);
    WD_TEST_CHECK(!wd_security_replay_commit(&r, w));
    WD_TEST_CHECK(wd_security_replay_check(&r, 0) == -ERANGE);
    WD_TEST_CHECK(!wd_security_replay_commit(&r, 1));
    WD_TEST_CHECK(wd_security_replay_check(&r, 1) == -EALREADY);
    WD_TEST_CHECK(!wd_security_replay_commit(&r, w + 65u));
    WD_TEST_CHECK(wd_security_replay_check(&r, 1) == -ERANGE);
    WD_TEST_CHECK(wd_security_replay_check(&r, w) == -EALREADY);
    WD_TEST_CHECK(!wd_security_replay_commit(&r, w + 1u));
    const uint64_t lower = r.lower;
    if (w < WD_SECURITY_REPLAY_MAX_PACKETS)
    {
        WD_TEST_CHECK(!wd_security_replay_grow(&r, w * 2u));
        WD_TEST_CHECK(r.lower == lower);
        WD_TEST_CHECK(wd_security_replay_check(&r, lower - 1u) == -ERANGE);
        WD_TEST_CHECK(wd_security_replay_check(&r, w) == -EALREADY);
        WD_TEST_CHECK(wd_security_replay_check(&r, w + 1u) == -EALREADY);
        WD_TEST_CHECK(!wd_security_replay_commit(&r, lower));
        WD_TEST_CHECK(wd_security_replay_grow(&r, w) == -EINVAL);
    }
    WD_TEST_CHECK(!wd_security_replay_commit(&r, WD_SECURITY_UDP_PACKET_NUMBER_LIMIT - 1u));
    WD_TEST_CHECK(wd_security_replay_check(&r, w) == -ERANGE);
    WD_TEST_CHECK(!wd_security_replay_commit(&r, WD_SECURITY_UDP_PACKET_NUMBER_LIMIT - 2u));
    wd_security_replay_destroy(&r);
    WD_TEST_CHECK(!r.words && !r.packets);
}

static uint32_t random_word(uint32_t* state) {
    uint32_t x = *state;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    return *state = x;
}
/* Compare every operation to a non-circular, one-byte-per-number oracle.
 * Exercise mixed forward jumps, holes, repeated packets and unaligned growth. */
static void model(void) {
    struct wd_security_replay r      = {0};
    size_t                    window = WD_SECURITY_REPLAY_MIN_PACKETS;
    WD_TEST_CHECK(!wd_security_replay_init(&r, window));
    uint8_t* seen = calloc(WD_SECURITY_UDP_PACKET_NUMBER_LIMIT, 1);
    WD_TEST_CHECK(seen);
    uint64_t highest = 0, lower = 0;
    int      initialized = 0;
    uint32_t rng         = 0x91e10da5u;
    for (unsigned int i = 0; i < 200000u; ++i)
    {
        if (i && i % 11003u == 0 && window < WD_SECURITY_REPLAY_MAX_PACKETS)
        {
            window *= 2u;
            WD_TEST_CHECK(!wd_security_replay_grow(&r, window));
            WD_TEST_CHECK(r.lower == lower);
        }
        uint64_t       n;
        const uint32_t v = random_word(&rng);
        switch (v % 8u)
        {
        case 0:
            n = highest + 1u;
            break;
        case 1:
            n = highest + (v % 130u);
            break;
        case 2:
            n = highest;
            break;
        case 3:
            n = lower;
            break;
        case 4:
            n = lower ? lower - 1u : 0;
            break;
        case 5:
            n = highest > window ? highest - window + v % (window + 1u) : v % (highest + 1u);
            break;
        case 6:
            n = highest + (i < 10000u && i % 1009u == 0 ? window + 65u : 0u);
            break;
        default:
            n = v % WD_SECURITY_UDP_PACKET_NUMBER_LIMIT;
            break;
        }
        /* Large randomly forged numbers are read-only checks; avoid
         * exhausting the entire sequence space early in the model. */
        const int commit   = (v & 16u) && n <= highest + 2u * window && (v % 8u != 7u || n <= highest + 130u);
        int       expected = n >= WD_SECURITY_UDP_PACKET_NUMBER_LIMIT ? -EPROTO : n < lower ? -ERANGE : seen[n] ? -EALREADY : 0;
        WD_TEST_CHECK(wd_security_replay_check(&r, n) == expected);
        WD_TEST_CHECK(r.lower == lower && r.highest == highest && r.initialized == initialized);
        if (commit)
        {
            WD_TEST_CHECK(wd_security_replay_commit(&r, n) == expected);
            if (!expected)
            {
                seen[n] = 1;
                if (!initialized || n > highest)
                {
                    initialized         = 1;
                    highest             = n;
                    const uint64_t next = n >= window - 1u ? n - (window - 1u) : 0;
                    if (next > lower)
                        lower = next;
                }
            }
        }
        WD_TEST_CHECK(r.lower == lower && r.highest == highest && r.initialized == initialized);
    }
    free(seen);
    wd_security_replay_destroy(&r);
}

int main(void) {
    WD_TEST_CHECK(wd_security_replay_size(0) == WD_SECURITY_REPLAY_DEFAULT_PACKETS);
    WD_TEST_CHECK(wd_security_replay_size(UINT64_MAX) == WD_SECURITY_REPLAY_MAX_PACKETS);
    const uint64_t rate = (uint64_t)WD_SECURITY_REPLAY_DEFAULT_PACKETS * 1000u / WD_SECURITY_REPLAY_REORDER_MS / WD_SECURITY_REPLAY_MARGIN;
    WD_TEST_CHECK(wd_security_replay_size(rate) == WD_SECURITY_REPLAY_DEFAULT_PACKETS);
    if (WD_SECURITY_REPLAY_DEFAULT_PACKETS < WD_SECURITY_REPLAY_MAX_PACKETS)
        WD_TEST_CHECK(wd_security_replay_size(rate + 1u) == WD_SECURITY_REPLAY_DEFAULT_PACKETS * 2u);
    boundaries();
    model();
    return 0;
}
