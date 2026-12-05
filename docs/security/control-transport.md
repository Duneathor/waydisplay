# Authenticated control and status transport (patch 28)

The optional security library now provides a socket-owning control transport in
`src/security/wd_security_control.{h,c}`. It uses the real TLS engine, password
worker pool, session key schedule and common application-frame reader on a
connected IPv4 TCP socket. Status is carried on the control stream, not on a
new socket. This is a staged implementation: the production client and server
still use their existing plaintext connections. No runtime security switch is
available and no partially encrypted desktop is permitted.

## Admission and lifetime

- The admission owner reserves a pending slot before creating a control owner.
  Only a connected close-on-exec socket can be transferred. The descriptor is
  transferred only on success; never give it to the existing raw senders.
  Server authentication rate accounting uses the actual `getpeername` address.
- Service the nonblocking engine until verified control TLS and password
  authentication reach `AUTH_READY`. No protocol-v2 message is dispatched or
  accepted for output in that state. The pending owner checks session-id
  uniqueness and commits admission before calling `wd_security_control_admit`.
  This derives the session keys once and starts authenticated negotiation.
- The first application message is the client hello. Subsequent messages are
  checked against the existing control-channel direction, phase and payload
  descriptors; duplicate hello, wrong-channel and malformed messages are
  rejected. The common incremental reader owns its padded payload buffers.
  Its per-direction maximum is adjusted at negotiation/active transitions.
  Only structural and route validation is done here; existing application
  handlers remain responsible for semantic validation and authorized effects.
- `mark_active` requires a hello and a server configuration, no partial input
  frame and no queued plaintext frame, a confirmed main UDP path, and an
  offered MTU path must be confirmed or expired. The caller must also ensure
  remaining negotiation and mandatory auxiliary channel binding have succeeded
  before calling it.
- `close` or any terminal error immediately revokes the key hierarchy and
  cancels authentication jobs, closes the socket and releases pending frame
  storage. This component aborts on TCP EOF instead of accepting a truncated
  session as healthy, even if the peer sent a close alert. There is no session
  continuation on a replacement descriptor. Children must be retired before
  destroying their parent owner and its borrowed key hierarchy. Bounded
  graceful session shutdown remains a later integration task.

## Service contract and queue ownership

`step` is exclusively owned by one network execution context. Poll the
borrowed socket for `events`, the shared auth-pool eventfd, and the earliest
absolute `deadline_ns` of pending owners. Drain the worker eventfd once and
service all owners with pending authentication work. A return of 2 requests
another service iteration before sleeping; 1 publishes a complete validated
message and likewise requires another iteration. A return of 0 waits for
readiness or a deadline. The admission scheduler must fairly service owners,
not let a progressing candidate monopolize it. Never treat a raw fd as a
plaintext source or permit another thread to operate on the TLS object.

The control owner accepts one immutable serialized frame by retaining its
existing `wd_buffer` reference. This slot is not a replacement producer queue;
future integration must retain the existing priorities, coalescing, bounds
and completion behavior, and feed only the head frame into the owner. Frame
acceptance into TLS is not transmission or peer acknowledgement. The owner
retains the precise input cursor over TLS write retries. The common reader
retains its destination and length over TLS read retries. Neither operation
can supersede a required retry of the other. The ciphertext output staging
buffer retains unsent bytes over short writes and EAGAIN; it is reused only
when the previous bytes have been accepted by the socket. Discarding a
committed prefix requires closing the entire connection.

At most `WD_SECURITY_TCP_IO_CHUNK_BYTES` (32 KiB by default) of extra retained
outbound ciphertext exists outside the bounded TLS BIO pair. One same-sized
stack receive buffer is reused per service call, with each receive limited by
BIO space. No per-record application allocations or additional media buffers
are introduced. The existing reader still allocates one payload buffer per
incoming application frame. The frame slot retains, but does not copy, the
producer's existing buffer. Frame lifetime and ciphertext stall limits reuse
existing `wd_config.h` TCP policy. The next production integration must count
all plaintext and ciphertext storage against the existing channel budgets.

This initial socket adapter uses nonblocking `recv`/`send` with explicit
retained offsets, not io_uring. It exercises actual socket ownership and TCP
backpressure without introducing concurrent SSL access. The final production
adapter must integrate retained ciphertext with the existing io_uring
completion ownership, including generation checks and cancellation retirement.
That work, real server/client call-site migration and the authenticated
session registry are still required. Neither the raw senders nor the existing
plaintext application negotiation may operate on a secure socket. No new
thread, wire encoding or plaintext-path overhead is added in this patch.

The admitted control reader now handles protocol-v2 frames and exact-size
`PATH_OFFER` / `PATH_OK` security records. See [path validation](path-validation.md).
Security records are consumed internally, including exact-size `REKEY_*`
records for [key rotation](key-rotation.md). Do not enable secure mode before
production integration and end-to-end validation are complete.

## Tests

`waydisplay.security_control` connects real loopback TCP sockets, runs hybrid
TLS and password authentication with a worker eventfd, then exercises the
admission boundary, negotiation, control/status framing, bounded partial send
recovery, invalid direction/channel, duplicate hello, raw plaintext rejection,
wrong identity/password, absolute deadlines and control-loss key revocation.
The negative receive tests use an authenticated raw TLS client to bypass local
queue validation and exercise the server-side checks independently. The tests
use test-only Argon2 cost parameters, not provisioning defaults. These are
component tests, not a full WayDisplay desktop or network benchmark.

Patch 29 extracts the ciphertext socket pump for reuse by the independent
[bound input and selection transports](auxiliary-transport.md). The control
owner's API, authentication and admission rules remain unchanged.
