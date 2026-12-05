# WayDisplay security protocol v1 — implementation specification

The authenticated profile is available on both runtime endpoints when built
with the optional security backend. See [runtime configuration](runtime-configuration.md).
The keywords MUST, MUST NOT and SHOULD describe requirements for the subsequent
implementation. The existing application protocol remains version 2; the
security profile has a separate version. The approved security plan is the
roadmap; this specification supersedes its draft wire and policy examples.

## 1. Scope and configuration ownership

Security is optional. `WAYDISPLAY_ENABLE_SECURITY`
defaults OFF in generic builds; Arch packaging will enable it. Ubuntu and RHEL
packaging are out of scope. Security OFF retains the existing protocol, no TLS
sniffing, workers, crypto allocation or extra copies. Security REQUIRED means
all negotiated channels and probes are protected, with no plaintext or
classical-only fallback. A listener uses exactly one policy for its lifetime.
The CLI selects this profile with `--security required`. Security-disabled builds
reject that policy during argument parsing.

`include/waydisplay/wd_config.h` is the sole owner of build-time policy:
`WD_SECURITY_*` controls default policy, password and Argon2 cost, admission,
queue budgets, timeouts, replay sizing and key usage. Tune there, rebuild and
run tests. Do not duplicate defaults in implementation files, add environment
aliases or add CLI switches for crypto algorithms, replay, KDF cost, limits or
rekey thresholds. Connection-specific security policy and trust/identity
selection may be runtime options. Private keys, pins and password verifiers are
external credential data, never header constants. Protocol identifiers, field
widths, key/tag sizes and fixed profile ceilings below are protocol definitions,
not knobs. Fixed wire layouts, identifiers and key widths are declared in
`include/waydisplay/wd_protocol.h`; multi-byte wire fields use byte arrays.
The build option makes the profile available. Runtime policy selects which transport opens sockets.
Arch installs the management utility; local provisioning and preflight checks
do not authorize production network activity.

Performance is first: compress before encrypting; authenticate before parsing
inner messages, decompressing or decoding. No traffic-concealment padding,
fixed-size buckets, cover traffic, security-layer UDP retransmission, added
media buffering or artificial delays. Synthetic bytes for MTU probes are not
traffic-concealment padding. Keep existing io_uring transports, independent
TCP channels and tile repair. Use reusable EVP contexts, preallocated buffers,
no per-packet heap allocation or logging in the steady state. Measure the
production packet path, not just bulk EVP throughput.

Threats: passive recording (including harvest-now/decrypt-later), active MITM,
impersonation, downgrade, replay, forged input, stale channel/session injection,
UDP reflection, malformed messages, resource exhaustion and asynchronous nonce
reuse. Trusted endpoints and correct OS/crypto implementation are assumed.
Traffic sizes/timing, addresses, activity and compression-related leakage are
accepted. No sandbox, account federation, PAKE, multi-user ACL, migration or
post-compromise recovery guarantee. An authenticated client retains existing
remote launch and control privileges. Password verifier theft permits offline
guessing. An on-path attacker can always drop traffic; bounded resource use is
not a guarantee of availability.

## 2. Cryptographic profile and trust

| Purpose | Required algorithm |
| --- | --- |
| All TCP handshakes | TLS 1.3, X25519MLKEM768, server ML-DSA-65 |
| Control/status/input/selection | TLS_AES_256_GCM_SHA384 |
| Video/audio | TLS_CHACHA20_POLY1305_SHA256 |
| UDP tiles, path validation, MTU and throughput | AES-256-GCM, 96-bit nonce, 128-bit tag |
| Application key schedule | HKDF-SHA-384, HMAC-SHA-384 |
| Password verifier | Argon2id v1.3 |

