#pragma once

#include "waydisplay/wd_config.h"

#include <stdbool.h>
#include <string.h>

/* Build capability is not runtime security capability. No OpenSSL dependency
 * is needed to parse policy, even in the security-disabled build. */
#ifndef WD_SECURITY_BACKEND_BUILT
#define WD_SECURITY_BACKEND_BUILT 0
#endif

enum wd_security_policy {
    WD_SECURITY_POLICY_OFF      = 0,
    WD_SECURITY_POLICY_REQUIRED = 1,
    WD_SECURITY_POLICY_LITE     = 3,
};

static inline enum wd_security_policy wd_security_policy_default(void) {
    return WD_SECURITY_DEFAULT_REQUIRED ? WD_SECURITY_POLICY_REQUIRED : WD_SECURITY_POLICY_OFF;
}

static inline bool wd_security_policy_parse(const char* value, enum wd_security_policy* policy) {
    if (!value || !policy)
        return false;
    if (strcmp(value, "off") == 0)
        *policy = WD_SECURITY_POLICY_OFF;
    else if (strcmp(value, "lite") == 0)
        *policy = WD_SECURITY_POLICY_LITE;
    else if (strcmp(value, "full") == 0 || strcmp(value, "required") == 0)
        *policy = WD_SECURITY_POLICY_REQUIRED;
    else
        return false;
    return true;
}

/* Runtime selection remains explicit. A build without the backend cannot
 * accept either password policy. */
static inline const char* wd_security_policy_startup_error(enum wd_security_policy policy) {
    if (policy == WD_SECURITY_POLICY_OFF)
        return NULL;
    if (policy != WD_SECURITY_POLICY_REQUIRED && policy != WD_SECURITY_POLICY_LITE)
        return "invalid security policy";
#if WD_SECURITY_BACKEND_BUILT
    return NULL;
#else
    if (policy == WD_SECURITY_POLICY_LITE)
        return "security=lite unavailable: built without WAYDISPLAY_ENABLE_SECURITY; refusing unauthenticated fallback";
    return "security=full unavailable: built without WAYDISPLAY_ENABLE_SECURITY; refusing plaintext fallback";
#endif
}
