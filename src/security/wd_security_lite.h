#pragma once
#include "waydisplay/wd_protocol.h"

#ifdef _WIN32
#include <winsock2.h>
typedef SOCKET wd_lite_socket;
#else
#include <poll.h>
typedef int wd_lite_socket;
#endif
#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

struct wd_security_lite;

/* The connection owner retains the hello until both proofs complete. */
struct wd_lite_exchange {
    unsigned char challenge[8 + WD_SECURITY_ARGON2_SALT_BYTES + 32];
    unsigned char response[32 + WD_SECURITY_SHA384_BYTES];
    unsigned char confirmation[WD_SECURITY_SHA384_BYTES];
    size_t offset;
    short events;
    unsigned stage;
};

struct wd_security_lite* wd_lite_server_create(void);
struct wd_security_lite* wd_lite_client_create(int (*password)(void*, unsigned char*, size_t, size_t*), void* context);
void wd_lite_destroy(struct wd_security_lite* lite);

/* Returns 1 on mutual proof, 0 to poll exchange->events, -1 to close. */
int wd_lite_step(struct wd_security_lite* lite, struct wd_lite_exchange* exchange, wd_lite_socket fd, uint16_t type,
                 const void* hello, size_t size);
/* NULL on success, otherwise a static diagnostic without credential data. */
#ifndef _WIN32
const char* wd_lite_client_authenticate(struct wd_security_lite* lite, wd_lite_socket fd, uint16_t type, const void* hello, size_t size,
                                 uint64_t deadline_ns);

#endif
#ifdef __cplusplus
}
#endif