Use native OpenSSL >=3.5 with capability checks for these exact algorithms.
Do not implement primitives. Configure only the specified group, suite and
ML-DSA-65 signature algorithm per connection; verify negotiated properties
and proof of server private-key possession. Require full TLS handshake for
every connection, no PSK resumption, tickets, early data, classical fallback,
or TLS compression. The TLS suite determines its own hash; application HKDF
SHA-384 does not replace the TLS schedule. AES-GCM uses counter-mode internally;
known plaintext including uniform tiles is safe only with correct key/nonce
ownership. No GCM-SIV alternative negotiated in v1.

Generate a self-signed ML-DSA-65 server certificate with OS-backed randomness,
validity interval, digitalSignature key usage, serverAuth EKU, CA=false, and
corresponding private key. Client trust is an explicitly provisioned pin of the
DER SubjectPublicKeyInfo: `mldsa65-sha384:` followed by 96 lowercase hexadecimal
characters of SHA-384(SPKI), no separators. Trust records are scoped to the
configured IPv4 endpoint and TCP port. Pinning is the identity check in this
private trust model (not public DNS PKI). Require exactly one self-signed leaf,
correct key type, self-signature, validity, key usage, EKU, no unsupported
critical extensions, and successful TLS CertificateVerify and Finished. Verify
pin in constant time. Do not disable verification and inspect the certificate
after sending credentials. Explicit out-of-band provisioning; unknown/changed
pin fails closed. Renewal may reuse pinned SPKI; key rotation requires explicit
trust replacement. No automatic TOFU or pin overwrite.

Identity and credentials live under `$XDG_CONFIG_HOME/waydisplay/security/`
(default `~/.config/waydisplay/security/`). Directory 0700; private key,
verifier and trust files 0600, owner-checked, no symlink traversal, atomic
replacement. Implemented `waydisplay-security init`, `set-password`, `fingerprint`,
`trust SERVER_IPV4:PORT FINGERPRINT` utility. See [identity provisioning](identity.md) and [password credentials](credentials.md) for the implemented local storage layout and commands. Passwords from no-echo prompt or
explicit secure input, never argv, default environment, or logs. No silent
normalization/truncation. Default password length 1..1024 bytes, no NUL;
provision and authenticate the identical bytes. Client may hold password in
memory for automatic reconnect only by explicit choice, no default disk cache.

Verifier file format: ASCII PHC string, one line, no trailing data except an
optional LF: `$argon2id$v=19$m=<decimal>,t=<decimal>,p=<decimal>$<salt>$<hash>`.
Salt and digest are unpadded standard Base64, canonical encoding, respectively
16 and 32 bytes. Decimal fields positive canonical (no leading zero), bound
memory to `WD_SECURITY_ARGON2_MAX_MEMORY_KIB` (262144 KiB), iterations to
`WD_SECURITY_ARGON2_MAX_ITERATIONS` (10), lanes to
`WD_SECURITY_ARGON2_MAX_LANES` (16), memory >=8*lanes; check
size and all parameters before allocation. Provisioning defaults are
`WD_SECURITY_ARGON2_*` (65536 KiB, 3 iterations, 4 lanes). Verification accepts
bounded stored parameters, compares digest constant-time and clears secrets.
Use one execution thread per KDF job independently of the stored lane count;
worker admission accounts for the maximum stored memory cost.
Use bounded worker pool (default 2, 4 pending), absolute deadlines, per-source
and global token buckets (defaults in config; one token per admitted password
attempt, no refund; refill by monotonic time, capped at burst), bounded source
rate table; unknown source at table capacity must not bypass global throttling.
Count unfinished/abandoned worker jobs until retirement, even if socket closes.
See [authentication implementation](authentication.md) for the bounded worker
pool and standalone control TLS authentication state machine (patch 26).

## 3. TCP admission and framing

Connection states: ACCEPTED -> TLS_ESTABLISHED -> AUTHENTICATED (control) or
BOUND (auxiliary) -> NEGOTIATING -> ACTIVE -> CLOSED. Fatal errors/timeouts
close the affected connection. Before control authentication no application
hello, remote launch, resize, session replacement, media allocation or bulk
UDP. Local startup application launch is not a remote request. Existing
session must survive unauthorized connection attempts. Bounded pending
connections, per-source limits and absolute handshake/auth/bind/negotiation
deadlines use config; partial progress cannot indefinitely renew deadlines.
Do not block a compositor or active network thread on admission or Argon2.

