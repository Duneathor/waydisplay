# WayDisplay optional post-quantum security — implementation plan

**Status:** Design approved in principle; implementation not started.  
**Baseline:** WayDisplay with patches 1–16 applied.  
**Next patch:** 17.  
**Reference platform:** Arch Linux (modern supported OpenSSL, Linux/io_uring).  
**Suggested repository location:** `docs/security/SECURITY_PLAN.md`.

This document consolidates the security architecture, second design review, and subsequent decisions on performance, AES-GCM and probe protection. It supersedes earlier proposals to use AES-GCM-SIV for UDP, leave MTU probes unencrypted, or conceal traffic patterns through padding. It is an implementation roadmap, not a claim that the protocol has been implemented, audited or benchmarked. Patch 17 will turn the remaining draft wire details into a normative specification.

## 1. Objectives and governing principles

WayDisplay is a high-performance remote compositor, not a security product with a remote desktop attached. Security must fit the existing network and rendering architecture. A security mode that renders the application impractical is not useful.

1. Security is optional at build time and runtime. An existing plaintext deployment must continue to operate without OpenSSL or cryptographic overhead when the module is disabled.
2. When security is required, protect every enabled network channel. No fallback to plaintext, classical-only key establishment, unauthenticated auxiliary channels, or unprotected probes.
3. Use standardized post-quantum key establishment and server authentication; use efficient 256-bit symmetric AEAD for traffic. Do not implement cryptographic primitives.
4. Preserve the existing io_uring TCP/UDP model, independent channels, compression, tile fragmentation, content ordering, repair, media scheduling, bandwidth adaptation and reconnect semantics.
5. Loss, duplication, reordering and high RTT are normal operating conditions. The security layer must not require UDP cipher resynchronization, packet ordering, extra media buffering or retransmission.
6. Optimize the actual steady-state workload: preallocated buffers, reusable crypto contexts, bounded queues, minimized copies and no per-packet heap allocation or logging.
7. Encrypt after compression. Authenticate before decompression, decoding, reassembly or application dispatch.
8. No traffic-concealment padding, fixed-size padding buckets, constant-rate cover traffic or artificial delays. Observable traffic characteristics are an accepted trade-off.
9. Target Arch only for new security features. Do not weaken the design for RHEL or Ubuntu; leave those packaging recipes unchanged. Keep the security-disabled build working.
10. Do not modify Pixman capture, framebuffer damage optimization, compositor policy, SDL rendering, or codec functionality as part of this project except at the transport/lifecycle boundaries necessary for security.

## 2. Approved cryptographic profile

| Purpose | Algorithm / protocol | Notes |
| --- | --- | --- |
| Control session startup and full reconnect | TLS 1.3 with `X25519MLKEM768` | Hybrid X25519 and ML-KEM-768; full handshake |
| Server identity | ML-DSA-65 | Explicitly provisioned pinned public key |
| Password verification | Argon2id | Password sent only inside verified TLS |
| Control, status, telemetry | `TLS_AES_256_GCM_SHA384` | Includes negotiation, repair requests and RTT probes |
| Input | `TLS_AES_256_GCM_SHA384` | Independent TCP connection |
| Clipboard and selection | `TLS_AES_256_GCM_SHA384` | Independent TCP connection |
| Tile datagrams and repairs | AES-256-GCM | Independent authenticated datagrams |
| UDP endpoint validation | Authenticated challenge-response | Use the secure UDP envelope; no bulk send before validation |
| UDP MTU discovery | AES-256-GCM | Encrypted synthetic payload through production packet path |
| UDP throughput probe | AES-256-GCM | Same packet path as tiles; measure sustainable protected throughput |
| Video | `TLS_CHACHA20_POLY1305_SHA256` | Independent TCP connection; standard TLS records |
| Audio | `TLS_CHACHA20_POLY1305_SHA256` | Independent TCP connection; standard TLS records |
| Application key derivation | TLS exporter and HKDF-SHA-384 | Domain-separated from TLS traffic keys |
| Auxiliary channel binding | TLS exporter and HMAC-SHA-384 | Proof bound to the new connection and current authenticated control session |

**Important distinctions:** The post-quantum property is supplied by the key establishment and identity algorithms, not by a password or by public-key encryption of each frame. AES-256-GCM uses counter-mode encryption internally; its known-plaintext security depends on correct nonce usage. ChaCha20-Poly1305 is also nonce-sensitive. The media ciphers use TLS record framing rather than an unauthenticated continuous cipher stream. TLS's own key schedule follows its negotiated cipher suite, including SHA-256 for ChaCha20; application HKDF-SHA-384 does not override TLS internals.

AES-GCM is the selected UDP cipher. Predictable black/white tiles, repeated compressed tiles and synthetic probe data are not a reason to change it. A repeated key/nonce pair is catastrophic, however; nonce ownership is a fundamental invariant. GCM-SIV is not an alternate negotiated suite in the initial release. Benchmarks establish performance baselines, not a requirement to reopen the cipher choice.

Use a supported OpenSSL version with native hybrid TLS, ML-DSA and Argon2id (3.5 or newer as a capability floor; validate the Arch package and required algorithms). Restrict the TLS group, protocol version, signature and cipher policies explicitly and verify negotiated results. No external PQ provider is required by the intended profile. Do not claim FIPS certification merely because algorithms are standardized.

## 3. Scope and threat model

### Assets and trust boundaries

- Desktop contents, video, audio, clipboard and selection payloads.
- Input events, command execution, configuration/resize requests, stream-control and recovery messages.
- User password, password verifier, identity private key, pinned public keys, derived secrets and live traffic keys.
- Availability of the active compositor, client, network workers and resource budgets.
- The authenticated control connection is the root of authority for its session. A raw socket, client-supplied identifier, legacy session ID, connection token or UDP source address alone confers no authority.

### In scope

Passive capture including harvest-now/decrypt-later; active man-in-the-middle and server impersonation; downgrade, replay, duplication, malicious packet modification, channel substitution and stale-session traffic; malicious/slow unauthenticated clients attempting resource exhaustion; spoofed UDP endpoints and probe amplification; malformed authenticated messages; accidental nonce reuse under concurrency, reset or reconnect; and security state corruption during asynchronous cancellation and shutdown.

### Explicitly outside the initial scope

- Compromised endpoints, privileged malware, malicious administrators, and physical compromise of live secrets.
- Traffic-analysis resistance: IP addresses, timing, sizes, frequency, activity and compression-related information remain observable. No padding or cover traffic is added.
- Strong guarantees against volumetric denial of service or an on-path attacker dropping every packet.
- Multi-user authorization, sandboxing, remote command restrictions, account federation, PKI automation, PAKE, session tickets, TLS early data, NAT migration and in-session fresh PQ key establishment.

An authenticated client has the remote-control privileges already provided by WayDisplay, including the launch-command facility where enabled. Authentication is not sandboxing. Password verifier theft permits offline password guesses; Argon2id raises the cost but does not turn a weak password into a PQ-strength secret. Symmetric key rotation is not post-compromise recovery. A full fresh handshake establishes new material, assuming endpoint identities and implementations remain trustworthy.

## 4. Build and runtime policy

Proposed CMake option: `WAYDISPLAY_ENABLE_SECURITY`, default `OFF` for generic builds. When OFF, no security-specific OpenSSL link dependency, no security worker or crypto buffers, and no changes to plaintext wire behavior. The Arch PKGBUILD enables the option and declares OpenSSL explicitly. Ubuntu and RHEL recipes remain untouched.

