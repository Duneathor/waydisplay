#include "wd_security_replay.h"

#include "waydisplay/wd_config.h"
#include "waydisplay/wd_protocol.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>

static int valid_size(size_t n) {
    return n >= WD_SECURITY_REPLAY_MIN_PACKETS && n <= WD_SECURITY_REPLAY_MAX_PACKETS && (n & (n - 1u)) == 0;
}
int wd_security_replay_init(struct wd_security_replay* r, size_t n) {
    if (!r || r->words || !valid_size(n))
        return -EINVAL;
    uint64_t* words = calloc(n / 64u, sizeof(*words));
    if (!words)
        return -ENOMEM;
    *r = (struct wd_security_replay){.words = words, .packets = n};
    return 0;
}
void wd_security_replay_destroy(struct wd_security_replay* r) {
    if (!r)
        return;
    free(r->words);
    *r = (struct wd_security_replay){0};
}
size_t wd_security_replay_size(uint64_t pps) {
    /* Saturating arithmetic: cap the numerator before multiplying. */
    const uint64_t cap = (uint64_t)WD_SECURITY_REPLAY_MAX_PACKETS * 1000u;
    if (pps > cap / WD_SECURITY_REPLAY_REORDER_MS)
        return WD_SECURITY_REPLAY_MAX_PACKETS;
    uint64_t n = pps * WD_SECURITY_REPLAY_REORDER_MS;
    if (n > cap / WD_SECURITY_REPLAY_MARGIN)
        return WD_SECURITY_REPLAY_MAX_PACKETS;
    n             = (n * WD_SECURITY_REPLAY_MARGIN + 999u) / 1000u;
    size_t result = WD_SECURITY_REPLAY_DEFAULT_PACKETS;
    while (result < n)
        result *= 2u;
    return result;
}
static size_t slot(const struct wd_security_replay* r, uint64_t number) {
    return (size_t)(number & (r->packets - 1u));
}
static uint64_t bit(size_t index) {
    return UINT64_C(1) << (index % 64u);
}
int wd_security_replay_check(const struct wd_security_replay* r, uint64_t number) {
    if (!r || !r->words)
        return -EINVAL;
    if (number >= WD_SECURITY_UDP_PACKET_NUMBER_LIMIT)
        return -EPROTO;
    if (!r->initialized || number > r->highest)
        return 0;
    if (number < r->lower)
        return -ERANGE;
    const size_t i = slot(r, number);
    return (r->words[i / 64u] & bit(i)) ? -EALREADY : 0;
}
/* Clear a linear interval of slots, using whole-word clearing for large
 * jumps and one masked word operation for ordinary contiguous traffic. */
static void clear_linear(uint64_t* words, size_t start, size_t count) {
    if (!count)
        return;
    const size_t offset = start % 64u;
    if (offset)
    {
        const size_t head = count < 64u - offset ? count : 64u - offset;
        words[start / 64u] &= ~(((UINT64_C(1) << head) - 1u) << offset);
        start += head;
        count -= head;
    }
    const size_t full = count / 64u;
    if (full)
        memset(words + start / 64u, 0, full * sizeof(*words));
    start += full * 64u;
    count %= 64u;
    if (count)
        words[start / 64u] &= ~((UINT64_C(1) << count) - 1u);
}
static void advance(struct wd_security_replay* r, uint64_t number) {
    if (r->initialized)
    {
        const uint64_t delta = number - r->highest;
        if (delta >= r->packets)
        {
            memset(r->words, 0, r->packets / 64u * sizeof(*r->words));
        }
        else
        {
            const size_t start = slot(r, r->highest + 1u);
            /* The destination bit is set by commit. Clear only skipped
             * slots; the ordinary next-packet path needs no clearing. */
            const size_t count = (size_t)delta - 1u;
            const size_t head  = count < r->packets - start ? count : r->packets - start;
            clear_linear(r->words, start, head);
            clear_linear(r->words, 0, count - head);
        }
    }
    r->initialized       = 1;
    r->highest           = number;
    const uint64_t lower = number >= r->packets - 1u ? number - (r->packets - 1u) : 0;
    if (lower > r->lower)
        r->lower = lower;
}
int wd_security_replay_commit(struct wd_security_replay* r, uint64_t number) {
    const int rc = wd_security_replay_check(r, number);
    if (rc)
        return rc;
    if (!r->initialized || number > r->highest)
        advance(r, number);
    const size_t i = slot(r, number);
    r->words[i / 64u] |= bit(i);
    return 0;
}
int wd_security_replay_grow(struct wd_security_replay* r, size_t n) {
    if (!r || !r->words || !valid_size(n) || n < r->packets)
        return -EINVAL;
    if (n == r->packets)
        return 0;
    uint64_t* words = calloc(n / 64u, sizeof(*words));
    if (!words)
        return -ENOMEM;
    /* Copy only represented history. Preserve the monotonic lower bound,
     * including holes that have already aged out. Growth is infrequent and
     * bounded by the old window, not by the absolute packet number. */
    if (r->initialized)
    {
        const uint64_t first = r->lower / 64u;
        const uint64_t last  = r->highest / 64u;
        for (uint64_t w = first; w <= last; ++w)
        {
            uint64_t value = r->words[(size_t)(w & (r->packets / 64u - 1u))];
            if (w == first)
                value &= UINT64_MAX << (r->lower % 64u);
            if (w == last && r->highest % 64u != 63u)
                value &= (UINT64_C(1) << (r->highest % 64u + 1u)) - 1u;
            words[(size_t)(w & (n / 64u - 1u))] = value;
        }
    }
    free(r->words);
    r->words   = words;
    r->packets = n;
    return 0;
}