The shared TCP listener selects class from exactly one offered ALPN name:

| Class code | ALPN | Cipher |
| ---: | --- | --- |
| 1 | `waydisplay-sec/1/control` | AES |
| 2 | `waydisplay-sec/1/input` | AES |
| 3 | `waydisplay-sec/1/selection` | AES |
| 4 | `waydisplay-sec/1/video` | ChaCha20 |
| 5 | `waydisplay-sec/1/audio` | ChaCha20 |

Inspect ClientHello before cipher selection, configure class-specific SSL
context/policy and verify final ALPN, group, signature and suite. Test callback
ordering on Arch. ALPN is an untrusted routing hint, not authorization. Each
auxiliary connection has a separate TLS context and independent keys.

Security messages inside TLS use this 12-byte header, explicit little-endian
unsigned integers (as existing protocol v2), no native struct memcpy:

| Offset | Width | Value |
| ---: | ---: | --- |
| 0 | 4 | ASCII `WDSC` (57 44 53 43 hex) |
| 4 | 2 | security version = 1 |
| 6 | 2 | security message type |
| 8 | 4 | payload length, excluding header |

Maximum security payload 1026 bytes. Legacy application framing (`WD_TCP_MAGIC`,
12-byte header, version 2) remains intact inside TLS. The TLS plaintext parser
uses magic to distinguish these frames, and validates class, state and bounds
before dispatch. No security frame on the plaintext listener. Unknown magic,
version/type, wrong length, illegal direction/state or reserved bits cause
connection closure. No arbitrary resynchronization by scanning stream bytes.
The control frame limit does not override existing application frame/media
limits. TLS record boundaries have no application message semantics.

All subsequent multi-byte fields are LE, including KDF contexts and packet
numbers. `sid` is 16 opaque random bytes generated after successful password
verification (CSPRNG; never reuse an active sid). `instance` is a nonzero u64
strictly increasing per auxiliary class within sid, allocated by client; no
wrap. Local generation-bearing connection handles are not transmitted. Exact
security payload layout, in field order (no alignment/reserved bytes unless
listed):

| Type | Name | Direction / channel | Payload |
| ---: | --- | --- | --- |
| 1 | AUTH_REQUEST | C->S control | u16 password length, password bytes |
| 2 | AUTH_OK | S->C control | sid[16] |
| 3 | AUTH_FAIL | S->C control | empty; close after bounded flush |
| 4 | BIND_REQUEST | C->S auxiliary | sid[16], class u8, instance u64, proof[48] |
| 5 | BIND_OK | S->C auxiliary | sid[16], class u8, instance u64 |
| 6 | PATH_OFFER | S->C control | sid[16], domain u8, server UDP port u16, client UDP port u16 |
| 7 | PATH_OK | S->C control | sid[16], domain u8 |
| 8 | REKEY_PREPARE | key sender -> receiver, control | sid[16], domain u8, direction u8, old epoch u32, next epoch u32 |
| 9 | REKEY_READY | key receiver -> sender, control | same as PREPARE |
| 10 | REKEY_ACTIVATE | key sender -> receiver, control | same as PREPARE |
| 11 | REKEY_REQUEST | key receiver -> sender, control | sid[16], domain u8, direction u8, current epoch u32 |

