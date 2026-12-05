#pragma once
#include <stddef.h>
#include "waydisplay/wd_config.h"
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Administration only. Caller clears the entire buffer after use. Explicit
 * descriptor input reads exact bytes to EOF; tty mode confirms two lines. */
int wd_password_login(unsigned char out[WD_SECURITY_PASSWORD_MAX_BYTES + 1u], size_t* length);
int wd_password_input(int fd, unsigned char out[WD_SECURITY_PASSWORD_MAX_BYTES + 1u], size_t* length);

#ifdef __cplusplus
}
#endif
