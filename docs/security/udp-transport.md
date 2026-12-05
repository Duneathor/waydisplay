# UDP packet protection

This component implements security-v1 packet sealing and authenticated opening
from [the specification](specification.md). It is not yet a production UDP
transport: [endpoint validation](path-validation.md) now wraps the epoch owners,
and [encrypted probes](encrypted-probes.md) validate the probe protocol and
account for send completions. [Encrypted tiles](encrypted-tiles.md) now validate
inner fragments and repair requests. Application dispatch and production
socket completion retirement must be connected before enabling secure sessions.

## Ownership and keys

`wd_security_udp_create` permanently claims one initial `(session, domain,
local operation)` tuple from a live authenticated control session. Direction
is determined by the authenticated local role, not by packet data or the
caller. Main and MTU domains, send and receive directions, and distinct
sessions have separate keys and usage counters. Initial epoch is zero.
Destroying an owner does not release its claim, so a resize, cancelled send,
socket replacement or stream transition cannot recreate the original nonce
sequence. The backend and session keys outlive their UDP owners. On control
loss, packet operations fail closed; retire owners and cleanse their state
before destroying the parent. No owner may be copied or used concurrently.
The current implementation serializes the entire packet operation; there is
no per-packet mutex or shared EVP context between workers. If parallel sealing
is later required, implement shared atomic budget/sequence reservation before
adding per-worker contexts. Never instantiate a sender for the same tuple in
each worker.

The private epoch constructor is used by the session claim path and
known-answer tests. Nonzero epochs are installed only by the [rekey state
machine](key-rotation.md), with monotonic session claims. The deterministic KDF API is not permission to install a
new epoch or reset counters. There is no public epoch reset operation.

## Packet operations

`wd_security_udp_seal` takes the serialized inner message, produces the
16-byte wire header, ciphertext and full 16-byte tag in a caller-owned
buffer, and returns its exact transmitted length. `wd_security_udp_open`
checks the outer wire bounds, domain, direction, epoch and caller-supplied
allowed-class mask before invoking AES-256-GCM. The full wire header is AAD.
The packet number is independent of all application counters. The nonce is
`IV XOR (00000000 || LE64(packet_number))`.

Both operations allow exact in-place processing of the body at offset 16 or
fully disjoint buffers. Other overlaps are rejected. The caller must supply
valid data buffers and independent output metadata/length storage. Opening
into a private receive staging buffer is mandatory; data becomes authenticated
only when open returns success. Tentative plaintext is explicitly erased on
failed authentication, provider failure or invalid authenticated class length.
Preflight rejection leaves the output data untouched and publishes no length.

A successful open authenticates bytes and commits freshness for that receive
epoch. The caller must check the source endpoint and phase before open, then
validate the inner protocol before dispatch. `wd_security_udp_peek` provides
only untrusted metadata for bounded epoch lookup. The receive owner performs
a read-only replay check before AEAD and commits the sequence only after the
full tag verifies. Duplicates (`-EALREADY`) and too-old numbers (`-ERANGE`)
consume no EVP invocation or authentication-failure budget. Failed tags never
advance replay state. An authenticated malformed class length or inner frame
may consume a number, but cannot be delivered. No operation here promotes an
epoch.

## Replay window

Every receive epoch owns a circular bitmap; send owners have none. The local
window starts at `WD_SECURITY_REPLAY_DEFAULT_PACKETS` (65536 packets, 8 KiB).
`wd_security_udp_replay_grow` accepts a trusted local expected peak packet
rate (packets/s), not a peer-provided sequence or allocation request. It rounds
`ceil(rate * WD_SECURITY_REPLAY_REORDER_MS * WD_SECURITY_REPLAY_MARGIN / 1000)`
up to a power of two, with the configured default as the minimum and the
configured maximum (1048576 packets, 128 KiB) as the cap. The default tolerance
is differential reordering of 250 ms with a 2x margin; RTT is not a substitute
for reordering tolerance. Sizing is saturating and performed outside the
per-packet path, before bulk traffic or after verified probes. No wire fields
or negotiation are needed. If an allocation fails, the existing bitmap and
history remain intact. There is no shrink or reset operation.

The receiver maintains a monotonic lower accepted sequence and an authenticated
high-water mark. Growing a window preserves the represented history and the
lower bound, including unseen numbers already outside that bound. It does not
reopen old sequence space. Forward movement clears skipped slots by word-sized
ranges, or clears the bitmap for jumps at least as large as the window. The
contiguous fast path only sets the destination bit. Large authenticated jumps
cost at most the window size in words; forged jumps perform no clearing. Old
and duplicate checks are constant time. A bitmap records freshness, not
payloads: no reordering queue, retransmission, additional latency or buffering
is introduced. Existing tile repair handles late packets outside the window.
Current, previous and prepared receive epochs retain independent bitmaps.

Path tokens are exactly 16 bytes. Tile and probe classes require at least a
legacy tile header and one payload byte. The probe owner validates sentinel, session, exact sizes and probe IDs; full
inner application tile validation is enforced by the tile-specific path interface.

## Usage accounting

The epoch owner reuses one EVP context, loading its key once. The steady-state
path changes the nonce, supplies AAD and processes the body directly into
caller-provided storage. There are no explicit heap allocations, KDF calls,
extra packet copies or locks in the packet operations. Provider-internal
allocation behavior and integrated packet throughput are not yet measured.

Every EVP invocation reserves its full plaintext/ciphertext length and GHASH
block count (`2 + ceil(length/16)`), including invalid tags. Seal uses the
pre-reservation invocation count as its packet number. A seal failure consumes
that reservation and permanently disables the epoch. Failed opens consume the
failed-open budget as well; malformed outer headers rejected before EVP do not
consume cryptographic budgets. All prospective usage checks occur before
invocation and use checked subtraction. A local monotonic timestamp supplies
age; expired keys are not revived by a clock rollback. The configured soft
threshold initiates the rekey coordinator; hard limits always
refuse the operation, even if no replacement key is available. A prospective
large packet can fail a byte/block budget while a smaller packet still fits.
The coordinator must use that failure to request rotation and must not keep
attempting an exhausted workload.

Cancellation after seal never returns its number to the owner. An identical
immutable ciphertext can be retried by the socket layer; a new repair or
changed datagram must be sealed with a fresh number. Packet completion and
key-reference lifetime rules remain the responsibility of the production
io_uring integration. Replay bookkeeping is local to the receive owner; no
retransmission, padding, media queue or additional thread is introduced.