Proposed CLI (final spelling to be confirmed in patch 17/39):

```sh
waydisplay-security init
waydisplay-security set-password
waydisplay-security fingerprint
# Explicitly provision trust on the client before connecting.
waydisplay-security trust add SERVER --fingerprint FINGERPRINT
waydisplay-server --security required
waydisplay-client SERVER --security required
```

`trust add` is a proposed interface: it must verify a securely obtained expected fingerprint against the actual public key, or import a trusted public key file. It must not silently trust whichever key the network presents. Fingerprints are not secrets but their authenticity matters.

| Server policy | Client policy | Result |
| --- | --- | --- |
| off | off | Existing protocol-v2 plaintext connection |
| required | required | Secure profile only |
| required | off | Reject |
| off | required | Reject |
| Build without security support | required | Explicit error before network activity |

Keep runtime default `off` for backward compatibility; emit a clear unauthenticated/unencrypted readiness notice in plaintext mode. No `auto`, opportunistic fallback, or mixed secure/plaintext acceptance policy on the same running listener in the initial implementation. Secure mode is selectable only once every enabled channel is protected. Intermediate module tests may exercise incomplete code paths but cannot expose partial protection as a production secure session.

## 5. Existing source and integration map

The baseline uses protocol v2 (`include/waydisplay/wd_protocol.h`), TCP control/status and independent TCP input, selection, video and audio channels, plus UDP tiles and probes. All TCP channels share a listener. MTU probing has a separate UDP socket from normal data/throughput sending. Tile header length varies, with a 44-byte maximum. Existing session and content identifiers are application-level, not cryptographic counters.

| Baseline path | Security integration responsibility |
| --- | --- |
| `include/waydisplay/wd_protocol.h`, `wd_protocol_codec.h`, `wd_protocol_dispatch.h` | Keep existing application framing and semantics; add explicitly versioned secure negotiation outside it |
| `src/common/wd_net.c`, `wd_io_uring.c` | Common plaintext/TLS transport interface, IO ownership and bounded receive framing |
| `src/server/wd_net_listener.c`, `wd_server_net.c` | Nonblocking admission, auth-before-HELLO, auxiliary authorization, probes, session lifecycle |
| `src/server/wd_channel_binding.c`, `wd_connection_identity.c` | Retain correlation semantics; bind to cryptographic identity and generation |
| `src/server/wd_async_tcp.c`, `src/client/client_async_tcp.cpp` | Owned payloads, ciphertext submission, cancellation and backpressure |
| `src/server/wd_async_udp.c`, `wd_async_udp_accounting.c`, `src/client/client_async_udp.cpp` | Secure packet ownership, nonce allocation, wire byte accounting and completion lifetime |
| `src/client/client_transport.cpp`, `client_net.cpp`, `client_receive.cpp` | Parallel connections, pinned identity, encrypted negotiation, receive and reconnect |
| `src/server/wd_stream*.c`, `wd_bandwidth_plan.c`, `wd_tile_policy.c` | Preserve application policy; account for actual encrypted packet and probe costs |
| `src/client/tile_reassembly.cpp`, `client_session.c`, `stream_ownership.c` | Dispatch verified plaintext only; preserve content epochs and repair |
| `src/server/wd_server_cli.*`, `src/client/client_cli.*` | Explicit security configuration and validation |
| `cmake/WayDisplay{Options,Dependencies,Targets,Tests,Summary,Install}.cmake` | Optional dependency, module target, tests and tooling |
| `packaging/arch/PKGBUILD` | Arch-only security packaging |

Specific server negotiation points include `wd_receive_client_hello`, `run_udp_mtu_probe`, `run_udp_throughput_probe`, `run_tcp_link_probe`, `wd_accept_aux_channel_fd` and `wd_accept_required_aux_channels`. The client has corresponding `handle_mtu_probe_start`, `handle_throughput_probe_start`, `handle_link_probe_ping`, `client_connect` and `reconnect_selection_transport` paths. Refactor these paths rather than introduce a parallel copy of the existing protocol implementation.

Audit all raw `send`, `recv`, `sendmsg`, `recvmsg`, io_uring submissions and direct message helpers for bypasses. In required mode no path may publish or accept application plaintext on a raw network socket. Local server startup/app launch is permitted before a remote connection; remote-triggered resource changes are not.

## 6. Proposed module organization

```text
include/waydisplay/security/
    wd_security.h             Public configuration and lifecycle
    wd_security_session.h     Opaque authenticated session handles
    wd_security_transport.h   TCP/UDP transport contract
src/security/
    wd_security.c             Module initialization, policies, provider capability
    wd_security_identity.c    ML-DSA identity, certificate, trust pinning
    wd_security_credentials.c Password verifier storage and management
    wd_security_auth.c        Password verification and admission
    wd_security_tls.c         TLS contexts, strict handshake policy and ALPN
    wd_security_kdf.c         Exporters and domain-separated key derivation
    wd_security_session.c     Session authority and generation ownership
    wd_security_binding.c     Auxiliary channel proofs
    wd_security_tcp.c         Exclusive TLS owner and record adapter
    wd_security_udp.c         Datagram envelope and AEAD processing
    wd_security_replay.c      Bounded replay window
    wd_security_rekey.c       Usage accounting, rotation and epoch retirement
    wd_security_transport.c   Plaintext/secure transport selection
tools/waydisplay_security.c  Local administration tool
tests/security/             Unit, integration, fuzz and performance tests
docs/security/              Plan, wire specification, threat model and deployment
```

Exact filenames may change during implementation to fit existing conventions. The module must not depend on wlroots, SDL, FFmpeg or Pixman. Common transport interfaces remain available in the security-disabled build; cryptographic internals remain private. Do not expose OpenSSL types throughout gameplay-independent compositor/client code.

## 7. Identity, credentials and admission

### 7.1 Server identity and client trust

Generate an ML-DSA-65 key and certificate locally, with OS-backed CSPRNG. Use canonical DER SubjectPublicKeyInfo (SPKI) for public-key pins; the proposed display fingerprint is SHA-384 over SPKI, with an explicit algorithm prefix and unambiguous encoding. Finalize exact encoding in patch 17. Validate possession of the pinned key through TLS CertificateVerify, enforce the approved signature/group/cipher profile, and validate certificate policy and validity times. Do not implement pinning by disabling certificate checks and accepting any peer. An identity mismatch must be fatal before password submission.

Store identity and credentials under the user's XDG configuration directory, e.g. `~/.config/waydisplay/security/`. Use a mode-0700 directory and mode-0600 private key/verifier files, atomic writes and safe replacement; reject unsafe ownership and permissions. Keep client trust pins scoped to the intended configured server identity. Explicit identity rotation/reprovisioning only; no silent overwrite of a changed pin. Certificate renewal with the same pinned key is distinct from key rotation.

### 7.2 Password verifier

Use Argon2id with the RFC 9106 memory-constrained recommended parameters as the initial profile:

| Parameter | Initial value |
| --- | --- |
| Argon2 version | 0x13 (v1.3) |
| Memory | 65,536 KiB (64 MiB) |
| Iterations | 3 |
| Parallelism | 4 |
| Salt | 128 random bits |
| Verifier | 256 bits |

