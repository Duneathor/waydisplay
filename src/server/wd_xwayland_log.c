#include "wd_xwayland_log.h"

#include <string.h>

static bool consume(const char** text, const char* prefix) {
    size_t n = strlen(prefix);
    if (strncmp(*text, prefix, n) != 0)
        return false;
    *text += n;
    return true;
}

static bool decimal(const char** text) {
    size_t n = strspn(*text, "0123456789");
    *text += n;
    return n != 0;
}

bool wd_xwm_window_gone(const char* message) {
    if (!message || *message != '[')
        return false;
    const char* source = strstr(message, "xwayland/xwm.c:");
    if (!source || (source[-1] != '[' && source[-1] != '/') || source > message + strcspn(message, "]\n"))
        return false;
    const char* p = source + strlen("xwayland/xwm.c:");
    if (!decimal(&p) || !consume(&p, "] xcb error: op "))
        return false;

    // Some wlroots builds lack xcb-errors and log core opcodes numerically.
    if (consume(&p, "ChangeWindowAttributes") || consume(&p, "MapWindow") || consume(&p, "ConfigureWindow") ||
        consume(&p, "ChangeProperty") || consume(&p, "DeleteProperty") || consume(&p, "SendEvent"))
    {
        if (!consume(&p, " (no minor), code Window (no extension), sequence "))
            return false;
    }
    else if (!(consume(&p, "2:0") || consume(&p, "8:0") || consume(&p, "12:0") || consume(&p, "18:0") || consume(&p, "19:0") ||
               consume(&p, "25:0")) ||
             !consume(&p, ", code 3, sequence "))
    {
        return false;
    }
    return decimal(&p) && consume(&p, ", value ") && decimal(&p) && *p == '\0';
}

static const char header[] = "The XKEYBOARD keymap compiler (xkbcomp) reports:\n";
static const char footer[] = "Errors from xkbcomp are not fatal to the X server\n";

static bool known_warning(const char* p) {
    if (!consume(&p, ">"))
        return false;
    p += strspn(p, " \t");
    if (!consume(&p, "Warning:"))
        return strcmp(p, "X11 cannot support keycodes above 255.\n") == 0 || strcmp(p, "Using 0, ignoring 0\n") == 0;
    p += strspn(p, " \t");
    if (consume(&p, "Unsupported maximum keycode "))
        return decimal(&p) && strcmp(p, ", clipping.\n") == 0;
    return strcmp(p, "Virtual modifier Hyper multiply defined\n") == 0 || strcmp(p, "Virtual modifier ScrollLock multiply defined\n") == 0;
}

void wd_xkb_log_finish(struct wd_xkb_log* log, FILE* output) {
    if (log->used)
        fwrite(log->report, 1, log->used, output);
    log->used = log->line = 0;
}

void wd_xkb_log_write(struct wd_xkb_log* log, FILE* output, const char* bytes, size_t size) {
    while (size)
    {
        const char*  end   = memchr(bytes, '\n', size);
        const size_t count = end ? (size_t)(end - bytes) + 1 : size;
        if (count >= sizeof(log->report) - log->used || memchr(bytes, '\0', count))
        {
            wd_xkb_log_finish(log, output);
            fwrite(bytes, 1, count, output);
        }
        else
        {
            memcpy(log->report + log->used, bytes, count);
            log->used += count;
            log->report[log->used] = '\0';
            const char* line       = log->report + log->line;
            if (!log->line && strncmp(line, header, log->used) != 0)
                wd_xkb_log_finish(log, output);
            else if (end)
            {
                if (!log->line || known_warning(line))
                    log->line = log->used;
                else if (log->line > sizeof(header) - 1 && strcmp(line, footer) == 0)
                    log->used = log->line = 0;
                else
                    wd_xkb_log_finish(log, output);
            }
        }
        bytes += count;
        size -= count;
    }
}
