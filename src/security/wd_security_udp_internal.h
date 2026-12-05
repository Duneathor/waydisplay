#pragma once
#include "wd_security_udp.h"

/* Internal epoch construction for the session owner and deterministic tests.
 * NEVER install the same key tuple twice. A NULL parent is reserved for
 * standalone known-answer tests, not network operation. No counter reset API.
 * Nonzero session epochs use wd_security_udp_install for monotonic admission. */
int wd_security_udp_epoch_new(struct wd_security_udp** out, const struct wd_security_backend* backend,
                              const struct wd_security_keys* parent, const struct wd_security_udp_material* material,
                              enum wd_security_udp_domain domain, enum wd_security_direction direction,
                              enum wd_security_udp_operation operation, uint32_t epoch, uint64_t now_ms);

/* Pure budget calculation; shared by production and boundary tests. */
int wd_security_udp_usage_fits(const struct wd_security_udp_usage* usage, size_t size);

/* Two adjacent plaintext spans, one AEAD invocation and one nonce. Each span
 * may be disjoint from the datagram or exactly at its own output offset. */
int wd_security_udp_seal_parts(struct wd_security_udp* udp, enum wd_security_udp_class packet_class, const void* first, size_t first_size,
                               const void* second, size_t second_size, void* datagram, size_t capacity, size_t* written, uint64_t now_ms);

/* Session-scoped monotonic installation claim; only the rekey owner may
 * install nonzero epochs. No rollback, even after allocation failure. */
int      wd_security_udp_install(struct wd_security_udp** out, struct wd_security_keys* keys, enum wd_security_udp_domain domain,
                                 enum wd_security_udp_operation operation, uint32_t epoch, uint64_t now_ms);
uint64_t wd_security_udp_soft_deadline(const struct wd_security_udp* udp);
int      wd_security_udp_replay_reserve(struct wd_security_udp* udp, size_t packets);