Persist a versioned verifier with parameters, salt and digest, never the password. Validate and cap parameter values before allocating memory. Use constant-time comparison. Password input through a no-echo prompt or explicitly designated secure input source, never ordinary argv, log text or a default environment variable. Bound encoded password length and reject malformed framing. Do not silently normalize or truncate passwords; use identical byte semantics for provisioning and verification.

Proposed limits: two concurrent Argon2 jobs, a small bounded pending queue, per-source and global authentication rate limits, and separate absolute deadlines. Tune on Arch reference hardware. Do not run Argon2 on compositor/rendering threads or block the active network transport. Generic authentication failures must not disclose credential material. Failed attempts must not evict or interrupt an existing authenticated session.

### 7.3 Session admission state machine

```text
ACCEPTED -> TLS_ESTABLISHED -> AUTHENTICATED -> NEGOTIATING -> ACTIVE
      \------------ any fatal failure / timeout ------------> CLOSED
```

- No legacy `CLIENT_HELLO` handling, remote application launch, resize, encoder setup, bulk probe or auxiliary binding before auth succeeds.
- Use a fresh random session identity (proposed 128 bits) and a local monotonically increasing generation after successful authentication. Legacy 8-bit session IDs and connection tokens remain correlation fields only.
- Establish authority atomically. A pending new connection must never mutate or replace an active session until authorized and the existing replacement policy permits it.
- Do not permit TLS early data or TLS resumption in the initial implementation. Full authenticated reconnect performs a fresh hybrid handshake and password verification.
- Authenticated messages still undergo ordinary protocol bounds checks and state validation.

## 8. TCP and channel binding

### 8.1 Secure connection establishment

1. Establish control TCP; negotiate TLS 1.3 with the approved hybrid group and ML-DSA identity.
2. Verify pin and negotiated parameters before password transmission.
3. Exchange bounded security-version/authentication messages within TLS. Server returns the authenticated session identity and authorization result.
4. Exchange existing `WD_MSG_CLIENT_HELLO` and configuration/probe negotiation inside the authenticated control session. Verify UDP return path before high-volume probes.
5. Establish eligible auxiliary TLS connections in parallel as soon as the authenticated session and channel offer are available. Do not add unnecessary serialized handshakes. Preserve the existing dependencies between negotiated configuration and channel use.
6. Bind each auxiliary connection to the control session, then permit its application traffic.
7. Begin existing tile bootstrap and media lifecycle once required channels/configuration are ready.

### 8.2 Shared TCP listener and channel classes

Proposed ALPN identifiers: `waydisplay-sec/1/control`, `/input`, `/selection`, `/video`, `/audio` (each with the full prefix). Use strict versioned allowlists and select the cipher policy before TLS cipher negotiation, e.g. through the ClientHello callback and per-class SSL contexts. Confirm OpenSSL callback order and the selected ALPN/cipher/group through handshake tests; do not assume an ALPN selection callback alone can set the already-selected cipher. No unauthenticated ALPN value grants session privileges. Reject absent/unknown/ambiguous classes or a class inconsistent with the binding message. Control/status/input/selection select AES-256-GCM; video/audio select ChaCha20-Poly1305. All classes require the hybrid key exchange and pinned server identity.

### 8.3 Channel binding and key schedule (draft contract)

Use TLS exporters only after successful handshake and control authentication. Derive a control-session root and an auxiliary-connection exporter with distinct protocol/version labels and canonical context encodings. HKDF-SHA-384 derives independent keys with explicit role, direction, purpose, session and epoch labels. No TLS record key extraction or password-derived media keys.

Illustrative derivation (patch 17 must finalize labels, lengths, encoding, context bytes and test vectors):

```text
root          = TLS-Exporter(control, "EXPORTER-WayDisplay-v1-root", session_context, 48)
K_bind        = HKDF-SHA384(root, purpose="aux-binding", length=48)
K_udp         = HKDF-SHA384(root, purpose="udp-key", direction, domain, epoch, length=32)
IV_udp        = HKDF-SHA384(root, purpose="udp-iv",  direction, domain, epoch, length=12)
aux_exporter  = TLS-Exporter(aux, "EXPORTER-WayDisplay-v1-aux", aux_context, 48)
binding_proof = HMAC-SHA384(K_bind, canonical_binding_transcript)
```

The binding transcript includes secure protocol version, authenticated session identity, channel type, unique channel instance, client/server roles and that auxiliary connection's exporter. A proof for one TLS connection, direction, role or generation cannot authorize another. Confirm authorization over auxiliary TLS before processing any channel hello/application data. Atomically invalidate superseded channel instances; don't allow a late reconnect completion to replace a newer instance. Use a distinct server acceptance proof or authenticated acknowledgement bound to the same transcript. Retain legacy channel-identification messages only where needed for existing protocol semantics.

All HKDF inputs must use unambiguous fixed-width or length-prefixed encodings, not string concatenation of arbitrary fields. Label reuse between purposes is prohibited. Erase intermediate material when safe. Full reconnect derives a fresh root; TLS KeyUpdate does not refresh exporters.

### 8.4 Transport ownership and io_uring

Refactor the plaintext TCP interface first. Each connection owns one framing context, socket identity/generation, transport adapter and bounded queues. With TLS enabled, exactly one execution owner mutates its `SSL` object and BIOs. A worker can manage multiple connections; do not create a permanent extra thread per channel. Producers enqueue owned plaintext messages, not arbitrary concurrent calls into OpenSSL.

Use nonblocking TLS through memory BIOs or a bounded BIO pair integrated with existing io_uring reads/writes. TLS read operations can generate writes and TLS writes can require reads. Handle WANT_READ/WANT_WRITE, partial writes, TLS KeyUpdate, shutdown and pending TLS output within the owner state machine. Retry OpenSSL operations with the required buffer/length semantics. Bound BIO occupancy and ciphertext queue capacity; account for TLS records that have been committed but not submitted to the kernel. On partial kernel sends, retain offsets and exact immutable ciphertext; never interleave bytes from multiple records or skip ciphertext bytes.

- Preserve application message order and fragmentation independent of TLS records. Enforce header/payload length bounds on verified plaintext.
- Drop stale media before committing it into TLS. Once committed, send the ciphertext in order or close the channel; do not discard arbitrary encrypted bytes.
- Retain buffer ownership through CQE/cancellation completion, including any zero-copy notification lifetimes used in future.
- Schedule fairly across connections and keep input/control independent of media backpressure.
- Use generation-bearing connection handles instead of bare fd identity for asynchronous operations. A stale completion must never address a recycled fd or new session.
- The plaintext fast path continues to use existing owned buffers and direct framing; no security-only copies or workers when off.

## 9. UDP packet protection

### 9.1 Secure envelope (draft v1)

Preserve one existing serialized WayDisplay UDP packet per protected datagram. Encrypt the whole inner packet, including the tile/probe header and compressed data. The fixed outer header is authenticated associated data (AAD). No padding for content concealment.

| Field | Size | Treatment |
| --- | ---: | --- |
| Secure magic, version and packet class | 4 bytes | Cleartext, authenticated; proposed 16-bit magic + 8-bit version + 8-bit class |
| Key epoch | 4 bytes | Cleartext, authenticated, unsigned network byte order |
| Cryptographic packet number | 8 bytes | Cleartext, authenticated, unsigned network byte order |
| Inner WayDisplay datagram | Variable | AES-256-GCM ciphertext |
| Authentication tag | 16 bytes | Full GCM tag |