AUTH_REQUEST exactly once after verified control TLS; password length must equal
remaining payload, 1..local configured maximum <=1024. Wrong credentials use
AUTH_FAIL; malformed requests close. AUTH_OK is the authorization boundary;
only afterward derive application keys and accept legacy CLIENT_HELLO. Auth
failure must not disclose verifier or rate-table state. Auxiliary BIND_REQUEST
is first message; require current authorized sid, allowed negotiated class,
strictly newer instance than any accepted for that class, verified proof and
matching ALPN. Pending candidates cannot supersede accepted instances until
atomic commit; stale completions cannot replace newer ones. BIND_OK is an
authenticated acknowledgement on the same TLS connection; client checks exact
sid/class/instance before application traffic. Existing channel hello follows
binding; correlation token never serves as a credential. No extra server HMAC
needed because server identity and BIND_OK are authenticated by auxiliary TLS.
Input and selection consume their class-specific legacy hello after binding.
Their application messages are gated on both the current committed binding
and the parent ACTIVE state; see [auxiliary transport](auxiliary-transport.md).
Parallelize eligible connections after their configuration/offer dependencies;
no sequential 500 ms raw accept waits. Full reconnect repeats password auth,
creates fresh sid and keys. Auxiliary reconnect uses fresh TLS and instance,
no password retransmission. Control loss invalidates all associated channels.

## 4. Key schedule and channel binding

`E(ssl,label,context,n)` is the TLS exporter with context present, exact ASCII
label bytes excluding NUL, exact context bytes, output n. Call only after
handshake verification, and after AUTH_OK for session root. `Expand` is RFC
5869 HKDF-Expand SHA-384 (expand-only, 48-byte PRK). Use exporter output directly
as pseudorandom PRK, no implicit salt/extract, no TLS traffic key extraction.
`||` means concatenation of exact bytes. `A(s)` means ASCII with no NUL.
`V` is LE16(1). Root and binding key:

```
root = E(control, "EXPORTER-WayDisplay-v1-root", V || sid, 48)
Kbind = Expand(root, A("WDSEC1 binding") || V || sid, 48)
ctx = V || sid || U8(class) || LE64(instance)
aux = E(auxiliary, "EXPORTER-WayDisplay-v1-aux", ctx, 48)
proof = HMAC-SHA384(Kbind, A("WDSEC1 client bind") || ctx || aux)
```

HMAC output full 48 bytes; constant-time comparison. Direction code 1=S->C,
2=C->S. UDP domains 1=main, 2=MTU. Initial epoch zero, u32 no wrap. Derive
separate direction/domain/epoch keys:

```
info = V || sid || U8(domain) || U8(direction) || LE32(epoch)
key = Expand(root, A("WDSEC1 udp key") || info, 32)
iv  = Expand(root, A("WDSEC1 udp iv") || info, 12)
nonce = iv XOR (00 00 00 00 || LE64(packet_number))
```

Separate labels and fixed encodings ensure disjoint contexts. TLS KeyUpdate
never changes root. A full reconnect creates independent root; exporter-derived
rotations alone do not heal root compromise. Do not use password/verifier as
key material. Erase secrets after last legitimate in-flight reference retires.
Test vectors in `vectors.md` use synthetic exporter values, not actual TLS
handshake transcripts; integration tests must also exercise real exporters.

## 5. UDP wire format and ownership

The packet-protection implementation and its ownership contract are described
in [UDP packet protection](udp-transport.md). Replay is enforced inside
authenticated open. The [path owner](path-validation.md) enforces endpoint
validation and class/phase bulk gates; production transport integration remains
a separate stage.

One UDP datagram contains one protected inner packet. Exactly 32 bytes of
added overhead, no padding. Outer header (16 bytes) is AAD as transmitted:

| Offset | Width | Field |
| ---: | ---: | --- |
| 0 | 2 | ASCII `WD` (57 44 hex) |
| 2 | 1 | version 1 |
| 3 | 1 | packet class |
| 4 | 4 | epoch LE32 |
| 8 | 8 | packet number LE64 |
| 16 | N | ciphertext |
| 16+N | 16 | GCM tag |

| Class | Domain | Direction | Inner plaintext |
| ---: | --- | --- | --- |
| 1 TILE | main | S->C | Existing serialized tile fragment |
| 2 THROUGHPUT | main | S->C | Existing throughput probe tile packet |
| 3 MTU | MTU | S->C | Existing MTU probe tile packet |
| 4 MAIN_CHALLENGE | main | S->C | random token[16] |
| 5 MAIN_RESPONSE | main | C->S | same token[16] |
| 6 MTU_CHALLENGE | MTU | S->C | random token[16] |
| 7 MTU_RESPONSE | MTU | C->S | same token[16] |

