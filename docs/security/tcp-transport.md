# TCP byte-stream boundary (patch 22)

This step is independent of OpenSSL and is built in both security-enabled
and security-disabled configurations. All production channels still use
plaintext protocol v2. It does not implement TLS or connection admission.

## Ownership and operations

`include/waydisplay/wd_tcp_transport.h` defines a borrowed stream view. A socket
view performs nonblocking `recv`, `send` or `sendmsg` directly; an adapter view
supplies byte-stream operations and has no socket descriptor. An absent
adapter operation is an error, not permission to fall back to plaintext.
The interface carries no ownership of a socket, buffer, or adapter context.
Its owner keeps the source stable for the entire partial frame and resets the
reader when a connection is retired or replaced. There is no fd-to-context
registry and no automatic lookup by recyclable descriptor number.

A positive return advances exactly that many bytes. `-EAGAIN` means no
progress, `-EINTR` permits retry, zero read means EOF, zero write means the
stream cannot advance, and other negative errno values are fatal. A return
larger than the offered span is an I/O error. Adapter callbacks are
nonblocking and cannot retain the caller's borrowed buffers. They must not
advance the byte stream on negative returns. This is a byte-stream interface,
not a message or encryption-record protocol.

The incremental reader (`wd_tcp_reader_receive_transport`) continues to own
header assembly, payload limits, padded `wd_buffer` storage, frame deadlines
and structural validation. It publishes one complete message at a time. It
can consume fragmented or coalesced plaintext from a future TLS owner without
assuming that TLS record boundaries match protocol messages. The existing fd
entry point constructs a socket view and uses this same reader. The existing
blocking and polling helpers remain plaintext-only: an adapter must be driven
by its transport owner and cannot rely on raw-fd readability to represent all
available decoded bytes.

## Send paths

- Synchronous framing and both async senders use the common v2 header encoder.
- The async client and server use the shared nonblocking socket transport for
  syscall fallback. The plain path does not allocate an adapter, add a queue,
  or dispatch through a callback.
- The server's owned-payload path uses the same scatter/gather byte ranges for
  syscall fallback and `io_uring` SENDMSG. Both spans are submitted together
  when present. Only the remaining bytes are exposed after a short send.
- The direct io_uring SQE path stays direct. Existing per-channel queue budgets,
  coalescing, message dropping, retained buffers, completion accounting and
  socket pins remain responsible for submission and teardown. No new worker
  threads or wire messages are introduced.

A stream view is not a replacement for a socket pin. Queued plaintext sends
continue to use the existing `wd_socket_pin` duplicate and SO_COOKIE matching
rules; a recycled fd cannot redirect pending work. An eventual secure transport
must also associate completions with its authenticated connection generation.

## Next integration steps

Nonblocking connection admission and parallel auxiliary establishment now use
a bounded pending server pool and a shared client connect-and-hello poll loop.
The client does not wait for one connection before initiating the next. The
negotiated RTT bounds auxiliary connect and admission deadlines. Optional media
can fail independently, although client startup waits for the bounded batch to
finish. Selection recovery reuses the single-entry connector. The TLS owner
introduced later must exclusively manage SSL
and BIO state, both inbound and outbound. The adapter may expose *already
verified plaintext* and accept bounded plaintext into that owner's processing
path. Acceptance by an adapter is **not** a ciphertext send completion. A
future secure sender must retain committed ciphertext until completion and
must not reuse the existing plaintext completion callback to claim bytes have
reached the socket merely because TLS accepted them. It must also distinguish
uncommitted media (which can still be dropped) from any bytes committed to
the TLS stream (which cannot be removed).

The existing synchronous fd negotiation functions and direct SQE submissions
are not TLS-capable. They must be migrated to the connection owner before
secure mode can become reachable. This patch deliberately does not expose a
runtime security option or allow partially protected sessions.

Auxiliary deadline policy resides in `wd_config.h`; no new wire fields are
required. The current connect-and-hello implementation is plaintext only.

## TLS engine (patch 25)

