#pragma once
#include "wd_security_udp_internal.h"

/* One direction of a path, serialized with the control and UDP owners.
 * Epoch objects never move/reset their counters. A receiver may promote from
 * authenticated UDP before ACTIVATE arrives, but must still await confirmation. */
struct wd_security_rekey {
    struct wd_security_udp *                 current, *prepared, *previous;
    struct wd_security_udp_direction_metrics metrics;
    uint64_t                                 started_ms;
    struct wd_security_keys*                 keys;
    enum wd_security_udp_domain              domain;
    enum wd_security_direction               direction;
    enum wd_security_udp_operation           operation;
    uint32_t                                 epoch, target;
    uint64_t                                 deadline, previous_until;
    uint16_t                                 pending;
    int                                      requested, force, activation_queued;
};
int      wd_security_rekey_init(struct wd_security_rekey* r, struct wd_security_keys* keys, enum wd_security_udp_domain domain,
                                enum wd_security_direction direction, enum wd_security_udp_operation op, uint64_t now);
void     wd_security_rekey_clear(struct wd_security_rekey* r);
uint64_t wd_security_rekey_deadline(const struct wd_security_rekey* r);
/* Service deadlines/budgets, then offer the next control message, if any.
 * Do not commit the offer until accepted into the ordered control queue. */
int  wd_security_rekey_service(struct wd_security_rekey* r, uint64_t now);
void wd_security_rekey_sent(struct wd_security_rekey* r, uint16_t type);
void wd_security_rekey_activated(struct wd_security_rekey* r);
int  wd_security_rekey_receive(struct wd_security_rekey* r, uint16_t type, uint32_t old, uint32_t next, uint64_t now);
int  wd_security_rekey_open(struct wd_security_rekey* r, unsigned int allowed, const void* wire, size_t size, void* plain, size_t capacity,
                            size_t* written, struct wd_security_udp_packet* packet, uint64_t now);
int  wd_security_rekey_grow(struct wd_security_rekey* r, uint64_t rate);

void wd_security_rekey_get_metrics(const struct wd_security_rekey* r, struct wd_security_udp_direction_metrics* out);
