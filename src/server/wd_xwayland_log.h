#pragma once

#include <stdbool.h>
#include <stdio.h>

/* X11 window lifetime errors emitted by wlroots' XWM. */
bool wd_xwm_window_gone(const char* message);

/* Collect only a possible xkbcomp report. Forward unknown or incomplete
 * diagnostics intact even when the child splits a line across writes. */
struct wd_xkb_log {
    char   report[2048];
    size_t used;
    size_t line;
};

void wd_xkb_log_write(struct wd_xkb_log* log, FILE* output, const char* bytes, size_t size);
void wd_xkb_log_finish(struct wd_xkb_log* log, FILE* output);
