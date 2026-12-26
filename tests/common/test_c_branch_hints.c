#include "waydisplay/wd_branch.h"
#include "../test_check.h"

int main(void) {
    /* A hinted enqueue or dequeue must still run exactly once. */
    int value = -1;
    WD_TEST_CHECK(WD_LIKELY(value++) == 1);
    WD_TEST_CHECK(value == 0);
    WD_TEST_CHECK(WD_UNLIKELY(value++) == 0);
    WD_TEST_CHECK(value == 1);

    WD_TEST_CHECK(WD_LIKELY(0 && ++value) == 0);
    WD_TEST_CHECK(WD_UNLIKELY(1 || ++value) == 1);
    WD_TEST_CHECK(value == 1);
    return 0;
}