Total additional datagram overhead: **32 bytes**. Exact magic, class assignments, maximum datagram length, legal direction/domain mapping and key schedule encodings are patch 17 deliverables. Keep envelope version separate from the existing application protocol-v2 version. Initially scope UDP receive keys to the single active authenticated desktop session and validated/pending endpoint; do not use an unauthenticated packet field to create sessions or allocate receive state.

Use a 256-bit key, 96-bit IV and full 128-bit tag. Proposed nonce construction is TLS-style `IV_base XOR (0x00000000 || uint64_be(packet_number))`. Unique packet numbers are mandatory for each key. Direction, domain and epoch separation produce different keys; never reuse a counter under an unchanged key. The AAD is the exact 16 serialized outer-header bytes, not a host C structure. Enforce sizes, flags and reserved values without speculative allocation. Check that the inner packet class is consistent with the authenticated outer class and protocol state.

### 9.2 Packet number and buffer lifecycle

Prefer one allocation authority per send key/epoch, assigning a number when sealing a datagram, not on submission or CQE. If parallel workers become necessary, distribute non-overlapping bounded number ranges or use an atomic allocator, and bound worker reordering to fit the replay policy. Do not use tile ID, fragment ID, framebuffer generation, protocol session ID or frame counter as a nonce.

| Operation | Rule |
| --- | --- |
| New tile fragment or probe | Allocate new number before encryption |
| Cancel before submission | Consume number; discard sealed work |
| Retry temporary send failure | Reuse exact immutable ciphertext or allocate a new number and reseal; never change plaintext/AAD under old nonce |
| Application-level tile repair | Fresh number; same application generation where appropriate |
| Output resize, mode change, stream reset | Preserve crypto state and packet counters |
| New key epoch | Separate key and replay context; initialize counter only for new key |
| Full authenticated reconnect | New independent root and epoch/counter state |
| Counter exhaustion or crypto failure | Stop affected protected sends safely; never wrap or emit plaintext |

Separate keys/allocators by direction and, where needed, by probe/data domain. MTU socket and normal sender must never independently initialize counters under the same key. Proposed initial simplification: distinct MTU-probe domain plus shared normal throughput/tile send domain, with independent reverse-direction path-validation protection. Finalize exact class-to-domain mapping and lifetime in patch 17. All probe domains use the same production AES-GCM implementation and buffer ownership contract; the separate key does not imply a second cipher pipeline.

Use reusable EVP contexts owned by the calling worker, immutable key references for in-flight operations, and preallocated ciphertext space sized for the envelope. Encrypt compressed payloads directly into owned send storage where practical. Failed sealing consumes its reserved number and clears/discards partial output. No per-packet allocation of cipher contexts.

### 9.3 Receive and replay processing

1. Validate datagram length and bounded outer format. Reject unknown version, impossible class, unrelated endpoint or unavailable epoch before costly work, with explicit exceptions for authorized pending path challenges.
2. Perform read-only replay prechecks for obvious duplicates/too-old sequence numbers. Never advance state based on a cleartext header.
3. Authenticate and decrypt into private staging or owned receive memory. Do not expose output until GCM tag verification succeeds.
4. Atomically recheck and commit the replay window (or serialize processing under one receiver owner). A concurrent duplicate can never be dispatched twice.
5. Validate authenticated inner framing, session/content generation and class; then deliver to the existing probe or tile/reassembly handler.
6. Release buffers. Authentication failure drops the datagram without application-state mutation, decompression, repair amplification or replay-window advancement.

Initial replay parameters:

| Parameter | Value |
| --- | ---: |
| Default window | 65,536 packets (8 KiB bitmap) |
| Maximum window | 1,048,576 packets (128 KiB bitmap) |
| Number width | 64 bits |
| Epoch width | 32 bits, no wrap |
| Receive key states | Current, bounded previous; preinstalled next during transition |

Window sizing: `ceil(peak_packets_per_second * tolerated_differential_delay_seconds * margin)`, rounded to a supported bounded power of two. Use measured packet rate rather than assuming all packets are MTU-sized. Example: 1 Gbps at 1460-byte datagrams is ~85,616 packets/s; 250 ms with 2× margin requires ~42,808 entries, rounded to 65,536. At 10 Gbps the same assumptions require 524,288 entries. RTT alone is not reordering displacement. Use a circular bitmap/word clearing implementation with bounded work on large jumps; avoid shifting an entire bitmap for every received packet. The window holds bits, not buffered packets; no additional presentation latency. Older authenticated datagrams outside the window are dropped and existing repair logic handles any necessary recovery.

## 10. UDP endpoint validation and encrypted probes

The final decision is that **both MTU and throughput probes encrypt their synthetic payloads using the same AES-256-GCM data path as tiles**. There is no plaintext-but-MACed probe variant and no extra startup bandwidth test solely for encryption.

### 10.1 Return-path validation

After control authentication, validate the advertised UDP destination before high-bandwidth sends. The server sends a small unpredictable challenge; the peer must return an authenticated response from the expected address/port, bound to current session, challenge, direction, purpose and path. Challenge IDs expire and are single use. A client-supplied endpoint or successful TCP handshake is insufficient. Limit unvalidated-path bytes, requests, retries and concurrent challenges; use bounded challenges and no bulk response to unauthenticated traffic. Validate any distinct path used for MTU discovery as required by the actual socket roles. Initial implementation does not support silent endpoint migration; changed addresses require revalidation or reconnect. Do not rely on a client knowing the session key as proof it received a challenge on the advertised endpoint.

### 10.2 MTU discovery

- Keep current synthetic probe size search and control coordination; send real protected datagrams of the intended wire size, accounting for all outer overhead.
- Authenticate the expected probe ID, length and payload before accepting a result; return results over control TLS. Associate with the current session/path and reject stale/replayed reports.
- Preserve DF/PMTU behavior and avoid IP fragmentation where the existing transport does. Treat lost probes as ambiguous loss, not definitive MTU evidence without the existing retry policy.
- Derive the tile payload ceiling from measured wire size, not a plaintext approximation. Do not subtract the encryption envelope twice.
- MTU probes verify packet size capability and exercise crypto; they do not by themselves measure sustained bandwidth.

At IPv4 MTU 1500 with a 20-byte IP header, 8-byte UDP header, max 44-byte inner tile header and 32-byte envelope:

```text
plaintext max tile payload = 1500 - 20 - 8 - 44      = 1428 bytes
secure max tile payload    = 1500 - 20 - 8 - 44 - 32 = 1396 bytes
payload capacity reduction = 32 / 1428               ~= 2.24%
```

Adapt calculations to actual headers and path MTU, including jumbo frames; this example is not a universal path MTU. Synthetic bytes used to reach a probe size are not traffic-concealment padding.

### 10.3 Throughput discovery and accounting

Encrypt actual probe packets using reusable EVP contexts, normal send buffers and existing io_uring scheduling. Verify/decrypt at the receiver before counting successful probes. The resulting measurement reflects both network and cryptographic processing capacity; it must not assume the NIC is the sole bottleneck. Keep existing safe-budget policy and measure loss, reordering and usable payload. Account for outer headers/tags, original headers, actual socket sends and verified receives consistently. Clearly distinguish application useful bytes, UDP wire payload bytes and estimated link bytes. Do not charge stale/rejected work as delivered payload.

