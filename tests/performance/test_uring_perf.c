#include "waydisplay/wd_uring_perf.h"

#include <stdlib.h>

#define CHECK(x)                                                                                                                           \
    do                                                                                                                                     \
    {                                                                                                                                      \
        if (!(x))                                                                                                                          \
            abort();                                                                                                                       \
    } while (0)
int main(void) {
    struct wd_uring_perf p = {0};
    wd_uring_perf_record(&p.prep, 10, 30);
    wd_uring_perf_record(&p.prep, 40, 45);
    wd_uring_perf_record(&p.prep, 0, 100);
    wd_uring_perf_record(&p.prep, 50, 49);
    CHECK(p.prep.count == 2 && p.prep.total_ns == 25 && p.prep.max_ns == 20);
    CHECK(wd_uring_perf_prepared(&p, false) == 0);
    CHECK(wd_uring_perf_prepared(&p, true) == 0);
    CHECK(wd_uring_perf_prepared(&p, false) == 0);
    CHECK(p.pending == 3 && p.pending_peak == 3 && p.cancel_prepared == 1);
    wd_uring_perf_completion(&p, 128, false, 0);
    wd_uring_perf_completion(&p, 0, true, 0);
    wd_uring_perf_completion(&p, -ECANCELED, false, 0);
    CHECK(p.pending == 0 && p.pending_peak == 3 && p.completions == 3);
    CHECK(p.bytes == 128 && p.errors == 1 && p.canceled == 1 && p.cancel_cqes == 1);
    wd_uring_perf_report(&p, "test");
    CHECK(p.prepared == 0 && p.completions == 0 && p.prep.count == 0);
    return 0;
}
