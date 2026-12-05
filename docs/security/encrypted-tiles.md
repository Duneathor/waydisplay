# Encrypted tile transmission and repair

The active main UDP path exposes `wd_security_tile_seal` and
`wd_security_tile_open`. Probe and path-validation owners use their existing
interfaces. These all share the original main-path key owners, packet counter
and replay state. No new wire type or configurable parameter is needed.

## Configuration and content ownership

The control owner records `SERVER_CONFIG` only when an authenticated frame
is consumed by TLS (server) or received from TLS (client). The configuration
must have a consistent grid, session identity, supported pixel/compression
format and explicit protected payload budget. The advertised server port
must match the validated main path; activation requires a payload no greater
than the locally selected encrypted probe result/fallback. The initial and
subsequent configurations require a matching `CONFIG_APPLIED` before tiles
or repair requests are authorized. Queuing a new server configuration pauses
new tile sealing; stale acknowledgements cannot unblock it. No counter or
replay reset occurs on acknowledgement, resize or tile geometry change.

Content ownership is distinct from configuration. The server's existing
scheduler must call `wd_security_control_advance_tile_content` when its
content epoch advances (including video/tiles transitions). The client calls
it only after its existing content-owner admission policy accepts an
**authenticated and validated** tile, summary or video frame. The floor is
monotonic, including across configuration updates. The receiver drops older
content epochs; a newer authenticated tile is only a candidate for the
existing stream-ownership policy, not an automatic state transition. The
server seals only its current content epoch. Generation comparison, stream
mode admission and reassembly remain the existing application's responsibility.

## Fragment transmission

Supply immutable encoded bytes through the existing `wd_buffer` reference
and a checked offset/length. The sealer computes fragment count, fragment
size and offset from the configured payload target, then constructs the
existing 36-byte tile header (44 bytes for fragment zero with input
correlation). It validates geometry, raw or compressed tile byte bounds,
nonzero generation and exact layout. The common fragment validator is also
used by the existing plaintext C++ reassembler.

A two-span AEAD operation encrypts the small stack header and the encoded
fragment directly into the caller's preallocated datagram slot. One GCM
invocation and one sequence reservation cover both spans; the wire is
identical to sealing contiguous plaintext. Neither a tile-sized staging copy
nor an encoded-buffer retain is necessary inside this synchronous operation.
The caller retains the source through seal and owns the immutable ciphertext
until the final kernel send completion. Exact ciphertext may be retried only
for the same kernel send. Each new logical repair must seal again, even if
its header, generation and bytes are unchanged. The scheduler still owns
completion accounting, prioritization, cancellation, and recovery; it should
charge the actual returned wire length (including the 32-byte envelope).

## Receive and repair

Pass actual UDP completion descriptor/source metadata and the mutable RX
slot. The receiver rejects wrong endpoints and oversized datagrams before
AEAD, checks freshness and tag, then validates the entire inner header and
fragment layout using the shared validator. Only success returns a borrowed
view of the original serialized application packet at offset 16. Invalid
authenticated inner data is erased; its crypto sequence remains consumed.
No reassembly allocation happens at the security boundary. The existing
reassembler can consume the returned view synchronously or use its existing
buffer-lifetime mechanism. Do not return the slot to io_uring until the
consumer is finished. A valid repair may repeat application fragment IDs
with a new cryptographic sequence; existing generation/fragment checks
still prevent duplicate application effects.

`TILE_REPAIR_REQUEST` remains a control TLS message. The authenticated
control owner checks exact repeated-entry size, session/token, current
content epoch, nonzero bounded count and tile IDs before dispatch. A stale
request racing a configuration/ownership transition is dropped without
closing control; malformed requests are rejected. No UDP packet generates
a repair response directly. The existing repair queue chooses the current
or requested generation and sends via the same tile sealer.

## Integration status

Real loopback TCP/UDP tests exercise encrypted fragments, loss, repair,
backpressure-independent control requests, malformed inner frames, resize
and ownership changes. The existing compositor and client socket scheduling
are not yet routed through these owners. Production integration must route
all fresh and repair sends through the sealer, account for actual encrypted
wire lengths, preserve generation and completion ownership, and feed the
opened packet into existing stream admission/reassembly. [Key rotation](key-rotation.md)
now preserves content generations; full runtime integration remains separate work. Secure runtime mode is not enabled.
