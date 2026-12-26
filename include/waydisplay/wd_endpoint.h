#pragma once
#include <arpa/inet.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

/* Linux sockaddr layout. IPv4 occupies the first 16 bytes. IPv6 has a
 * zero flow label in the IPv4 address slot, followed by address and scope.
 * Only pass the native length to the kernel. Never serialize this type. */
struct wd_endpoint {
    sa_family_t     sin_family;
    in_port_t       sin_port;
    struct in_addr  sin_addr;
    struct in6_addr ip6;
    uint32_t        scope;
};

#ifdef __cplusplus
#define WD_ADDR_ASSERT static_assert
#else
#define WD_ADDR_ASSERT _Static_assert
#endif
WD_ADDR_ASSERT(offsetof(struct wd_endpoint, sin_addr) == offsetof(struct sockaddr_in, sin_addr), "IPv4 layout");
WD_ADDR_ASSERT(offsetof(struct wd_endpoint, ip6) == offsetof(struct sockaddr_in6, sin6_addr), "IPv6 layout");
WD_ADDR_ASSERT(offsetof(struct wd_endpoint, scope) == offsetof(struct sockaddr_in6, sin6_scope_id), "IPv6 scope");
WD_ADDR_ASSERT(sizeof(struct wd_endpoint) == sizeof(struct sockaddr_in6), "socket address size");
#undef WD_ADDR_ASSERT

static inline socklen_t wd_endpoint_len(const struct wd_endpoint* e) {
    return e->sin_family == AF_INET ? sizeof(struct sockaddr_in) : e->sin_family == AF_INET6 ? sizeof(struct sockaddr_in6) : 0;
}
static inline bool wd_endpoint_valid(const struct wd_endpoint* e, socklen_t n) {
    return n != 0 && n == wd_endpoint_len(e);
}
static inline bool wd_endpoint_same_host(const struct wd_endpoint* a, const struct wd_endpoint* b) {
    if (a->sin_family != b->sin_family)
        return false;
    if (a->sin_family == AF_INET)
        return a->sin_addr.s_addr == b->sin_addr.s_addr;
    return a->sin_family == AF_INET6 && a->scope == b->scope && IN6_ARE_ADDR_EQUAL(&a->ip6, &b->ip6);
}
/* Only for rate limiting. Never use as peer identity. */
static inline uint32_t wd_endpoint_bucket(const struct wd_endpoint* e) {
    if (e->sin_family == AF_INET)
        return e->sin_addr.s_addr;
    uint32_t prefix[2];
    memcpy(prefix, &e->ip6, sizeof(prefix));
    return prefix[0] ^ prefix[1];
}
static inline bool wd_endpoint_parse(struct wd_endpoint* e, const char* ip) {
    const in_port_t port = e->sin_port;
    memset(e, 0, sizeof(*e));
    e->sin_port = port;
    if (inet_pton(AF_INET, ip, &e->sin_addr) == 1)
        e->sin_family = AF_INET;
    else if (inet_pton(AF_INET6, ip, &e->ip6) == 1 && !IN6_IS_ADDR_V4MAPPED(&e->ip6))
        e->sin_family = AF_INET6;
    return e->sin_family != 0;
}
static inline const char* wd_endpoint_ip(const struct wd_endpoint* e, char* text, socklen_t size) {
    return inet_ntop(e->sin_family, e->sin_family == AF_INET ? (const void*)&e->sin_addr : (const void*)&e->ip6, text, size);
}