Derive direction from local role, domain from class and validated path; no
peer-selected key lookup beyond these classes and bounded epoch slots. No
cleartext sid required: current authenticated session selects keys, distinct
root prevents cross-session decrypt. Main shares one sender allocator between
path challenge, throughput and tile sends; separate MTU socket has separate
domain keys. Counters start zero on newly derived keys only. Reserve each
number exactly once before sealing, including probes, failed seal, cancelled
submission and stale work. No reset on resize, tile repair, stream switch,
fd reuse or reconnect without new key. Serialize or use atomic reservation of
number and all usage budgets; no race at hard ceiling. Each worker owns EVP
context and immutable key reference. Seal directly into owned buffer where
practical. Failed seal consumes number and budgets; clear output. Kernel retry
may retry exact ciphertext within bounded lifetime; any new logical repair
uses fresh number. CQE/cancellation/zero-copy notifications govern buffer and
key-reference lifetime; never roll back sequence or publish to recycled fd.

IPv4 maximum UDP payload is 65507 bytes, thus N <=65475. Reject lengths below
33 or above max, and packet numbers >= 2^22 (fixed v1 sender ceiling),
before crypto; class-specific exact/min lengths apply after
verification. Before replay mutation or dispatch, validate endpoint, allowed
class, available epoch, then authenticate using full tag. Decrypt into private
or owned staging, never expose before success. Read-only replay precheck is
permitted; after tag verification atomically recheck and mark (single receive
owner preferred). Reject duplicate or too-old numbers without delivery. A
forged high number cannot advance the bitmap. Authenticated malformed inner
frames may consume a number but never mutate application state. Validate inner
session/content/fragment fields and class-specific sentinel; only then dispatch.
No repair response to unauthenticated packets. No per-packet logs.

Replay window is local receiver policy, power of two 1024..1048576 packets;
default 65536. No window-size negotiation required (does not affect encoding).
Before bulk traffic size from expected peak packet rate, differential delay
and safety margin (config); after verified probes may increase size while
preserving replay history and never reopen rejected older numbers. Track an
explicit monotonic lower accepted bound; new unrepresented old entries remain
ineligible. Do not shrink in an active epoch. Cap at local max; late packets
outside the window use existing repair. Circular bitmap indexed by sequence
modulo window, clear newly entered slots on forward jump, full clear for jump
>=window. Work bounded by window words, constant for normal advancement;
checked arithmetic, no allocation/packet buffering based on untrusted number.
Retain separate replay state for each receive epoch.

## 6. Endpoint validation and encrypted probes

After AUTH_OK and existing CLIENT_HELLO, choose the main UDP socket and the
separate DF MTU socket. Send PATH_OFFER on control TLS for each path, using
actual local server port and advertised client port; peer IP is the control
TCP peer IP (IPv4 only). Client listens on its negotiated UDP port, permits
only offered server endpoints; server accepts responses on the socket that
sent the challenge, from the advertised client IP/port. Send unpredictable
16-byte token ONLY in the encrypted UDP challenge, never via TCP. A response
must authenticate, echo exact token, arrive from expected endpoint/domain
before absolute expiry. Tokens are single-use; retry with a new token/number
at configured cadence and cap. At most one live token per path, no bulk sends
or unsolicited responses before validation. PATH_OK records server's success;
receiver also checks authenticated control state. No automatic migration;
endpoint change requires fresh session or explicit revalidation before bulk.
Failed main validation prevents streaming; failed MTU validation may use a
conservative secure payload on the validated main path, never plaintext.

Keep existing MTU and throughput start/result messages inside control TLS.
Only one MTU probe round and one throughput round per authenticated session,
no repeated report accepted, no probe before authorized path. All synthetic
payloads use the exact production AES-GCM sealer/open path and owned buffers;
probe keys/counters follow the mapping above. No separate authenticated-only
probe format. A peer can lie about its results, so clamp them to sent sizes,
counts, local budgets and phase. Preserve DF for MTU probes and existing
fallback on loss, not a guaranteed precise inference from one lost datagram.