The existing server/client throughput-probe reports are TLS-protected. An authenticated peer can still lie about its results; authentication does not make peer measurements trustworthy. Clamp negotiated rate, duration, bytes and endpoint targets to local policy. Protect RTT/jitter ping/pong, probe starts/results and configuration messages with control TLS. Run the existing probe once per required negotiation, not separate raw and encrypted production probes. Offline benchmarks can compare the two modes.

Collect aggregate counters for sealed/verified packets and bytes, ciphertext goodput, useful payload goodput, auth failures, replay/too-old drops, loss/reordering, queue pressure and probe duration. Crypto CPU timing and latency sampling belong to optional diagnostics or batch-level measurements, not a syscall or log per datagram. Do not claim a probe can independently measure pure cipher bandwidth without instrumenting its CPU work.

## 11. Key usage, rotation and retirement

### 11.1 Usage limits

AES-GCM is not safe for unlimited traffic under one key, even with unique nonces. Establish a reviewed confidentiality and integrity budget per key, accounting for maximum ciphertext and AAD lengths, AEAD invocations, failed verification attempts, total protected blocks, number of keys/users and the intended security margin. Count attempts to seal, not just successful sends. Count authenticated-open attempts, including invalid tags. Consider all workers and sockets sharing a key.

RFC 9001 Appendix B is useful reference analysis, but its numerical limits are derived for QUIC assumptions; do not copy them without checking the WayDisplay envelope and maximum packet length. The original proposal of a hard limit at the earlier of 2^20 datagrams or 1 GiB is a conservative candidate, not the final profile. At 100 MB/s, 1 GiB is consumed in approximately 10.7 seconds; at 10 Gbps, approximately 0.86 seconds if sustained. This could make frequent key rotation a real performance issue. Patch 17 must specify reviewed limits before production UDP implementation. Do not postpone enforcement until a subsequent optional optimization.

Define soft and hard packet, byte/block, verification-attempt and time budgets. Begin rotation sufficiently early for the configured RTT, control retransmission and in-flight encrypted work; use measured peak packet rate and a margin. Reserve enough capacity to finish the transition safely. The hard limits are not negotiable upward by a peer. If the next epoch is not ready before exhaustion, stop transmitting protected UDP until a valid transition or fresh session is possible. Never exceed limits for availability or silently downgrade. Account for the cumulative security budget of repeated rotations; epoch wrap is prohibited.

### 11.2 UDP rotation protocol

Use reliable control TLS to coordinate the next epoch. Proposed sequence, to be finalized in the wire specification:

```text
Sender                         Receiver
  |  PREPARE(next epoch, domain, direction)  |
  |--------------------------------------->|
  |       install next receive key          |
  |<---------------------------------------|
  |                 READY                   |
  |  switch new seals to acknowledged key   |
  |========== new epoch UDP ===============>|
  |  old in-flight datagrams may arrive     |
  |========== old epoch UDP ===============>|
  |  bounded grace and retirement           |
```

- Derive the new key and nonce base under explicit epoch/domain/direction labels. No raw traffic key need be transported. An acknowledgement refers to the exact current session, domain, direction and epoch.
- Only one outstanding transition per key direction/domain. Reject skips, reuse, wrap and conflicting transitions. Define idempotent duplicate handling for control messages.
- Receiver preinstalls the next epoch before acknowledging. Accept only bounded current, previous and prepared-next states. Promote on authenticated next-epoch traffic or another explicitly specified activation event, not unauthenticated headers.
- Keep old replay state and key only for a bounded differential-delay grace interval, with usage caps. Define retirement behavior for inactive domains, stalled transitions and receiver/sender failure. Avoid requiring a new rotation while the previous transition still consumes the only available receive slot.
- Old send keys remain referenced only by legitimate in-flight buffers until completion; queued stale work may be discarded before submission. After the hard send limit, no new sealing under that key. Retries of already-sealed datagrams are bounded and may be abandoned in favor of existing repair with new keys.
- The stream scheduler, tile generations, media ownership and framebuffer contents do not reset on a normal key update.

A rotation is a normal security lifecycle event, not an application reconnect. No per-packet acknowledgements, no password prompts, no new media buffering. The design must not assume a reliable control channel can acknowledge immediately on a lossy WAN.

### 11.3 TLS key updates

Use OpenSSL's standard TLS 1.3 KeyUpdate machinery and record usage accounting, with an explicit policy that stays within cipher-specific limits. Implement and test in the exclusive TLS owner, including post-handshake messages and blocked writes. TLS manages record nonces; application code never resets TLS record sequences. Both sender and receiver usage policies must be considered. TLS KeyUpdate changes TLS traffic secrets, not the authenticated control exporter root. Neither it nor exporter-derived symmetric UDP epochs recover security after compromise of the retained root. Fresh hybrid establishment on full reconnect is the initial independent key-establishment boundary; periodic in-session fresh PQ re-establishment is deferred.

## 12. Media channels and high-latency behavior

### 12.1 Video and audio

Preserve current independent reliable TCP media sockets. Use the approved ChaCha20-Poly1305 TLS suite and encrypt already-encoded H.264/H.265/AV1 or Opus payloads. The codec and presentation layers receive ordinary verified application messages. TLS records may split or combine application framing; parsing must not assume one frame equals one record.

Keep stale video dropping, keyframe recovery, audio discontinuity, queue bounds, sync and existing stream ownership transitions. Drop obsolete work before TLS record commitment; do not discard queued TLS ciphertext. A stalled video connection must not prevent control/input or audio progress. No new video or audio transport protocol, retransmission, jitter buffer, concealment padding or pacing mechanism is introduced for security. TCP head-of-line blocking remains an existing limitation on lossy links.

### 12.2 Connection establishment and deadlines

Replace synchronous auxiliary accept-and-read loops with bounded pending-connection state machines. Existing 500 ms accept assumptions are not a suitable universal secure handshake deadline. Use nonblocking admission even in plaintext where practical, maintaining wire compatibility. Establish auxiliary connections in parallel when permitted by session negotiation; never add per-channel sequential password verification.

Separate connect, TLS handshake, authentication, auxiliary binding and application negotiation deadlines. Use monotonic time, RTT-aware defaults with absolute upper bounds, and separate resource limits. A peer sending one byte periodically must not reset the absolute deadline indefinitely. No handshake, password computation or bandwidth probe may block an established session's input, control or compositor thread. Limit pending sockets, TLS BIO occupancy, handshake work, message sizes and per-peer/global admission. Apply fairness under concurrent handshake and media load.

At 250 ms RTT, five sequential full TLS handshakes alone add roughly 1.25 s, versus roughly 0.5 s for one control handshake plus concurrent auxiliary handshakes. These are simplified TLS-only estimates, not total connection latency: TCP setup, authentication, endpoint validation, binding, probes and loss add time. Measure the actual critical path and overlap work where dependencies allow.

## 13. Reconnect, failure and shutdown semantics

