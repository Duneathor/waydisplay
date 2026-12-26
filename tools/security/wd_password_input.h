#pragma once
#include <stddef.h>
#include "waydisplay/wd_config.h"
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Both prompts require a foreground controlling terminal with echo disabled.
 * Login prompts once. Provisioning requires confirmation. Clear the buffer after use. */
int wd_password_login(unsigned char out[WD_SECURITY_PASSWORD_MAX_BYTES + 1u], size_t* length);
int wd_password_input(unsigned char out[WD_SECURITY_PASSWORD_MAX_BYTES + 1u], size_t* length);

#ifdef __cplusplus
}
#endif
