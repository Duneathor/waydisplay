#include "../test_check.h"
#include "wd_xwayland_log.h"

#include <string.h>

#define HEADER "The XKEYBOARD keymap compiler (xkbcomp) reports:\n"
#define FOOTER "Errors from xkbcomp are not fatal to the X server\n"
#define KEYCODE                                                                                                                            \
    "> Warning:          Unsupported maximum keycode 709, clipping.\n>                   X11 cannot support keycodes above 255.\n"
#define MODIFIER(name) "> Warning:          Virtual modifier " name " multiply defined\n>                   Using 0, ignoring 0\n"
#define BENIGN         HEADER KEYCODE MODIFIER("Hyper") MODIFIER("ScrollLock") FOOTER
#define ERROR_BLOCK    HEADER KEYCODE "> Error:            Cannot open symbols file\n" FOOTER
#define NEW_WARNING    HEADER "> Warning:          Unrecognized keysym\n" FOOTER
#define XWM            "[xwayland/xwm.c:1993] xcb error: op "
#define BAD_WINDOW     " (no minor), code Window (no extension), sequence 343, value 14680065"

static void check_output(const char* input, const char* expected, size_t chunk) {
    struct wd_xkb_log filter = {0};
    FILE*             out    = tmpfile();
    WD_TEST_CHECK(out != NULL);
    for (size_t len = strlen(input); len;)
    {
        const size_t count = len < chunk ? len : chunk;
        wd_xkb_log_write(&filter, out, input, count);
        len -= count;
        input += count;
    }
    wd_xkb_log_finish(&filter, out);
    WD_TEST_CHECK(ftell(out) == (long)strlen(expected));
    rewind(out);
    for (; *expected; ++expected)
        WD_TEST_CHECK(getc(out) == (unsigned char)*expected);
    WD_TEST_CHECK(fclose(out) == 0);
}

int main(void) {
    WD_TEST_CHECK(wd_xwm_window_gone(XWM "ConfigureWindow" BAD_WINDOW));
    WD_TEST_CHECK(wd_xwm_window_gone(XWM "ChangeProperty" BAD_WINDOW));
    WD_TEST_CHECK(wd_xwm_window_gone("[../xwayland/xwm.c:1984] xcb error: op DeleteProperty" BAD_WINDOW));
    WD_TEST_CHECK(wd_xwm_window_gone(XWM "12:0, code 3, sequence 343, value 14680065"));
    WD_TEST_CHECK(!wd_xwm_window_gone(XWM "12:0, code 2, sequence 343, value 14680065"));
    WD_TEST_CHECK(!wd_xwm_window_gone(XWM "ConfigureWindow (no minor), code Access (no extension), sequence 1, value 2"));
    WD_TEST_CHECK(!wd_xwm_window_gone(XWM "CreateWindow" BAD_WINDOW));
    WD_TEST_CHECK(!wd_xwm_window_gone("[other.c:9] xcb error: op DeleteProperty" BAD_WINDOW));
    WD_TEST_CHECK(!wd_xwm_window_gone(XWM "DeleteProperty" BAD_WINDOW " additional details"));
    WD_TEST_CHECK(!wd_xwm_window_gone("[xwayland/xwm.c:1] Failed to get window property"));
    for (size_t chunk = 1; chunk <= 4096; chunk *= 2)
    {
        check_output("first\n" BENIGN BENIGN "last\n", "first\nlast\n", chunk);
        check_output(ERROR_BLOCK, ERROR_BLOCK, chunk);
        check_output(NEW_WARNING, NEW_WARNING, chunk);
        check_output(HEADER KEYCODE, HEADER KEYCODE, chunk);
        check_output("fatal: display setup failed", "fatal: display setup failed", chunk);
        check_output(KEYCODE FOOTER, KEYCODE FOOTER, chunk);
    }
    char oversized[4096];
    memset(oversized, 'A', sizeof(oversized));
    memcpy(oversized, HEADER, sizeof(HEADER) - 1);
    oversized[sizeof(oversized) - 1] = '\0';
    check_output(oversized, oversized, 79);
    return 0;
}
