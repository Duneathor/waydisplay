# Bound input and selection transports (patch 29)

The input and clipboard/primary-selection channels have independent TLS 1.3
connections using the AES-256-GCM profile. They reuse the authenticated control
session's key hierarchy and the common ciphertext socket pump. The existing
plaintext transports and wire protocol are unchanged. The new component is not
yet attached to the production listener or client.

## Ownership and admission

`wd_security_auxiliary.{c,h}` owns a connected IPv4 close-on-exec socket after
successful construction. It borrows the admitted control owner's keys. The
admission registry supplies the current legacy `session_id` and
`connection_token` from authenticated configuration. These values are
correlation fields, not credentials. All operations on the parent keys and
child connection owners must be serialized in the same execution context.

The pending owner completes hybrid TLS and validates the ALPN class. Input, selection, video and audio are supported (see `video-transport.md`
and `audio-transport.md` for media-specific policy and ownership). The binding state machine
checks the permitted class and binds the new TLS exporter to the current
control session. A verified `CANDIDATE` cannot replace an existing binding
until the registry calls `wd_security_auxiliary_admit`. Both endpoints must
commit their candidates, and the registry retires any displaced owner in the
same serialized operation. A stale commit fails; the instance high-water
mark never rolls back. The server's BIND_OK must precede application framing.

The client automatically sends the existing class-specific protocol-v2 channel
hello after BIND_OK and local commit. The server validates its exact type,
size and correlation tuple; the hello is consumed internally, not delivered
as application input. No extra acknowledgement or round trip is introduced.
`READY` means that the legacy hello has been accepted by client TLS or
validated by the server, respectively. It does not authorize application
traffic while the parent is still negotiating. The parent registry can use
these readiness states to determine when to activate the control session.
Application delivery and queue admission require a READY channel with a
current binding **and** an ACTIVE parent session. Service all children again
when the control state changes even if no descriptor readiness is reported.

Each child validates the protocol descriptor, direction and established phase.
Keyboard, pointer, primary-paste and selection payloads are checked for valid
shape and current correlation fields; selection data length and supported MIME
types are checked as well. A malformed or wrong-channel inbound message closes
that child. Existing application input ordering and paste semantics remain in
the application handlers; this transport does not synthesize input events.

Selection recovery uses a fresh TLS connection and binding instance without
another password verification. Its failure does not revoke a healthy control
or input channel. Input loss still needs the production registry's mandatory
channel failure policy and release of held input. When the parent closes or
revokes a class, current authorization becomes false immediately. On the next
service call the displaced/revoked child closes before publishing or sending
further application bytes. Service and retire children on the same wake as
parent loss/replacement, then destroy the parent; never free borrowed keys
before the child owners. Recheck current authorization before using a returned
message, and retire stale queued application events at the registry boundary.

## Nonblocking service and performance

The control and auxiliary owners share `wd_security_socket.{c,h}`. It retains
unsent ciphertext over short sends and EAGAIN, bounds reads by BIO capacity,
and owns no additional producer queue. Every connection has a separate TLS
context, frame reader, retained outbound frame reference, BIO pair and 32 KiB
ciphertext staging array. The inbound scratch buffer is on the service stack.
The shared code introduces no new worker or per-record application allocation;
the existing reader allocates its normal per-frame payload buffer. The one-time
legacy hello uses a small frame buffer. Plaintext is not copied by outbound
queue admission. A frame accepted by TLS is not necessarily transmitted yet.
No committed TLS bytes may be dropped without closing the connection.

The existing config header owns all deadlines and bounds. TLS handshake and
binding use their existing absolute deadlines; the legacy hello has one
additional absolute interval of `WD_SECURITY_BIND_TIMEOUT_MS`. The parent
negotiation deadline still limits initial session setup. Ordinary application
frames reuse `WD_TCP_FRAME_IDLE_TIMEOUT_NS` and
`WD_TCP_FRAME_MAX_LIFETIME_NS`. No artificial delay or traffic padding is
introduced. The application scheduler must fairly service independent channel
owners, with a return of 2 (progress) or 1 (message) causing another iteration
before sleep. A return of 0 waits for I/O, a deadline, registry transition or
producer wake. Queue admission returns EAGAIN for an occupied slot, rather
than copying into an additional queue. Input is not placed behind clipboard
traffic in a shared TLS stream.

The shared socket pump currently uses nonblocking `recv`/`send`, not io_uring.
Production listener demultiplexing, generation-bearing descriptor ownership,
producer queue integration, ciphertext completion retirement and live input
release remain required. The caller must bound pending candidates with the
existing admission policy. The server constructor assumes the registry has
selected the current admitted parent; it is not a listener-wide session lookup
implementation. No partially secured session may be enabled. UDP protection
and TLS record budget enforcement remain later work.

## Regression coverage

The `waydisplay.security_control` component test now establishes real bound
input and selection TCP channels during authenticated control negotiation,
checks the activation boundary, transfers keyboard/pointer/primary-paste
messages and full-size clipboard contents in both directions, tests input
progress while the selection receiver is stalled, rejects invalid payloads,
wrong direction, invalid legacy hello and wrong-channel injected TLS frames,
and exercises stale commits, independent selection replacement and control-loss
revocation. The tests use actual TLS and the existing test-only Argon2 verifier.
They do not run the compositor, SDL client or impaired network. These tests
are functional checks, not measurements of input-to-present latency.