For candidate IPv4 MTU M (20-byte header, no options), maximum tile payload
is M - 20 - 8 - 32 - 44. At M=1500 it is 1396 (plaintext 1428). At max IPv4
MTU 65535, it is 65431. Use checked subtraction and clamp before allocation.
Current MTU probe header is 36 bytes (no input-sequence extension). To test
exact wire length M, its synthetic data is M - 20 - 8 - 32 - 36 bytes; report
usable tile payload after subtracting the full 44-byte header, not the 36-byte
probe header. This is a required correction to current probe construction;
no extra padding on application datagrams. Keep candidate range and local
fallback policy in config. Subtract envelope once only. Throughput probe uses
selected tile payload budget, actual header length, encrypted wire accounting
and verified receive counts; preserve `WD_THROUGHPUT_PROBE_DURATION_MS` and
safe bandwidth policy. Reuse production send/receive scheduling instead of
adding a second benchmark; count actual successful sends and authenticated
unique receives (legacy probe fragment IDs repeat; crypto sequence does not).
No separate crypto benchmark round trip or extra probe round beyond the
existing negotiation, path validation and key setup. Tile data and repair
use the same packet owner via the [encrypted tile interface](encrypted-tiles.md). See the
[encrypted probe component](encrypted-probes.md) for the completion and report
normalization interfaces.

## 7. Usage ceilings and rekey

These are conservative v1 engineering ceilings, not a proof of the complete
multi-user protocol. Independent cryptographic review of cumulative bounds
remains required before production enablement. RFC 9001 Appendix B uses a
2^23 confidentiality packet limit for messages approaching 2^16 bytes; our
AAD is 16 bytes and max plaintext 65475 bytes, at most 4096 GHASH blocks per
operation including length block. We choose lower per-direction/domain/epoch
limits and bound both attempted seals and attempted opens independently.
Never increase ceilings based on remote negotiation or benchmark results.

| Resource per UDP key, separately per local sender/receiver | Soft default | Hard profile maximum |
| --- | ---: | ---: |
| AEAD invocations (incl failures) | 2^21 | 2^22 |
| Plaintext/ciphertext bytes (excluding outer header/tag) | 2^33 | 2^34 |
| GHASH blocks (1 AAD + ceil(N/16) + 1 length) | 2^29 | 2^30 |
| Failed opens | request rotation when failure budget is exhausted or earlier under local policy | 2^18 |
| Age since local key install | 3300 s | 3600 s |

Charge full length before invocation; checked arithmetic; no operation that
would exceed any bound. Receiver counts attempted opens including invalid tags,
not packets cheaply rejected without EVP. All seal attempts consume sequence.
These limits are configured by `WD_SECURITY_UDP_REKEY_*`; static assertions
prevent raising above v1 ceilings. Receiver exhaustion stops that key and
requests rotation (or closes if not possible); invalid traffic may cause DoS,
not nonce reuse or bypass. Soft thresholds can be moved earlier automatically
based on observed peak packet/block/byte rate and RTT/control queue estimates,
reserve headroom for control retransmission and pending reservations. At high
packet rate the packet cap can dominate; never assume an ACK arrives by the
hard limit. Stop UDP sealing when exhausted; control remains protected and
existing repair handles skipped work once a new key is ready. Do not buffer
unbounded stale frames. If transition times out, fail the session/reconnect.

