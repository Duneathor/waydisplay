# Control-channel authentication (patch 26)

This is an isolated security component, not a production admission path. The
existing plaintext server and client are unchanged. The security listener must
not be enabled until channel binding, UDP protection, and all negotiated TCP
channels are implemented. The normative encoding is in [specification.md](specification.md)
and `wd_protocol.h`; all tunable policy is in `wd_config.h`.

## Bounded verification

`wd_security_auth_pool` owns a copied immutable credential and the fixed
worker pool. Load and validate the verifier before starting the pool. The
backend outlives the pool; the pool outlives the pending auth objects.
Create/destroy outside the active network loop. Worker creation failure
unwinds partial startup; shutdown cancels queued jobs and joins workers.
There is no live credential reload in this patch.

The default two workers and four additional job slots give a total of six
outstanding jobs, including completed but uncollected results. Work is FIFO
by monotonically increasing ticket, with a single execution thread per KDF.
At the maximum accepted credential cost the two workers can consume 512 MiB
of Argon2 working memory, plus provider and process overhead. A cancelled
queued job is erased immediately; a cancelled running job remains charged
against capacity until its KDF retires. Workers erase their password buffers
before publishing the result. There are no connection pointers in job slots;
a retired ticket cannot authorize a replacement connection.

A shared nonblocking eventfd wakes the admission owner when jobs finish.
Drain the eventfd then service all pending auth objects; completion and
cancellation are serialized by the short pool mutex, never held during KDF.
Tokens are charged for admitted password attempts, including correct passwords,
incorrect passwords and cancelled attempts. Per-source and global refill use
monotonic time; a bounded IPv4 source table can evict only fully replenished
buckets. If no such slot is available, new sources are denied. No rate-limit
state or KDF failure details are returned on the wire. Timing differences
remain observable; no artificial response delays are introduced. These limits
bound password work, not all TLS handshake work; the pending connection limits
and TLS handshake deadlines remain necessary at the listener.

## Authentication owner contract

After `wd_security_tls_handshake()` succeeds, create exactly one auth object
for the control TLS role. The TLS connection rejects repeat claims, wrong
roles and auxiliary classes. The auth object borrows TLS; the network owner
must drive it exclusively and close it on transport loss. Do not call the
legacy application parser or directly read application plaintext before
`AUTH_OK`. Feed/drain ciphertext through the TLS engine as before.

`wd_security_auth_step()` returns:

- `0`: immediate progress; service again before blocking (TLS may hold
  plaintext without a readable socket). Use a fair work budget in the poll
  loop, then reschedule if more work is immediately available.
- `-EAGAIN`: wait for transport progress, worker eventfd or deadline as
  appropriate for the current state. Respect TLS read/write retry ownership.
- `1`: the AUTH_OK boundary has been reached. On the server, AUTH_OK has been
  accepted by TLS and must be retained in the ordered ciphertext queue; on
  the client, the complete authenticated reply was received.
- Other negative errno: terminal failure. If AUTH_FAIL is queued, the owner
  may flush it until the original authentication deadline, then close. On
  malformed input, TLS failure or deadline expiry abort without trying to
  reuse the TLS connection. Never try plaintext.

The deadline is absolute from auth creation; neither a fragmented request nor
an outstanding job renews it. The reader consumes only the exact auth frame,
leaving subsequent TLS bytes for the later protocol dispatcher. Password
frames are cleansed after submission or transmission and on all failure paths.
The caller remains responsible for clearing its password input and OpenSSL's
internal buffers remain under the TLS object's lifetime.

On success the server generates a 128-bit random sid and returns it in AUTH_OK.
Only then is the sid exposed through `wd_security_auth_sid()`. The eventual
session registry must reject a collision with the active sid and commit the
new session only after authorization; that registry is not implemented here.
The application owner enters NEGOTIATING, then ACTIVE, before the single
negotiation deadline expires. It must check deadlines even without socket
activity. On close, the state and sid are invalidated and pending jobs are
cancelled. Channel binding uses the authorized sid and the control TLS exporter, not
the password or credential digest; see [binding.md](binding.md).

Before production integration, explicitly enforce the authorization boundary
at every dispatch and resource allocation entry point, including display
resize, session replacement, app launch, UDP probes and media initialization.
The standalone auth object has no application callbacks and cannot itself
mutate the compositor. It does not yet establish the production dispatch
boundary or automatically observe socket loss. Subsequent integration must
also reject repeat AUTH_REQUEST frames and illegal state/type combinations in
the common post-authentication dispatcher.

## Validation

`waydisplay.security_auth` exercises real ML-DSA/hybrid TLS connections over
fragmented memory BIO transfers, success and failure, wire bounds, one-time
control claims, worker saturation, rate limiting, cancellation and deadline
handling. It does not require wlroots or io_uring. The low-cost Argon2 vector
is test-only; credential provisioning tests exercise actual default costs.
Live listener behavior, session replacement, and WAN integration remain
separate implementation work. Exporter binding is tested independently.
