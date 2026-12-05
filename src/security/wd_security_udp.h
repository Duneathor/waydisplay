#pragma once
#include "wd_security_kdf.h"
#include "wd_security_telemetry.h"

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

struct wd_security_keys;
struct wd_security_udp;
enum wd_security_udp_operation { WD_SECURITY_UDP_SEAL, WD_SECURITY_UDP_OPEN };
struct wd_security_udp_packet {
    enum wd_security_udp_class packet_class;
    uint32_t                   epoch;
    uint64_t                   number;
};
struct wd_security_udp_usage {
    uint64_t invocations, bytes, blocks, failed_opens;
};
enum wd_security_udp_budget_state {
    WD_SECURITY_UDP_BUDGET_OK,
    WD_SECURITY_UDP_BUDGET_SOFT,
    WD_SECURITY_UDP_BUDGET_HARD,
};
#define WD_SECURITY_UDP_CLASS_MASK(c) (1u << (unsigned int)(c))

/* Single execution owner, including session authorization queries. Backend
 * and keys outlive the object. Claim each initial domain/direction only once
 * per authenticated session; destroy never releases the claim. Later epoch
 * transitions require the rekey state machine, not recreation of this object.
 * The caller supplies monotonic milliseconds, not wall-clock time. */
int  wd_security_udp_create(struct wd_security_udp** out, struct wd_security_keys* keys, enum wd_security_udp_domain domain,
                            enum wd_security_udp_operation operation, uint64_t now_ms);
void wd_security_udp_destroy(struct wd_security_udp* udp);
void wd_security_udp_get_usage(const struct wd_security_udp* udp, struct wd_security_udp_usage* out);
enum wd_security_udp_budget_state wd_security_udp_budget(const struct wd_security_udp* udp, uint64_t now_ms);

/* Inspect untrusted outer metadata only. No key selection, replay mutation or
 * authorization follows from a successful peek. Useful for a bounded replay
 * precheck and epoch lookup in subsequent patches. */
int wd_security_udp_peek(const void* datagram, size_t size, struct wd_security_udp_packet* out);

/* Seal directly into a caller-owned datagram buffer. Plaintext may be disjoint
 * or exactly at datagram + HEADER_WIRE_SIZE (in-place). No other overlaps.
 * Successful seal consumes a nonce even if the caller cancels transmission.
 * Retrying a kernel send may reuse identical immutable ciphertext only.
 * Returns 0 and written length, or negative errno and zero written length.
 * Failed EVP operations erase the output and permanently disable this epoch. */
int wd_security_udp_seal(struct wd_security_udp* udp, enum wd_security_udp_class packet_class, const void* plaintext, size_t size,
                         void* datagram, size_t capacity, size_t* written, uint64_t now_ms);

/* Receive-only bitmap capacity; zero for send owners. Grow using a trusted
 * local peak packet-rate estimate (e.g. verified probe results). Never
 * shrink or reopen an old sequence, and never allocate from packet metadata. */
size_t wd_security_udp_replay_capacity(const struct wd_security_udp* udp);
int    wd_security_udp_replay_grow(struct wd_security_udp* udp, uint64_t peak_packets_per_second);

/* Caller validates source endpoint and passes permitted class mask for the
 * current protocol phase. Output is private staging (disjoint or exactly at
 * datagram + HEADER_WIRE_SIZE for in-place open of a mutable buffer). On
 * failure no plaintext is published and any tentative plaintext is erased.
 * Success authenticates bytes and commits freshness within this receive epoch.
 * Inner protocol validation MUST still precede delivery. Duplicates and too-old
 * numbers are rejected before AEAD with -EALREADY and -ERANGE respectively.
 * -EBADMSG = bad tag, -EPROTO = invalid envelope/class length,
 * -EKEYEXPIRED = usage/age ceiling, -EACCES = revoked/wrong domain/direction.
 * Never call with output metadata or length pointers aliasing data buffers. */
int wd_security_udp_open(struct wd_security_udp* udp, unsigned int allowed_classes, const void* datagram, size_t size, void* plaintext,
                         size_t capacity, size_t* written, struct wd_security_udp_packet* packet, uint64_t now_ms);

void wd_security_udp_get_metrics(const struct wd_security_udp* udp, struct wd_security_udp_metrics* out);

#ifdef __cplusplus
}
#endif
