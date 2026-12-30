#pragma once

#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>

#if defined(__GNUC__) || defined(__clang__)
#define WD_PRINTF_FORMAT(fmt_index, first_arg) __attribute__((format(printf, fmt_index, first_arg)))
#else
#define WD_PRINTF_FORMAT(fmt_index, first_arg)
#endif

#ifdef __cplusplus
extern "C" {
#endif

#define WD_LOG_LEVEL_VALUE_OFF   (-1)
#define WD_LOG_LEVEL_VALUE_ERROR 0
#define WD_LOG_LEVEL_VALUE_WARN  1
#define WD_LOG_LEVEL_VALUE_INFO  2
#define WD_LOG_LEVEL_VALUE_STATS 3
#define WD_LOG_LEVEL_VALUE_DEBUG 4

enum wd_log_level {
    WD_LOG_LEVEL_ERROR = WD_LOG_LEVEL_VALUE_ERROR,
    WD_LOG_LEVEL_WARN  = WD_LOG_LEVEL_VALUE_WARN,
    WD_LOG_LEVEL_INFO  = WD_LOG_LEVEL_VALUE_INFO,
    WD_LOG_LEVEL_STATS = WD_LOG_LEVEL_VALUE_STATS,
    WD_LOG_LEVEL_DEBUG = WD_LOG_LEVEL_VALUE_DEBUG,
};

/* Diagnostic logging is quiet by default: only errors. Main configures this before starting workers. */
void wd_log_set_verbose(bool verbose);
bool wd_log_is_verbose(void);
bool wd_log_would_log(enum wd_log_level level);

void wd_log_message(enum wd_log_level level, const char* fmt, ...) WD_PRINTF_FORMAT(2, 3);
void wd_log_message_va(enum wd_log_level level, const char* fmt, va_list args) WD_PRINTF_FORMAT(2, 0);
/* Unconditional process lifecycle status, independent of diagnostic verbosity. */
void wd_log_status(const char* fmt, ...) WD_PRINTF_FORMAT(1, 2);
/* last_log_ns is mutable caller state and must be thread-confined or protected
 * by caller-provided synchronization. */
bool wd_log_rate_limit_should_log(uint64_t* last_log_ns, uint64_t now_ns, uint64_t interval_ns);

#ifndef WAYDISPLAY_LOG_LEVEL
#define WAYDISPLAY_LOG_LEVEL WD_LOG_LEVEL_VALUE_INFO
#endif

#if WAYDISPLAY_LOG_LEVEL < WD_LOG_LEVEL_VALUE_OFF || WAYDISPLAY_LOG_LEVEL > WD_LOG_LEVEL_VALUE_DEBUG
#error "WAYDISPLAY_LOG_LEVEL must be between OFF (-1) and DEBUG (4)"
#endif

/* Keep log-only helpers referenced in quiet builds without evaluating arguments. */
#define WD_LOG_DISABLED(level, ...)                                                                                                        \
    do                                                                                                                                     \
    {                                                                                                                                      \
        if (0)                                                                                                                             \
            wd_log_message(level, __VA_ARGS__);                                                                                            \
    } while (0)

#if WAYDISPLAY_LOG_LEVEL >= WD_LOG_LEVEL_VALUE_ERROR
#define WD_LOG_ERROR(...) wd_log_message(WD_LOG_LEVEL_ERROR, __VA_ARGS__)
#else
#define WD_LOG_ERROR(...) WD_LOG_DISABLED(WD_LOG_LEVEL_ERROR, __VA_ARGS__)
#endif

#if WAYDISPLAY_LOG_LEVEL >= WD_LOG_LEVEL_VALUE_WARN
#define WD_LOG_WARN(...)                                                                                                                   \
    do                                                                                                                                     \
    {                                                                                                                                      \
        if (wd_log_would_log(WD_LOG_LEVEL_WARN))                                                                                           \
            wd_log_message(WD_LOG_LEVEL_WARN, __VA_ARGS__);                                                                                \
    } while (0)
#else
#define WD_LOG_WARN(...) WD_LOG_DISABLED(WD_LOG_LEVEL_WARN, __VA_ARGS__)
#endif

#if WAYDISPLAY_LOG_LEVEL >= WD_LOG_LEVEL_VALUE_INFO
#define WD_LOG_INFO(...)                                                                                                                   \
    do                                                                                                                                     \
    {                                                                                                                                      \
        if (wd_log_would_log(WD_LOG_LEVEL_INFO))                                                                                           \
            wd_log_message(WD_LOG_LEVEL_INFO, __VA_ARGS__);                                                                                \
    } while (0)
#else
#define WD_LOG_INFO(...) WD_LOG_DISABLED(WD_LOG_LEVEL_INFO, __VA_ARGS__)
#endif

#if WAYDISPLAY_LOG_LEVEL >= WD_LOG_LEVEL_VALUE_STATS
#define WD_LOG_STATS(...)                                                                                                                  \
    do                                                                                                                                     \
    {                                                                                                                                      \
        if (wd_log_would_log(WD_LOG_LEVEL_STATS))                                                                                          \
            wd_log_message(WD_LOG_LEVEL_STATS, __VA_ARGS__);                                                                               \
    } while (0)
#else
/* Compile and type-check disabled log arguments without evaluating them.
 * They remain references for -Wunused-* (including log-only helpers), while
 * optimization and execution skip the entire branch. */
#define WD_LOG_STATS(...)                                                                                                                  \
    do                                                                                                                                     \
    {                                                                                                                                      \
        if (0)                                                                                                                             \
            wd_log_message(WD_LOG_LEVEL_STATS, __VA_ARGS__);                                                                               \
    } while (0)
#endif

#if WAYDISPLAY_LOG_LEVEL >= WD_LOG_LEVEL_VALUE_DEBUG
#define WD_LOG_DEBUG(...)                                                                                                                  \
    do                                                                                                                                     \
    {                                                                                                                                      \
        if (wd_log_would_log(WD_LOG_LEVEL_DEBUG))                                                                                          \
            wd_log_message(WD_LOG_LEVEL_DEBUG, __VA_ARGS__);                                                                               \
    } while (0)
#else
#define WD_LOG_DEBUG(...)                                                                                                                  \
    do                                                                                                                                     \
    {                                                                                                                                      \
        if (0)                                                                                                                             \
            wd_log_message(WD_LOG_LEVEL_DEBUG, __VA_ARGS__);                                                                               \
    } while (0)
#endif

#ifdef __cplusplus
}
#endif

#undef WD_PRINTF_FORMAT
