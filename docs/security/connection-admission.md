# Nonblocking connection admission (patch 23)

This is the plaintext foundation for security protocol v1. It is not
password authentication or cryptographic channel authorization. Existing
protocol v2 remains unchanged and is still suitable only for trusted networks.

## Ownership

`wd_connection_admission` belongs to the existing server network thread.
The listener and pending sockets are nonblocking. Each candidate owns a
single bounded incremental first-frame reader and an acceptance deadline.
No candidate is published to active session state or asynchronous senders
until the first complete frame has been validated by the appropriate policy.
On admission, socket blocking flags are restored to the existing established
transport contract. The reader consumes exactly one frame, leaving following
bytes in the socket for the next protocol owner.

The idle server polls the listener and all pending initial control candidates.
The first valid control hello wins; all other pending descriptors are closed.
The existing single-client display negotiation follows that decision. During
required auxiliary setup, the listener, pending candidates and control
hangup detection share a poll set. During active streaming, pending auxiliary
connections share the poll set with the control, input, selection, video and
audio sockets whenever an auxiliary channel is missing. An incomplete hello
cannot introduce a synchronous wait in the active network thread.

Pending entries that expire, fail framing, close, exceed limits or fail
channel policy are retired locally. Poll snapshots are serviced before
accepting new descriptors, so descriptor reuse cannot redirect an old event.
Pending auxiliary entries are retired when no further channels are needed,
on failed negotiation, at session teardown and on shutdown. A pending reader
is never transferred into an established reader. No additional worker, media
buffer, transport queue or crypto dependency is introduced.

## Bounds

`include/waydisplay/wd_config.h` owns the shared admission capacity, per-source
limit, accept batch budget, accept-error retry delay and existing first-frame
lifetime. The initial defaults are 16 candidates total, four per IPv4 source,
16 accept attempts per poll turn and 100 ms retry delay for non-transient
accept failures. The listener backlog is 16. First-frame lifetime is three
seconds starting at accept, including time spent waiting for the first byte;
partial progress cannot renew it. The required auxiliary group retains its
existing 500 ms deadline until the RTT-aware establishment work in patch 24.

Payload caps are the existing control hello size and auxiliary hello channel
maximum, not the general application message maximum. Existing session-token,
codec, transport and duplicate-channel validation remains authoritative in
plaintext mode. Per-source admission is a resource bound, not an identity or
rate-limiting mechanism; clients behind the same NAT share the limit.

## Next integration

The pool currently progresses one plaintext first frame per ready candidate.
TLS admission will require transport-owned handshake state, readiness for both
read and write, absolute stage deadlines, authentication and binding before
application admission. Password workers, rate limiting, parallel client-side
connection creation, secure-mode policy and post-admission negotiation
migration are later work. Existing synchronous probes run only after initial
plaintext admission; they are not converted by this patch.

## Validation

`waydisplay.connection_admission` exercises real IPv4 loopback sockets with
synthetic monotonic deadlines: idle and fragmented candidates, out-of-order
completion, established socket progress while a hello is incomplete, trailing
bytes, wrong session tokens, malformed framing, per-source and global bounds,
and pending descriptor retirement. No wall-clock sleep is used to model
expiry. End-to-end compositor and high-RTT network validation remain separate.
