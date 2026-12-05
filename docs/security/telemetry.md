# Local cryptographic telemetry and sensitive memory (patch 40)

The secure transport owners expose numeric snapshots in `wd_security_telemetry.h`.
They are not a wire protocol and cannot authorize traffic. Sample on the serialized
network owner (authentication pool snapshots use its existing mutex). Do not log
per packet, inspect mutable counters across threads, or export raw objects. The
runtime adapter must aggregate these snapshots into the existing telemetry cadence
and capture final samples before destroying an owner. No new producer queue,
packet allocation, clock call or mutex is required by UDP telemetry.

- UDP: successful seals/opens and corresponding inner plaintext and protected
  datagram bytes (not useful tile payload alone), bad tags, replay/too-old,
  invalid envelope/class, budget and crypto errors. Path snapshots separately
  count wrong endpoint/socket and uninstalled epoch drops. These are component
  counters, not an exhaustive classification of application validation failures.
  A seal is not a successful send. Current/prepared/previous epoch counters are
  summed with retired totals; rotation counts and time from initiation to key
  promotion are separate from cryptographic usage ceilings. Retirement retains
  numeric totals until the path is destroyed. Counters are never used to reset
  budgets or packet numbers.
- TCP: lifetime outer application-record header counts (receive headers are
  not necessarily authenticated), authenticated KeyUpdate counts, plaintext
  bytes accepted by SSL, handshake duration and verified channel class. The
  negotiated fixed group/cipher follows the verified profile. Socket bytes
  include handshake ciphertext and only successful reads/writes; send EAGAINs
  count pressure. Final snapshot survives socket closure until owner destruction.
- Probe: successful kernel send completions or validated unique receives,
  protected bytes, outstanding tickets, selected payload/rate and duration from
  START to committed RESULT (not just transmission duration). The current
  server-side result is normalized against actual successful completions.
- Authentication: submitted jobs, completed verification outcomes, cancelled
  jobs, queue saturation and rate-limit rejections. Cancelled running jobs may
  also have a verification outcome; these counters are not disjoint. Occupied
  and running counts include abandoned running jobs until retirement.
- Registry: control/auxiliary commits, replacements, retirements, stale and
  capacity rejections, pending occupancy and active control. These counts
  survive session replacement; traffic counters remain connection/path scoped.

Do not log passwords, verifiers, private keys, exporter material, proofs,
nonces/IVs, plaintext contents, raw buffers or full provider error stacks.
Use fixed profile/channel labels and local numeric categories only. Fingerprint
output remains an explicit local provisioning action. Production diagnostics
and io_uring actual tile-send completion aggregation remain integration work.

## Memory lifecycle

Application-owned auth pool, auth state, control/auxiliary owners, session keys,
binding frames and UDP epoch/path objects use dedicated anonymous Linux mappings
with `MADV_DONTDUMP`. Allocation fails if the advice cannot be applied; mappings
are cleansed with `OPENSSL_cleanse` before unmapping. This is an owner/epoch
allocation, not a packet-path allocation. The redundant retained UDP AES key
copy is removed after EVP initialization; only the IV is needed by the nonce
constructor. Closing a session continues to revoke keys immediately. Workers
retain their occupied slot until they stop accessing its password.

Authenticated TCP receive buffers opt into final-reference explicit cleansing,
including codec overread padding. Partial/invalid frames are cleared on reader
reset; delivered frames remain valid until their last owner releases them. This
adds a final memory write for decrypted TCP payloads, not a payload copy or queue.
Ordinary plaintext buffers and externally owned encoder buffers retain their
existing lifetime rules. Caller-owned UDP and outbound media buffers must be
retired by the production adapter; the security layer cannot wipe memory still
owned by another consumer. Failed AEAD opens still erase tentative plaintext.

DONTDUMP does not cover OpenSSL's private allocations, Argon2 workspace, stack
copies, ordinary application buffers or swap. No mlock guarantee or global
process dump-policy change is made; secure deployments should configure core
collection and swap policies explicitly. This is defense in depth, not a claim
of secret protection from a privileged process or memory compromise.