`src/security/wd_security_tls.{h,c}` owns a nonblocking TLS engine, independent
of the socket and io_uring. It is compiled only into `waydisplay_security`.
A reusable server context configures the exact ALPN-specific cipher on each
individual SSL object in the ClientHello callback, before cipher selection.
The client offers exactly one ALPN and copies its provisioned public-key pin
into the connection. Both endpoints verify the negotiated version, group,
suite, signature and ALPN after Finished; the client pin is verified during
certificate validation. Session tickets, cache/resumption, early data and
compression are disabled. TLS established is **not** WayDisplay authenticated
or bound; no production listener or client is switched to this engine yet.

An exclusive connection owner drives the following operations:

1. Create the engine using monotonic milliseconds; enforce its absolute
   handshake deadline even if no socket becomes ready.
2. Feed received ciphertext only up to `wd_security_tls_input_space()`;
   retain any unconsumed suffix or limit the socket receive length.
3. Call `wd_security_tls_handshake()` until established or terminal failure.
   Drain outgoing ciphertext after each step, including steps returning
   `-EAGAIN`. Retain drained bytes and offsets through send completion.
4. After verified TLS establishment, the future authentication/binding parser
   may consume plaintext with `wd_security_tls_read()`; do not dispatch normal
   application messages until the respective admission policy succeeds.
5. Submit plaintext with `wd_security_tls_write()`. It accepts at most one
   TLS record per call; preserve the unaccepted suffix. Starting a new write
   requires space for a maximum TLS record in the outbound BIO, leaving reads
   possible under backpressure. A retry of an outstanding SSL write must use
   the same bytes and length (address may move); the queue cannot discard it.
6. Check `wd_security_tls_retry_operation()` after `-EAGAIN`. Retry the indicated
   operation after feeding/draining the BIO. A read blocked on TLS-generated
   output must retain its destination buffer and length; a read waiting only
   for input does not block writes. Do not blindly spin on `-EAGAIN`.
7. Feed all received ciphertext before signalling TCP EOF. A TLS close_notify
   is clean EOF; unannounced TCP EOF and authentication failures are fatal.
   Once application traffic has drained, drive shutdown, flush close alerts
   and enforce an owner-managed shutdown deadline. On failure abort the whole
   connection, never resume from a partially consumed stream.

The BIO pair divides `WD_SECURITY_TLS_PENDING_BYTES` equally between inbound
and outbound ciphertext (128 KiB per direction at the default). This is a
bound on the BIO rings, not all OpenSSL memory; certificate list limits and
OpenSSL internal record/handshake storage are separate. The future owner must
also count retained ciphertext, queued plaintext, reserved output and in-flight
I/O against channel budgets. The engine performs no application-level heap
allocation per read/write, but OpenSSL internal allocations have not been
instrumented. It neither owns sockets nor launches workers. The adapter will
be connected to the existing framing/async queue ownership in later patches;
calling TLS directly from the existing concurrent raw-fd paths is forbidden.

TLS KeyUpdate and record budgets are implemented; see [key rotation](key-rotation.md).
Drive `wd_security_tls_rekey_step()` after BIO progress and before waiting,
and include its deadline in the event loop. This standalone engine is not a
production security mode; production ownership and integration remain required. The memory BIO regression suite
exercises every channel class, fragmented ciphertext, read/write backpressure,
profile rejection, wrong pin, timeout, tamper and clean/truncated shutdown.

See OpenSSL's [nonblocking TLS guide](https://docs.openssl.org/3.5/man7/ossl-guide-tls-client-non-block/)
and [BIO pair documentation](https://docs.openssl.org/3.5/man3/BIO_s_bio/)
for the retry and buffering contracts.

## Authenticated control owner (patch 28)

See [control transport](control-transport.md) for the nonblocking socket
owner, admission boundary and retained frame/ciphertext lifecycle. This
component uses the common reader and transport adapter on real TCP sockets.
The production io_uring senders and listener remain plaintext-only until
complete secure-session integration.

## Bound input and selection (patch 29)

See [auxiliary transport](auxiliary-transport.md) for the binding/legacy hello
sequence, application activation boundary and independent selection recovery.
Control and auxiliary owners share the bounded ciphertext socket pump. The
production socket/queue migration remains outstanding.
