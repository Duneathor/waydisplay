# Secure session replacement and retirement (patch 38)

`wd_security_session_registry` is a serialized, endpoint-local owner of one
committed control connection, its four auxiliary classes and its two UDP
paths. Pending control and auxiliary candidates share the fixed
`WD_SECURITY_PENDING_CONNECTIONS` capacity. The listener still has to apply
the source admission limits before creating a TLS candidate. Constructors
transfer ownership to the registry only after successful tracking. Track TCP
owners before servicing the handshake and track UDP path owners immediately
following creation; do not create untracked children of a registered control.

Commit is explicit. A control candidate must be `AUTH_READY`, have a session
ID distinct from the currently admitted session, and have a generation newer
than any previously committed control. Derive keys and begin negotiation
before touching the previous session; a failure leaves the old session
untouched. A successful commit closes the old control (revoking all its
keys), destroys all its pending and committed auxiliary transports and paths,
then destroys the old control before publishing the replacement. The old
session cannot be restored if negotiation of the new session later fails.
An older candidate that completes after a newer commit cannot displace it.
A full reconnect uses a new TLS connection and password authentication,
never a cached exporter, session ID, UDP counter, or replay window. Reusing
UDP endpoints does not reuse cryptographic state. No automatic credential
cache, reconnect timer, or plaintext fallback is introduced here.

Commit a verified auxiliary binding through the same registry. The binding
instance high-water mark prevents an old candidate from replacing a newer
one. The previously committed socket is retired immediately after successful
binding commit. Activation requires the input and selection hellos and a
validated main path, in addition to the existing control negotiation checks.
Loss of committed input or MAIN retires the entire session; loss of selection,
video, audio or optional MTU can be handled independently. Existing
application policies decide whether to recover optional media or selection.

The synchronous retirement callback receives the invalidated local handle,
owner kind, channel class (unknown/zero for pending auxiliary candidates),
and whether it had been committed. It must not reenter the registry. The
production owner must release held input on committed input/control retirement,
discard queued application effects for retired handles and reset stream state
on full replacement. The registry has no compositor or decoder dependency.
Call `wd_security_session_step` for registered TCP owners; after externally
closing or revoking one, call `wd_security_session_reap` before processing
more work. Borrowed owner pointers are valid only for a serialized operation;
recheck handles before dispatching previously returned frames. Use the
registry's commit and activation functions instead of the raw component APIs.

## Completion lifetime

`wd_security_io` is a preallocated table sized to the existing completion-ring
slots, not a new queue. A reservation retains one buffer and encodes a
monotonic serial plus slot index into the 64-bit CQE cookie. A slot cannot
be reused while outstanding. A completion with a mismatching cookie cannot
consume a newer reservation. Each reservation also records the registry's
unique process-local identity and its owner handle. Reconnect and even
registry destruction/recreation cannot make a retired cookie dispatchable.
Completion transfers the retained reference only for a still-live owner;
stale completion releases it without dispatch. Application dispatch must
additionally recheck authorization, including the existing protocol phase
and UDP inner-packet validation. There is no packet-path allocation, locking,
or copying in this tracker, only a retained reference and bounded lookup.

This interface is for single-shot operations. The final original CQE, not
the cancellation request CQE, retires a reservation. Never reuse the slot
or mutable RX storage before then. A failed SQE submission known not to
produce a CQE can be retired explicitly by the same completion function.
An I/O table cannot be destroyed with outstanding operations. The ring
owner must preserve other referenced SQE storage and fd/registered-file
lifetime through completion, prevent deferred raw-fd submissions after
retirement, and use generation-bearing cookies for cancellation. A path
continues to borrow its UDP descriptor; the application owns descriptor
lifetime independently of the cryptographic path. These are integration
contracts, not an implementation of the production io_uring scheduler.

## Validation boundary

Loopback regressions authenticate replacement controls using actual hybrid
TLS, reuse UDP endpoints, reject old ciphertext, exercise mandatory and
optional auxiliary retirement, and inject delayed, duplicate and
cross-registry completion cookies. They simulate completion ordering; they
do not submit real io_uring SQEs. Runtime activation, production callback
wiring (including held input release), automatic reconnect policy and
framebuffer bootstrap at existing call sites remain integration work.
