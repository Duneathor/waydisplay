#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif

#include "../test_check.h"
#include "waydisplay/wd_log.h"

#include <stdio.h>
#include <string.h>
#include <unistd.h>

int main(void) {
    FILE* capture = tmpfile();
    WD_TEST_CHECK(capture);
    fflush(stderr);
    int saved_stderr = dup(STDERR_FILENO);
    WD_TEST_CHECK(saved_stderr >= 0);
    WD_TEST_CHECK(dup2(fileno(capture), STDERR_FILENO) >= 0);

    int side_effects = 0;
    WD_TEST_CHECK(!wd_log_is_verbose());
    WD_TEST_CHECK(!wd_log_would_log(WD_LOG_LEVEL_WARN));
    WD_TEST_CHECK(wd_log_would_log(WD_LOG_LEVEL_ERROR));
    WD_LOG_WARN("suppressed-warn %d", ++side_effects);
    WD_LOG_INFO("suppressed-info %d", ++side_effects);
    WD_LOG_STATS("suppressed-stats %d", ++side_effects);
    WD_LOG_DEBUG("suppressed-debug %d", ++side_effects);
    wd_log_message(WD_LOG_LEVEL_INFO, "suppressed-direct");
    WD_TEST_CHECK(side_effects == 0);
    WD_LOG_ERROR("visible-error");
    wd_log_status("ready in quiet mode: %u", 5000u);

    wd_log_set_verbose(true);
#if WAYDISPLAY_LOG_LEVEL >= WD_LOG_LEVEL_VALUE_INFO
    WD_TEST_CHECK(wd_log_is_verbose());
    WD_LOG_INFO("visible-info %d", ++side_effects);
    WD_LOG_WARN("visible-warn");
    WD_TEST_CHECK(side_effects == 1);
#endif
    wd_log_status("status in verbose mode");
    wd_log_set_verbose(false);
    WD_TEST_CHECK(!wd_log_is_verbose());
    WD_TEST_CHECK(!wd_log_would_log(WD_LOG_LEVEL_INFO));
    WD_LOG_INFO("suppressed-again %d", ++side_effects);
    WD_TEST_CHECK(side_effects == 1);
    wd_log_status("stopped in quiet mode");

    fflush(stderr);
    WD_TEST_CHECK(dup2(saved_stderr, STDERR_FILENO) >= 0);
    close(saved_stderr);
    WD_TEST_CHECK(fseek(capture, 0, SEEK_SET) == 0);
    char         output[1024] = {0};
    const size_t bytes        = fread(output, 1, sizeof(output) - 1, capture);
    WD_TEST_CHECK(bytes > 0 && bytes < sizeof(output));
    WD_TEST_CHECK(strstr(output, "visible-error"));
    WD_TEST_CHECK(strstr(output, "WayDisplay [status]: ready in quiet mode: 5000"));
    WD_TEST_CHECK(strstr(output, "WayDisplay [status]: status in verbose mode"));
    WD_TEST_CHECK(strstr(output, "WayDisplay [status]: stopped in quiet mode"));
    WD_TEST_CHECK(!strstr(output, "suppressed-"));
#if WAYDISPLAY_LOG_LEVEL >= WD_LOG_LEVEL_VALUE_INFO
    WD_TEST_CHECK(strstr(output, "visible-info 1"));
    WD_TEST_CHECK(strstr(output, "visible-warn"));
#endif
    fclose(capture);
    return 0;
}
