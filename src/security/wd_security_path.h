#pragma once
#include "waydisplay/wd_endpoint.h"
#include "wd_security_control.h"
#include "wd_security_telemetry.h"
#include "wd_security_udp.h"

#include <netinet/in.h>

#ifdef __cplusplus
extern "C" {
#endif

/* One serialized owner per path and session; control and the bound, unconnected
 * IPv4 or IPv6 UDP descriptor outlive it. Client MAIN/MTU share the advertised socket;
 * server MTU requires a separate DF socket. Never recycle the descriptor while
 * the path or any I/O referring to it is live. No migration/revalidation in v1
 * here: replacement requires a new authenticated session. No socket I/O here;
 * receive metadata MUST come from the actual recvfrom/recvmsg completion. */
struct wd_security_path;
int wd_security_path_create(struct wd_security_path** out, struct wd_security_control* control, enum wd_security_udp_domain domain, int fd,
                            uint64_t now_ns);
/* Retire authorization permanently; retiring a registered MAIN closes control. */
void wd_security_path_destroy(struct wd_security_path* path);
/* Offered destination for small challenge/response datagrams. Bulk callers
 * must also pass the dedicated tile/probe interfaces. */
int wd_security_path_peer(const struct wd_security_path* path, int* fd, struct wd_endpoint* peer);
/* True only after challenge/response and authenticated PATH_OK. No timeout
 * after confirmation; parent revocation still invalidates the path. */
/* Registry ownership and liveness, including during validation. */
int                         wd_security_path_belongs(const struct wd_security_path* p, const struct wd_security_control* control);
enum wd_security_udp_domain wd_security_path_domain(const struct wd_security_path* p);
int                         wd_security_path_ready(const struct wd_security_path* path);
/* Absolute next server retry/expiry or client expiry in monotonic ms; zero
 * when confirmed or revoked. Service on control progress as well; retire a
 * failed path instead of polling its expired deadline repeatedly. */
uint64_t wd_security_path_deadline(const struct wd_security_path* path);
/* Server only: seal a fresh random challenge in the shared epoch. 0 produces
 * exactly one datagram; -EAGAIN means not due, -ETIMEDOUT means path failed.
 * A cancelled send still consumes the token attempt and nonce. No token is
 * returned in cleartext. Kernel retry may send the same immutable datagram. */
int wd_security_path_challenge(struct wd_security_path* path, void* wire, size_t capacity, size_t* written, uint64_t now_ms);
/* Process challenge/response received on actual fd from actual source. Client
 * returns one sealed response in reply; server returns zero reply bytes on
 * successful proof. No response to malformed/untrusted/duplicate datagrams.
 * reply can be NULL on server. Only fixed-size token frames accepted here. */
int wd_security_path_receive(struct wd_security_path* path, int fd, const struct wd_endpoint* source, const void* wire, size_t size,
                             void* reply, size_t capacity, size_t* written, uint64_t now_ms);
/* Server queues PATH_OK after matching current token; retry -EAGAIN when
 * control slot busy. No bulk until TLS accepts PATH_OK. */
int wd_security_path_confirm(struct wd_security_path* path, uint64_t now_ns);
/* Tile metadata belongs to the existing encoder/scheduler. Repairs use the
 * same operation, preserving generation and consuming a fresh nonce. */
struct wd_security_tile {
    uint64_t content_epoch, generation, input_sequence;
    uint16_t tile_id;
    uint8_t  tile_size;
    bool     compressed;
};
/* Synchronous seal directly from an immutable encoded tile range into a
 * caller-owned send slot, with no intermediate payload copy. The encoded
 * buffer need only remain live through the call. Keep the resulting wire bytes
 * immutable until the final send completion; retry identical ciphertext only.
 * Any new logical repair must call this function again. */
int wd_security_tile_seal(struct wd_security_path* path, const struct wd_security_tile* tile, const struct wd_buffer* encoded,
                          size_t offset, size_t size, uint8_t fragment, void* wire, size_t capacity, size_t* written, uint64_t now_ms);
struct wd_security_tile_packet {
    struct wd_udp_tile_packet_decoded header;
    struct wd_security_udp_packet     security;
    const uint8_t*                    plaintext;
    size_t                            size;
};
/* Open in place and expose existing serialized tile bytes only after endpoint,
 * AEAD, replay, epoch, geometry and layout checks. The view borrows the RX slot
 * until reused. No reassembly allocation or generation advancement here.
 * A newer content epoch is a candidate for existing client_accept_content_epoch,
 * not automatic stream ownership. Advance the control floor after acceptance. */
int wd_security_tile_open(struct wd_security_path* path, int fd, const struct wd_endpoint* source, void* wire, size_t size,
                          struct wd_security_tile_packet* result, uint64_t now_ms);
/* Request early rotation (e.g. trusted peak-rate/RTT estimates). Service the
 * control owner promptly; normal soft limits also initiate automatically. */
int wd_security_path_request_rekey(struct wd_security_path* path, enum wd_security_udp_operation op);
/* Grow receive replay window from a trusted local estimate, no key reset. */
int wd_security_path_replay_grow(struct wd_security_path* path, uint64_t peak_packets_per_second);

void wd_security_path_get_metrics(const struct wd_security_path* path, struct wd_security_path_metrics* out);

#ifdef __cplusplus
}
#endif