| Event | Required response |
| --- | --- |
| Temporary control TCP loss | Close old authority and associated channels, then full hybrid handshake and password authentication; fresh UDP keys, counters and replay windows |
| UDP loss, reorder, duplication | Drop duplicates/invalid packets; existing tile repair; no cipher resynchronization or authentication restart |
| Selection connection loss | Reconnect and bind to active authenticated control generation |
| Input connection loss | Release remote input state; recover according to channel/session policy with new binding |
| Video or audio loss | Recover independently where supported; otherwise encrypted tile fallback or disabled audio; never plaintext |
| Incorrect password | Generic rejection, bounded retry policy; no active-session eviction |
| Unknown/changed server pin | Fatal trust failure; explicit administrative reprovisioning required |
| Disallowed TLS group/suite/identity/ALPN | Reject; no fallback |
| TLS integrity or framing failure | Terminate affected connection; control failure invalidates authority |
| UDP bad tag/replay/invalid epoch | Drop without application dispatch or replay advancement; count toward applicable budgets |
| Key usage hard limit reached | Stop affected protection operations, complete valid rotation or reconnect; never exceed limit |
| Endpoint change | Revalidate explicitly or reconnect before bulk UDP resumes |
| Process shutdown | Stop admission, detach authority, cancel/retire network work, erase secrets after final references retire |

The client may retain the password in process memory for automatic reconnect only through explicit opt-in. Default to prompting again; do not write a password to disk automatically. Bound retry backoff and distinguish recoverable network errors from terminal trust or credential failures. No automated downgrade, repeated blind password submission after rejection or repeated prompt loop after a pin mismatch.

On disconnect, retain the existing application session boundary: release forwarded keys/buttons, clear stale work, invalidate old config/presentation state as appropriate, and bootstrap the next session. Security context lifetime is independent of display resize, video/tile mode transitions and content epoch changes. Destruction is generation-scoped and idempotent. Queued work/CQEs retain only the required immutable buffer/key references until retired; no use-after-free, fd reuse, stale delivery or secret use by a new session. Clear sensitive buffers, temporary credentials and crypto context storage with suitable non-optimizable cleansing; consider core dump/diagnostic policy. Do not promise complete protection of secrets against swap, core dumps or compromised privileged processes.

## 14. Performance engineering

### 14.1 Non-negotiable implementation properties

- No per-datagram allocation in steady-state seal/open; preallocate bounded packet pools with space for the 32-byte envelope.
- Reuse EVP cipher contexts per exclusive worker; avoid repeated fetch/provider setup, key expansion where the API permits reuse, and unnecessary initialization. Verify output correctness under context reuse.
- Encrypt after Zstd/codec compression, decrypt/verify before decompression. Avoid extra full-frame copies; the crypto unit is a message/datagram or TLS record, not an entire desktop.
- Integrate directly with owned io_uring send/receive buffers and existing queue/accounting paths. Reuse existing batching. Do not put a global contended mutex or synchronous network wait on every datagram.
- Keep packet number allocation fast but correct. Optimize single-owner operation first; introduce parallel crypto workers only when profiling justifies them.
- No per-packet logs or unconditional fine-grained timestamp syscalls; aggregate counters and optional sampling.
- Preserve channel isolation and bounded backpressure, even when an encoder or crypto stage saturates.
- Security-disabled operation has no crypto work, no mandatory security buffer copies, no added threads and no change in plaintext framing. Measure to detect regressions from common transport refactors.

### 14.2 Benchmark program (patch 19)

Use actual OpenSSL EVP AES-256-GCM and ChaCha20-Poly1305, valid unique nonces, full tags and representative AAD. Benchmark reusable contexts and preallocated buffers. Measure seal and authenticated-open separately, then round-trip producer/consumer and actual network integration. Include both successful opens and realistic malformed/replay rejection paths. Do not use a microbenchmark that repeats a production-style nonce under the same key as a template for real code.

| Dimension | Test cases |
| --- | --- |
| Plaintext sizes | 64, 128, 256, 512, 1024, ~1400 and ~8900 bytes; real compressed tile distribution when available |
| Rate targets | 1, 2.5 and 10 Gbps; include packet-rate saturation at small sizes |
| Parallelism | 1, 2, 4 and 8 workers if useful; compare single-owner baseline |
| Crypto | AES-256-GCM UDP seal/open; ChaCha20-Poly1305 media; actual TLS records in later integration |
| Hardware | Modern Arch x86-64; record CPU model, AES-NI/VAES capabilities, OpenSSL version/provider and compiler/build flags |
| Metrics | Useful/wire throughput, packets/s, CPU cycles/byte and cycles/packet, median/p95/p99 latency, allocations, queue occupancy, memory bandwidth and scaling |

Perform warmup and repeated runs, record CPU affinity/governor and distinguish hot-cache and realistic buffer workloads. Offline crypto benchmarks isolate cipher cost from Pixman, FFmpeg, compositor and NIC effects. Production throughput probes exercise the integrated encrypted transport once per existing negotiation; they are not a second offline benchmark.

### 14.3 Acceptance targets (initial engineering goals, not guarantees)

| Metric | Target |
| --- | --- |
| Plaintext path | No structural overhead; no material regression relative to patch-16 baseline |
| Secure UDP throughput | Sustain at least 1 Gbps on reference hardware at representative packet sizes; characterize 10 Gbps capability and bottlenecks |
| Added LAN input-to-present latency | Under 1 ms at p95, same workload and host configuration |
| Replay checks | O(1) common path; bounded large-window advancement; no packet buffering |
| UDP key rotation | No framebuffer refresh, cipher resync or routine stream pause with adequate headroom |
| Audio/video | No additional application frame or playback buffer solely for encryption |
| Authentication and auxiliary handshakes | Bounded, concurrent where independent; active session remains responsive |
| Allocation/copy profile | No steady-state per-packet heap allocations; no unnecessary new frame copies |

Record actual results before declaring targets satisfied. If a target is missed, profile and optimize the transport/context/buffer ownership implementation; do not reduce tag sizes, permit nonce reuse, skip authentication, disable replay protection or downgrade a required session for speed. Security remains optional, so plaintext remains available as an explicit policy choice.

## 15. Implementation roadmap (patches 17–45)

The second review's sequence is retained, with an early crypto performance benchmark inserted as patch 19. Each patch should contain its focused implementation and regression tests as applicable. Patch 17 freezes unresolved protocol details before any production wire implementation. A patch number refers to a unit of work, not an assertion of completed functionality.

### Phase I — Specification, credentials and transport foundation

| Patch | Objective and deliverable |
| --- | --- |
| 17 | Normative security architecture, threat model, secure wire version, message types/encodings, domain-separated key schedule, exact AES-GCM usage limits, rotation protocol, trust and admission policy, performance requirements |
| 18 | Optional OpenSSL build dependency, capability checks, opaque module interfaces and security-disabled build coverage |
| 19 | Reproducible AES-GCM and ChaCha20-Poly1305 benchmark tool with realistic packet sizes and allocation/CPU measurements |
| 20 | ML-DSA-65 identity provisioning, fingerprint encoding, explicit client trust store and strict pin validation |
| 21 | Argon2id verifier, local password-management utility, safe credential handling and bounded verification work |
| 22 | Common TCP transport abstraction in plaintext first; owned framing, partial IO and generation-safe completion handling |
| 23 | Nonblocking connection admission and bounded pending connections; remove synchronous auxiliary identification from active network path |
| 24 | Parallel auxiliary-channel establishment and RTT-aware bounded deadlines; plaintext compatibility tests |

### Phase II — Post-quantum authentication and reliable channels