Per domain/direction: at most current, previous and prepared-next receive
states. Key sender sends REKEY_PREPARE(current,next=current+1), receiver checks
state and derives next before REKEY_READY. No skipped or wrapped epoch. Sender
may initiate at soft threshold or on receiver REKEY_REQUEST; duplicate exact
PREPARE resends READY only while that transition is pending. Duplicate exact
READY/ACTIVATE for current or immediately preceding completed transition is
idempotent; conflicting/stale messages otherwise reject. Sender switches new
seals atomically after READY, sends REKEY_ACTIVATE on control before any later
PREPARE for that domain/direction. Receiver promotes on valid ACTIVATE or first
authenticated prepared-next datagram (whichever first); unverified header
cannot promote. ACTIVATE confirms already promoted epoch without resetting
replay/counters. Previous epoch retained at most configured grace from local
promotion, additionally bounded by original usage/age. A new promotion may
retire an older previous epoch early; only one previous epoch. Old in-flight
ciphertext may complete or be dropped, no new seals after switch. Prepared
state expires on transition deadline; any timeout is fatal rather than silently
rolling epochs back. Retire MTU domain after its round/timeout; never reactivate
its key with reset counters. Correctly directed canonical late MTU rekey frames
that crossed retirement are consumed without mutation, response or key installation. Idle main domains rotate before age limit (small
control-only transition), or invalidate and reconnect before using expired key.
Normal rotation does not reset tile/media generations, cause refresh, or wait
for old UDP packets. No per-packet ACK. Reconnect before epoch wrap.

TLS uses standard KeyUpdate. Default initiate at 2^22 encrypted records per
traffic key, hard <=2^23; count records (not write calls or bytes), including
post-handshake encrypted messages, reserve room for KeyUpdate, request peer
update in time, close rather than exceed hard ceiling. Count actual OpenSSL encrypted record headers using the message callback and
reset the directional count on its KeyUpdate handshake message callback.
Reserve conservative bounded-BIO/internal-record headroom before entering
OpenSSL because the callback cannot stop an SSL call mid-record. Verify the
accounting mechanism for the deployed OpenSSL version before enabling the profile. RFC 8446 section 5.5 gives an AES-GCM limit of 2^24.5 full-size records;
our profile applies the conservative lower cap also to ChaCha20. Exclusive TLS
owner drives KeyUpdate including WANT_READ/WANT_WRITE and pending output;
never manually change record nonces. Neither TLS KeyUpdate nor UDP rotation
refreshes exporter root. Fresh hybrid handshake on reconnect is the initial
independent key-establishment boundary.

## 8. Transport ownership, teardown and performance

Introduce common plaintext transport abstraction first; keep existing
application dispatch semantics. See [TCP byte-stream boundary](tcp-transport.md)
for the plaintext transport and ownership contract. TLS adapter owns `SSL` and BIOs on exactly one
execution owner per connection, shared worker across connections, no permanent
thread per channel. Use bounded BIO pair or explicit memory BIO accounting
(`WD_SECURITY_TLS_PENDING_BYTES`, existing per-channel pending-byte limits);
count plaintext, ciphertext and reserved output; backpressure before committing
more records. TLS read may generate writes and vice versa. Honor OpenSSL retry
buffer/length semantics, partial writes and TLS close. Never drop committed
stream bytes; stale media is dropped BEFORE TLS or channel closed. Retain
immutable ciphertext and offset until io_uring completion. Cancellation and
fd reuse carry local generation handles; retire stale completions and secrets
safely. See [session lifecycle](session-lifecycle.md) for the bounded replacement
registry and completion ownership contract (patch 38). Keep input/control independent of media pressure and Argon2 work.

Control loss revokes all auxiliary authorization, UDP state and remote held
input. Failed auxiliary connection can rebind only if current sid remains
valid; video may fall back to encrypted tiles, audio may disable. Wrong pin,
profile mismatch, auth failure or downgrade closes without automatic plaintext
retry; incorrect password requires bounded retry/user action. Temporary
network failure can reconnect with fresh TLS and password, then existing
framebuffer bootstrap. Clean secrets on success/failure/shutdown; no raw keys,
passwords, proofs or plaintext content in diagnostics. Do not log per packet.

