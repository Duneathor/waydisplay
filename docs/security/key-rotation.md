# Key rotation

Rotation changes traffic keys, not authenticated session identity, validated
endpoints, tile configuration, media generation or the exporter root. A new
hybrid handshake remains the independent key-establishment boundary. All
operations are serialized with the existing control/auxiliary/UDP owners;
no new threads, per-packet allocations or media queues are introduced.

## UDP

`wd_security_rekey` owns each direction of a validated path. The session key
owner permanently claims increasing epoch numbers before constructing new
keys. Failure to install is terminal; no epoch can be recreated or skipped.
The receiver prepares an independent EVP context and replay bitmap before
queuing READY. Its capacity inherits the trusted local replay sizing. The
sender switches only after READY; old send keys are erased immediately. Old
immutable ciphertext already submitted to the socket may finish or be dropped.
A logical repair always consumes a new sequence in the current epoch.

PREPARE, READY, ACTIVATE and REQUEST use the existing security-v1 wire
structures on admitted control TLS. The one-frame control slot services
rotation before accepting a new application frame. An already retained
application frame is not truncated. ACTIVATE must enter the ordered TLS
stream before the sender completes its transition or issues another PREPARE.
The receiver promotes only on ACTIVATE or a successful AEAD open in the
prepared epoch; later ACTIVATE confirms without resetting usage or freshness.
Only one previous epoch is retained, at most 1000 ms after promotion and
subject to its original age/usage limits. Promotion may retire it earlier.
Exact pending PREPARE and recent completed READY/ACTIVATE duplicates are
idempotent. Incorrect direction, skipped epochs and conflicting transitions
fail closed. An expired transition closes control, including a timeout
observed by the validated UDP path before the event-loop deadline is serviced.

The control deadline includes idle soft-age rotation and previous-key expiry.
Service control after UDP packet batches/completions and explicit early
rotation requests as well as fd/deadline wakes. Existing packet/byte/block/age
soft limits initiate rotation; hard limits continue to reject packet
operations independently. A receiver whose failed-open budget is exhausted
requests rotation. `wd_security_path_request_rekey()` supports trusted earlier
rotation based on peak-rate/RTT headroom; automatic adaptive forecasting is
not implemented here. The old epoch remains usable within its budget during
negotiation; no buffering or per-packet acknowledgement is added. Control
loss and optional MTU retirement immediately erase all path epochs. Correctly
directed canonical late MTU transitions that crossed retirement have no effect.

## TCP

Every TLS channel counts actual outer application-data record headers from
OpenSSL's message callback, not application read/write calls. This includes
post-handshake messages, alerts and KeyUpdate itself. Initial handshake
records use handshake keys; resumption and tickets remain disabled. The
callback for a KeyUpdate handshake message follows its record header; inbound
message callbacks occur after authentication. The corresponding directional
count resets, and the other direction is unaffected until its own update.
OpenSSL manages traffic keys and record nonces.

At the soft count (2^22 records), either direction may initiate KeyUpdate
with a peer-update request. The same owner drives the standard handshake
operation and handles BIO backpressure/retries. A pending automatic response
is explicitly scheduled so a read-only channel need not generate dummy
application data. The absolute rotation timeout is 10 seconds. No application
write is cancelled or replayed due to an update. An SSL operation already
requiring retry retains priority and its original buffer.

The message callback is void and cannot abort an SSL call midway. Before
entering OpenSSL, the adapter therefore fails closed at the configured hard
ceiling minus a conservative per-call reserve. With the default 256 KiB BIO
budget, the reserve is 68,812 record headers (both BIO rings divided by the
minimum five-byte record header, plus 16,384 headers for internal record
staging). Read-ahead is disabled and no other owner can refill the BIO during
an SSL call. The effective default pre-call ceiling is 8,319,796 records;
this is intentionally below the profile maximum of 8,388,608. The callback
also detects an actual overflow. This conservative accounting and the
callback ordering were tested with OpenSSL 3.5.7; review the bound and
provider/library behavior for the deployed version before production enablement.

## Validation and integration boundary

The TLS test covers all channel profiles with fragmented records, actual
record counts, idle peer responses, post-update traffic and timeouts. The
separate `waydisplay.security_tls_record_ceiling` test uses the actual
production thresholds and millions of one-byte encrypted records, testing
both automatic soft rotation and fail-closed pre-call limits. Session-derived
UDP tests exercise forged prepared packets, early promotion, duplicate control
messages, consecutive transitions, independent replay state, grace expiry,
monotonic installation and timeout. The TCP/UDP loopback sends a new-epoch tile
before ACTIVATE and a delayed old-epoch tile during overlap, preserving the
content epoch and rejecting replay after confirmation.

The production server/client registry, io_uring integration, independent
cryptographic review and WAN stress/performance tests remain necessary. This
patch does not enable secure runtime mode or change distribution packaging.
