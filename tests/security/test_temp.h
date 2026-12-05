#pragma once

#include "../test_check.h"

#include <limits.h>
#include <string.h>

static inline void wd_test_security_temp(char* path, size_t capacity, const char* name) {
    const char* base = getenv("TMPDIR");
    if (!base || !*base)
        base = "/tmp";
    WD_TEST_CHECK(base[0] == '/');
    size_t size = strlen(base);
    while (size > 1 && base[size - 1] == '/')
        --size;
    WD_TEST_CHECK(size <= INT_MAX);
    int n = snprintf(path, capacity, "%.*s/%s-XXXXXX", (int)(size == 1 ? 0 : size), base, name);
    WD_TEST_CHECK(n > 0 && (size_t)n < capacity && mkdtemp(path));
}