See [local telemetry and memory lifecycle](telemetry.md) for owner snapshots,
retirement accounting and the core-dump exclusion policy (patch 40).
Aggregate existing telemetry: sealed/verified packets, useful and ciphertext
bytes, actual sends, auth/replay/too-old drops, queue pressure, epochs and
rotation duration, probe duration and goodput. Optional batch-level CPU timing;
no per-packet time syscall. Cipher throughput benchmark (patch 19) on Arch:
64/128/256/512/1024/1400/8900-byte payloads, reusable contexts, 1/2/4/8 workers,
1/2.5/10 Gbps goals, seal/open, p50/p95/p99 and CPU cycles/packet/byte. UDP
baseline >=1 Gbps on reference hardware, characterize 10 Gbps, target <1 ms
added LAN p95 input-to-present latency, no structural plaintext regression.
These are engineering targets, not measured results or grounds to reopen the
approved AES-GCM selection. See [offline AEAD benchmark](benchmarks.md) for
workloads, metrics and measurement boundaries. Throughput probe measures protected end-to-end
capacity, not pure cipher throughput without separate instrumentation.

## 9. Implementation and validation

Follow the approved patch 17–45 roadmap. Patch 17 adds this specification and
configuration policy only. Patch 18 introduces OpenSSL capability/build
interfaces and wire declarations; patch 19 benchmarks; later patches add trust, credentials, common
transport/admission, TLS, all reliable channels, UDP, rekey and reconnect.
Do not activate production REQUIRED before every enabled channel is protected.
No Pixman/damage capture work. Source integration: `src/common/wd_net.c` framing,
`src/server/wd_server_net.c` negotiation/MTU/throughput and listener,
`src/server/wd_async_tcp.c`, `src/client/client_async_tcp.cpp`,
`src/client/client_transport.cpp`, `src/client/client_net.cpp`, existing async
UDP send/receive, tile repair and media queues. Keep crypto types private to
security module; compositor and SDL remain transport consumers.

See [adversarial authentication and binding tests](adversarial-tests.md) for
the component and socket-loopback regression coverage added in patch 41.

Required tests: exact vectors, C/C++ config checks, profile rejection, pin
mismatch before credentials, wrong password/rate-limit/slow connection,
pre-auth side effects forbidden, stale auxiliary binding, TLS partial I/O and
key updates, UDP nonce/counter ownership under cancellation, known plaintext,
invalid tags/high forged sequence, replay/large jump/wrap, out-of-order epochs,
MTU size boundaries and correct overhead, path spoofing, encrypted probe
accounting, reconnect and old session injection, resize and media transition,
resource exhaustion, fuzz/sanitizers. Run actual io_uring transport under
netem at 1/3/30/100/250/500 ms RTT, 0–15% loss, jitter, reorder/duplicate/burst
loss, MTU changes and concurrent control/media. Compare same plaintext and
secure workloads. Full Arch builds and independent crypto review required;
this specification is not a certification or claim of implementation safety.

## References

- [NIST FIPS 203 (ML-KEM)](https://csrc.nist.gov/pubs/fips/203/final),
  [FIPS 204 (ML-DSA)](https://csrc.nist.gov/pubs/fips/204/final),
  [SP 800-38D](https://csrc.nist.gov/pubs/sp/800/38/d/final).
- [RFC 8446 TLS 1.3](https://www.rfc-editor.org/rfc/rfc8446), including its
  successors and updates; [RFC 5869 HKDF](https://www.rfc-editor.org/rfc/rfc5869),
  [RFC 9106 Argon2](https://www.rfc-editor.org/rfc/rfc9106).
- [RFC 9001 §6.6 and Appendix B](https://www.rfc-editor.org/rfc/rfc9001)
  (reference bounds, not a direct proof for WayDisplay),
  [RFC 8899 DPLPMTUD](https://www.rfc-editor.org/rfc/rfc8899).
- [OpenSSL TLS configuration](https://docs.openssl.org/3.5/man3/SSL_CONF_cmd/),
  [exporters](https://docs.openssl.org/3.5/man3/SSL_export_keying_material/),
  [EVP](https://docs.openssl.org/3.5/man3/EVP_EncryptInit/).
