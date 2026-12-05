# Authenticated UDP path validation

The path owner (`wd_security_path.{h,c}`) connects the existing authenticated
control owner and UDP AEAD/replay owners. It is not a production socket
scheduler. The network owner serializes both paths and their control session,
services their deadlines on monotonic time, and supplies actual receive
completion metadata. The authenticated peer IP is taken from the TCP peer;
the client's port is taken from its first `CLIENT_HELLO`. The server obtains
its actual UDP port from a bound, unconnected IPv4 datagram socket. The
server's MTU socket must have DF enabled (`IP_PMTUDISC_DO` or `PROBE`), and
its advertised port must differ from the main port. The client uses its
advertised unconnected UDP socket for both paths. Descriptors must remain
stable until path retirement and completion retirement; no reuseport
ambiguity, descriptor replacement or automatic NAT rebinding is supported.

## Control messages and proof

Only admitted control TLS enables the mixed frame reader. It recognizes
exact-size `PATH_OFFER` and `PATH_OK` records with the security magic and
version, alongside the existing application frames. It consumes these
internally, never returning them for application dispatch. The plaintext and
auxiliary readers remain strict application readers. No token is sent in
control TLS. The offer and acknowledgement contain the authenticated session
ID, and the offer contains the domain and actual advertised ports. Incorrect
session ID, wrong direction, invalid domain, duplicate offers/acknowledgements,
port mismatches, and acknowledgement without a locally prepared response are
rejected. Only a server can send the offer and acknowledgement; offers are
restricted to negotiation. No arbitrary security frame queue is exposed.

A path claims its initial send and receive epoch owners once, using the same
keys, packet numbers, and replay state for challenges, responses, probes and
subsequent tile traffic. Creation after an offer has already been issued is
not permitted; failed partial construction does not release nonce claims.
The server generates a random 16-byte token, seals it in the correct domain,
and sends only to the offered client endpoint. The client checks the actual
socket, source IP and port before opening the datagram, accepts only the
expected challenge class, and returns the token in a freshly sealed response.
The server performs the same endpoint checks before AEAD and requires the
current live token in constant time. An authenticated old response may consume
its replay number but cannot validate the path. Duplicates, bad tags, wrong
classes, expired tokens and unexpected endpoints cannot produce responses.
Client responses are capped and reordered older challenges do not elicit
additional responses. A retry generates a new token and consumes a new packet
number, even if the send is subsequently cancelled; only a kernel retry of
identical immutable ciphertext may reuse a packet number.

`WD_SECURITY_PATH_TIMEOUT_MS` (5000), `WD_SECURITY_PATH_RETRY_MS` (1000) and
`WD_SECURITY_PATH_MAX_ATTEMPTS` (3) are existing configuration policy. The
server deadline starts when the offer is queued, the client deadline on
receipt. A new retry invalidates the earlier token; the last token remains
eligible until absolute expiry. A valid response is necessary but not
sufficient for bulk: the server must queue PATH_OK before its deadline and
submit it to TLS; the client must receive PATH_OK before its own deadline.
Control backpressure is bounded by existing frame/negotiation limits. Because
TCP and UDP arrival order is independent, the client may discard a bulk
packet that arrives before PATH_OK; the probe scheduler must order its
control messages and handle loss. A late MTU acknowledgement cannot reopen a
failed path. Main path failure prevents ACTIVE; retiring an installed main
path revokes the control session. An offered MTU path must be confirmed or
expire before ACTIVE. Its failure permits conservative secure fallback on
validated main, never plaintext. Retired MTU cannot be recreated. Full
reconnect is required for endpoint changes; no migration is implemented.

## Bulk interface and integration

Use [the encrypted probe owner](encrypted-probes.md) for MTU and throughput
negotiation and [the encrypted tile interface](encrypted-tiles.md) for
active main-path tiles, rather than creating another packet owner. Probes
require validated path and admitted START/RESULT round state; generic bulk
entry points cannot bypass those checks. The client checks source and local
descriptor before AEAD. No new per-packet allocation, queue, lock, or payload
copy is added to the bulk path. A trusted local packet-rate estimate may grow
the receive bitmap after verified throughput. Actual production socket I/O,
send completion/generation ownership remain subsequent integration work.
[Key rotation](key-rotation.md) preserves the validated endpoint and counters
for each retained epoch. The caller must not bypass these gates using the
low-level UDP API or send arbitrary data using the peer address accessor.
The caller must retire failed paths instead of polling an expired deadline
repeatedly. Children must be destroyed before control and their borrowed
sockets must not be closed or recycled while still referenced.

Loopback regressions use real hybrid TLS and bound UDP sockets to exercise
both domains, lost/reordered retries, incorrect sources and receiving socket,
corrupted tags, duplicate challenges, stale tokens, proof/acknowledgement
ordering, nonce continuity into probe and tile classes, optional MTU timeout,
activation gating and control revocation. A separate incremental reader test
ensures plaintext does not accept security framing. Probe regressions now exercise the actual probe wire format and report
accounting over loopback. Tile regressions use actual serialized tile fragments and synthetic encoded data.
