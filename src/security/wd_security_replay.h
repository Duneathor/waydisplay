#pragma once

#include <stddef.h>
#include <stdint.h>

/* One bitmap per receive epoch. A single execution owner must serialize
 * check, AEAD open, commit and growth. No reset or shrink operation. */
struct wd_security_replay {
    uint64_t* words;
    size_t    packets;
    uint64_t  highest, lower;
    int       initialized;
};

/* Initialize a zero-initialized object; never reinitialize a live epoch. */
int  wd_security_replay_init(struct wd_security_replay* replay, size_t packets);
void wd_security_replay_destroy(struct wd_security_replay* replay);
/* Grow only from trusted local policy, never from a packet number. */
int wd_security_replay_grow(struct wd_security_replay* replay, size_t packets);
/* Local sizing from expected peak packets/s (not RTT). Saturates at max. */
size_t wd_security_replay_size(uint64_t packets_per_second);
/* Read-only precheck: -EALREADY duplicate, -ERANGE too old, -EPROTO
 * outside wire sequence space. Never modifies the receive state. */
int wd_security_replay_check(const struct wd_security_replay* replay, uint64_t number);
/* Only call after successful authentication; rechecks before marking. */
int wd_security_replay_commit(struct wd_security_replay* replay, uint64_t number);