| Patch | Objective and deliverable |
| --- | --- |
| 25 | Nonblocking TLS 1.3 transport, strict hybrid/ML-DSA/cipher policy, ALPN classification, exclusive state owner and bounded BIO/ciphertext queues |
| 26 | Password authentication protocol and session authority state machine; auth precedes HELLO and remote resource changes |
| 27 | TLS exporter, HKDF key schedule, auxiliary-channel HMAC binding and channel-instance lifecycle |
| 28 | Encrypted control/status integration, secure configuration and negotiation, protected telemetry and RTT/jitter messages |
| 29 | Encrypted input and selection, including release and reconnect semantics |
| 30 | Video TLS ChaCha20-Poly1305, queue ownership and stale-work dropping before TLS commitment |
| 31 | Audio TLS ChaCha20-Poly1305, independent backpressure, sync/discontinuity behavior |

### Phase III — Loss-tolerant secure UDP

| Patch | Objective and deliverable |
| --- | --- |
| 32 | AES-256-GCM envelope, nonce ownership, buffer pools, key/domain separation and usage accounting |
| 33 | Bounded replay bitmap, parallel-safe commit, reordering and authenticated dispatch tests |
| 34 | Authenticated UDP endpoint validation, challenge lifecycle and pre-validation amplification limits |
| 35 | Encrypted MTU and throughput probes through production AES-GCM path; secure overhead and measured safe link-budget integration |
| 36 | Encrypted tile fragmentation, repair and generation handling; no raw UDP bypass in required mode |
| 37 | TLS KeyUpdate and coordinated UDP epoch rotation, hard usage limits, grace and retirement |
| 38 | Full authenticated reconnect, auxiliary recovery, session shutdown and stale-work invalidation |

### Phase IV — Configuration, integration and validation

| Patch | Objective and deliverable |
| --- | --- |
| 39 | Public runtime security configuration, management tool installation and Arch PKGBUILD; expose required mode only with complete channel protection |
| 40 | Aggregate crypto telemetry, sensitive-memory lifetime, safe diagnostics and shutdown cleanup |
| 41 | Adversarial authentication, trust, downgrade, resource admission and channel-binding integration tests |
| 42 | Network loss, differential reordering, high RTT, PMTU, secure probes, reconnect and rotation integration tests |
| 43 | Secure parser and transport fuzzing, sanitizers, concurrency/lifecycle verification |
| 44 | End-to-end encryption throughput and latency benchmarks, regression measurements versus plaintext and performance remediation |
| 45 | Final design/implementation review, residual risk register, deployment/operations documentation and release acceptance results |

Total: 29 patches, 17 through 45 inclusive. Existing patches 1–16 are unchanged. The deferred Pixman damage-aware capture work is not part of this roadmap.

## 16. Validation strategy

### 16.1 Unit and component tests

- OpenSSL primitive known-answer tests and protocol-specific key schedule vectors (wire encoding, labels, roles, directions, epochs, session and exporter contexts).
- Hybrid TLS and ML-DSA peer authentication with valid pin; reject wrong/missing pin, wrong identity, classical-only group, wrong cipher/ALPN, old TLS versions, resumption/early data and malformed handshakes.
- Credential round trips, wrong password, invalid verifier parameters, file permissions, bounded work queues and secure memory/error paths.
- Channel-binding proof replay, wrong role/domain/session/instance/exporter, channel class mismatch and simultaneous replacement.
- UDP seal/open across minimum and maximum legal lengths, all-zero/all-one/identical plaintext with distinct counters, AAD/tag/ciphertext tampering, truncated/oversized envelope, wrong epoch/direction/domain, replay and out-of-order handling.
- Nonce uniqueness across allocation, cancellation, failed encryption, identical-ciphertext retry, application repair, resize, stream transition, rotation, concurrent workers and full reconnect.
- Replay bitmap boundaries, wrap-safe arithmetic, authenticated large jumps, forged high sequence numbers, concurrent duplicates, previous/next epochs and expiry. Invalid packets must never advance the window.
- Usage accounting counts reserved seals and open attempts, includes probe traffic where sharing a key, and enforces hard limits before encryption/decryption budget exhaustion.
- Partial TCP reads/writes, arbitrary record/message boundaries, WANT_READ/WANT_WRITE, bounded BIO pressure, KeyUpdate, shutdown, fd reuse and stale completions; no cross-connection ciphertext interleaving.
- MTU arithmetic, exact encrypted probe lengths, verified report accounting, return-path challenge replay/spoof and amplification caps.

### 16.2 Existing test reuse and extensions

Extend the baseline's protocol descriptor/fuzz, tile protocol/reassembly, async owned-payload and shutdown, bandwidth-plan, session-boundary concurrency, client session, reconnect/render lifecycle, network listener/run-state, selection, video feedback and video-session tests. Keep existing plaintext tests running without OpenSSL. Test all secure-enabled combinations of optional video/audio/selection behavior that the application already supports, including codec negotiation, tile-only operation and resize. Do not duplicate application policy merely to test security.

Use CTest for deterministic unit and component tests; separate privileged netem tests and hardware/desktop tests where required. Use ASan/UBSan for parsers and lifecycle paths and TSan where feasible for transport ownership/queues. Fuzz the outer envelope and authenticated-inner framing at different boundaries: invalid tags must be rejected, but parser coverage also needs valid authenticated inputs. No fuzz harness should expose an unauthenticated production bypass.

### 16.3 Actual network tests

Use Linux network namespaces, veth and `tc netem`, with controlled bottleneck bandwidth/MTU and reproducible seeds where available. Configure delay per direction so the measured round-trip time matches the target; independently introduce reorder, jitter, duplication, burst loss and corruption. Record the actual observed network statistics rather than relying only on configured values.

| Profile | Target RTT | Loss | Jitter example |
| --- | ---: | ---: | ---: |
| Local | 1 ms | 0% | 0 ms |
| LAN | 3 ms | 0.1% | 1 ms |
| Regional WAN | 30 ms | 0.5% | 5 ms |
| Long-distance WAN | 100 ms | 1% | 20 ms |
| High-latency WAN | 250 ms | 3% | 50 ms |
| Degraded | 500 ms | 5% | 100 ms |
| Extreme loss stress | 250 ms | 15% | 100 ms |

These profiles are starting points, not promises of usable media throughput under extreme impairment. Add burst losses, deliberate differential delay across thousands of UDP packets, long stalls, duplicate storms, MTU changes and 1500/jumbo paths. Verify that expired datagrams cause normal application repair rather than crypto deadlock. Exercise key rotation at artificially low test-only budgets to create frequent boundary conditions; production limits must not be overridden by untrusted peers.

### 16.4 End-to-end workloads

1. Connect and reconnect on Arch with security off/on; compare packet captures, startup timing and readiness behavior.
2. Solid desktop, text/menu interactions, repeated black/white tiles, fast changes, full-screen resize and output transitions.
3. Sustained video and audio, stream ownership transitions, audio underruns and control/input responsiveness under media backpressure.
4. Loss of auxiliary channels, control disconnect during probe/auth/rekey, stale completion delivery, server restart and explicit trust rotation.
5. Wrong credentials, forged UDP source/port, stale challenges, unauthenticated bulk-probe attempts, forged high sequence numbers, replay of captured channel proofs and slow-client exhaustion while an active session remains responsive.
6. Verify captures contain no application plaintext in required mode, including all probe payloads, headers inside ciphertext, clipboard, command launch, input, telemetry, video and audio. Account for expected exposed TLS handshake metadata, outer UDP fields, endpoints and packet sizes; absence of obvious strings alone does not prove confidentiality.
7. Compare baseline versus secure mode with the same hosts, display workloads, codec settings, network conditions and probe budget. Measure useful throughput, CPU, allocations, input-to-present p95, packet rate, audio underruns and queue depth.

