#pragma once

/* C and shared inline code. Evaluate once and normalize nonzero values to 1.
 * In C++-only code use [[likely]] or [[unlikely]] on the branch instead. */
#if defined(__GNUC__) || defined(__clang__)
#define WD_LIKELY(condition)   __builtin_expect(!!(condition), 1)
#define WD_UNLIKELY(condition) __builtin_expect(!!(condition), 0)
#else
#define WD_LIKELY(condition)   (!!(condition))
#define WD_UNLIKELY(condition) (!!(condition))
#endif