### 16.5 Completion criteria

- Security-off and security-on Arch builds compile and test; generic security-off build has no required OpenSSL dependency.
- Every enabled channel is protected in required mode, and negotiation mismatches fail explicitly.
- No password is sent before verified PQ server identity; no remote-triggered session/resource change occurs before authentication.
- All packet/record nonce, key-usage, replay, buffer lifetime and authority invariants are demonstrated by tests and reviewed against production code.
- Both MTU and throughput probes use the production AES-GCM pipeline; wire sizes and accounting are correct; no bulk UDP before path validation.
- Loss/reordering/rotation/reconnect do not require security-layer retransmission, new media buffering or plaintext fallback.
- Benchmarks are reproducible and report actual results against targets; performance problems are documented and addressed rather than concealed by weaker security.
- Deployment and recovery procedures, security boundaries, operator responsibilities and remaining risks are documented. Final independent protocol/implementation review is recommended before exposure to untrusted networks.

## 17. Operational considerations

Provide a concise startup status such as `security=required, auth=password, identity=mldsa65, kex=X25519MLKEM768` only after appropriate policy/identity initialization; distinguish configured security policy from an actually authenticated client. Log negotiated group and channel suite, session admission/rejection categories, key epoch transitions and aggregate integrity/replay statistics at appropriate verbosity. Never log passwords, verifiers, private keys, exporter outputs, channel proofs, IV bases, plaintext payloads or raw sensitive buffers. Fingerprints may be intentionally displayed by the local management tool.

The secure server still exposes remote-control and command-execution capability to authorized clients. Keep least-privilege service operation, restrictive firewall policy, key/credential file protection and timely OpenSSL/OS updates. The optional plaintext mode is for trusted-network deployments and must be clearly identified as unauthenticated and unencrypted. Do not expose it to untrusted networks. Provide explicit procedures for provisioning pins, changing passwords, rotating compromised identity keys, handling lost trust, disabling security and revoking active sessions. No automatic trust reset or opportunistic downgrade.

## 18. Decisions to freeze in patch 17

The algorithm/channel selections, performance-first principles, encrypted probes, Arch-only development and absence of padding are approved. The following are intentionally draft engineering details, not silently finalized wire constants:

| Open detail | Required specification result |
| --- | --- |
| Secure framing | Exact version/magic, security message types, field lengths, canonical encodings, state and error rules, maximum message sizes |
| Pinning | Exact fingerprint algorithm/format, certificate validation and trust provisioning semantics |
| TLS policy | Strict group, signatures, suite/ALPN constraints, callback selection and no early data/resumption |
| Session/channel binding | Session and channel-instance encoding, exporter labels, HKDF Extract/Expand inputs and HMAC transcript; interoperability test vectors |
| UDP key domains | Exact direction and class mapping for distinct MTU socket, throughput/tile data and path validation |
| AES-GCM usage limits | Reviewed confidentiality/integrity and multi-key budgets; maximum datagram size; soft/hard packet/byte/block/time/open-attempt limits; no epoch wrap |
| Rekey | Prepare/ready/activation/retirement messages, timeout and grace semantics, bounded previous/next epochs, failure behavior and high-RTT headroom |
| Admission | Maximum pending handshakes, Argon2 jobs/queue, rate limits, credential/message bounds and absolute timeouts |
| Replay | Default/max window already approved; exact sizing negotiation and bounded bitmap advancement algorithm |
| Resource ownership | Exclusive TLS/EVP owners, immutable buffers, operation handles, queue limits, completion and shutdown contract |
| Runtime policy | Final CLI/config file schema, explicit security-off/required behavior and administration tool interface |

Do not treat draft examples in this plan as an interoperable wire standard. Patch 17 must resolve these details before production encoding or key derivation is implemented.

## 19. Reference material

Primary standards and implementation documentation for the specification and subsequent reviews:

- NIST [FIPS 203 — ML-KEM](https://csrc.nist.gov/pubs/fips/203/final) and [FIPS 204 — ML-DSA](https://csrc.nist.gov/pubs/fips/204/final).
- NIST [SP 800-38D — GCM and GMAC](https://csrc.nist.gov/pubs/sp/800/38/d/final).
- [RFC 8446 — TLS 1.3](https://www.rfc-editor.org/rfc/rfc8446), including AEAD records, exporters, KeyUpdate and early-data replay considerations. Use the applicable current TLS specification and updates when freezing the profile.
- [RFC 5869 — HKDF](https://www.rfc-editor.org/rfc/rfc5869), [RFC 9266 — TLS 1.3 channel bindings](https://www.rfc-editor.org/rfc/rfc9266), and [RFC 8439 — ChaCha20-Poly1305](https://www.rfc-editor.org/rfc/rfc8439).
- [RFC 9106 — Argon2](https://www.rfc-editor.org/rfc/rfc9106), particularly the recommended memory-constrained Argon2id profile.
- [RFC 9001 — QUIC TLS, Section 6.6 and Appendix B](https://www.rfc-editor.org/rfc/rfc9001), reference methodology for AEAD usage-limit analysis (not a direct WayDisplay limit specification).
- [RFC 9000 — QUIC, path validation and anti-amplification](https://www.rfc-editor.org/rfc/rfc9000), design reference only; WayDisplay is not adopting QUIC.
- [RFC 8899 — Datagram Packetization Layer PMTU Discovery](https://www.rfc-editor.org/rfc/rfc8899).
- OpenSSL [TLS group selection](https://docs.openssl.org/3.5/man3/SSL_CTX_set1_curves/), [TLS configuration](https://docs.openssl.org/3.5/man3/SSL_CONF_cmd/), [EVP cipher API](https://docs.openssl.org/3.5/man3/EVP_EncryptInit/), [TLS exporter API](https://docs.openssl.org/3.5/man3/SSL_export_keying_material/) and [Argon2 KDF](https://docs.openssl.org/3.5/man7/EVP_KDF-ARGON2/). Use documentation matching the installed Arch version.

The prior design review rejected the then-inspected OpenSSL DTLS implementation as the initial UDP solution because its small replay window was unsuitable for the intended packet-rate/reordering workload. This is not a general weakness of DTLS or a claim about every future implementation. The selected profile retains dedicated AES-GCM datagram protection built from OpenSSL primitives and standard TLS on TCP. No custom cipher is proposed.

## 20. Baseline and review status

The source archive and patches 1–16 were reconstructed successfully for this planning document, and the integration paths, protocol version, maximum tile header size and probe functions were checked in the resulting source tree. The earlier design review reported a standalone OpenSSL hybrid TLS/ML-DSA handshake and rejection of a classical-only connection; those were feasibility checks, not integrated WayDisplay tests, and were not repeated for this document. No security code, build configuration or patch file is modified by this plan. No fresh Arch build, protocol implementation, cryptographic benchmark or end-to-end security test has been performed during document generation.

**Next action:** implement patch 17 as the normative security specification, then start the infrastructure and performance work in patches 18–19.
