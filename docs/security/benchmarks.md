# Offline AEAD performance baseline (patch 19)

Arch is the reference platform. The selected ciphers remain AES-256-GCM for
UDP and TLS ChaCha20-Poly1305 for audio/video. This tool characterizes the cost
of those primitives, not the throughput of a complete encrypted WayDisplay
session. It is a development target, not installed, not a network endpoint,
and not part of the disabled-security build.

## Build and run

```sh
cmake --preset release -DWAYDISPLAY_ENABLE_SECURITY=ON \
    -DWAYDISPLAY_BUILD_TESTS=ON -DCMAKE_EXPORT_COMPILE_COMMANDS=ON
cmake --build --preset release --target waydisplay_bench_aead -j
ctest --test-dir build-release -R '^waydisplay.security_aead_benchmark_smoke$' --output-on-failure

# Single-owner baseline: all sizes, both ciphers, four modes, three repetitions.
./build-release/waydisplay_bench_aead > aead.csv 2> aead-environment.txt

# Scaling: both cache regimes and all worker counts, 1400-byte inner records.
./build-release/waydisplay_bench_aead --cipher aes --size 1400 \
    --workers all --cache both > aes-scaling.csv 2> aes-environment.txt

# Jumbo MTU / bulk UDP path and TLS record-sized media workload.
./build-release/waydisplay_bench_aead --cipher aes --size 8900 --workers all --mode seal
./build-release/waydisplay_bench_aead --cipher chacha --size 16385 --workers all

# CPU-affinity-controlled example; choose allowed CPUs on the reference host.
taskset -c 0-3 ./build-release/waydisplay_bench_aead --workers 4 --size 1400 --packets 100000
```

Use `--help` for valid arguments. Defaults and bounds live in
`include/waydisplay/wd_config.h`; these are offline workload parameters, not
runtime security policy. The fixed cryptographic field widths and UDP header
layout come from `wd_protocol.h`. All numeric options are bounded. No password,
server identity, or network access is needed; the existing security backend
must successfully initialize and fetch the approved algorithms.

Use `release` or `native` consistently; save `compile_commands.json` and the
compiler/link configuration alongside CSV output. Metadata on stderr includes
the loaded OpenSSL version, OpenSSL build flags, cipher providers, compiler,
CMake build type, CPU model/flags (including AES/VAES where exposed), CPU
affinity and available governors. Record the OS, host load, SMT topology,
thermal/frequency policy, CPU quota and OpenSSL environment overrides separately
when comparing systems. A VM may hide hardware features or PMU counters.
Prefer several independent runs; compare medians and inspect individual rows.

## Workloads and accounting

| Mode | Timed work |
| --- | --- |
| `seal` | Construct record AAD/nonce; AEAD encrypt and retrieve full tag |
| `open` | Verify tag and decrypt pre-generated ciphertext into private staging |
| `roundtrip` | Construct header, seal and authenticated-open in the same worker |
| `reject` | Open pre-generated ciphertext with an invalid tag; erase rejected staging |

Default inner plaintext sizes are 64, 128, 256, 512, 1024, 1400 and 8900 bytes;
ChaCha also includes a 16385-byte TLS inner plaintext (16 KiB application data
plus one content-type byte). AES uses the exact 16-byte UDP outer header as AAD,
96-bit nonce and full 16-byte tag. For ChaCha the benchmark uses 5-byte TLS
record AAD and the TLS sequence/IV XOR convention. This is **not** a libssl
record or TCP benchmark. TLS framing, transport, handshake, key updates and
backpressure are measured later. The application may have further headers
inside the protected bytes (e.g. a tile header); `useful_gbps` for AES counts
all inner bytes, not just pixel data. It excludes the TLS content-type byte
for ChaCha. `record_gbps` counts the protected record plus its AAD/header and
tag, excluding IP, UDP/TCP and link-layer overhead. Roundtrip counts one
logical record, not two. Reject mode counts attempted record bandwidth but
zero useful bytes. None of these rates are measured NIC goodput.

Each worker/case/repetition has an independent CSPRNG key and IV. Every seal
uses a distinct counter, including warm-up. Key/context setup, synthetic input
initialization and open/reject dataset generation are outside the timed
interval. Per-key operation/byte/block budgets and invalid-open counts are
bounded by the specification; a larger benchmark uses more independent cases,
not unlimited encryption under one key. The open/reject workload intentionally
reuses a finite dataset to measure EVP processing only: no new encryption
occurs under those nonces. It does not model accepted replayed packets. Actual
anti-replay and malformed-header rejection are measured once the UDP admission
and replay implementation exists. No production path may publish failed opens.

Hot mode uses one record and three buffers per worker. Rotating mode uses a
bounded approximately 4 MiB working set per worker (or less for very short
runs), including record metadata and three buffers; this is not a guarantee
of cold cache. The tool uses independent reusable EVP contexts, preallocated
input/ciphertext/output buffers and reserved latency samples. There are no
explicit tool allocations in the timed loop; provider-internal allocation
behavior is not instrumented. Use external allocation profiling if needed
(e.g. heaptrack with a single filtered case; do not compare instrumented
throughput to uninstrumented results). Actual queue occupancy and memory/NIC
bandwidth belong to the subsequent integrated benchmarks. The tool does not
create a producer/consumer queue or introduce a production worker policy.

## CSV columns

- `cipher`, `mode`, `cache`, `workers`, `inner_bytes`, `slots_per_worker`,
  `repeat`, `records`: workload identifiers, records across all workers.
- `wall_s`, `records_s`, `useful_gbps`, `record_gbps`: elapsed wall time from
  simultaneous release of prepared workers through the last timed operation;
  Gbps uses decimal 1e9 bits/s. No pacing: compare saturation throughput with
  the 1, 2.5 and 10 Gbps engineering targets. Not a pass/fail performance gate.
- `latency_samples`, `p50_ns`, `p95_ns`, `p99_ns`: nearest-rank percentiles of
  sampled local operation latency (default every 128th operation). Includes
  clock overhead and scheduling; no subtraction or claim of network latency.
  Short runs have too few samples for meaningful tail estimates.
- `cpu_ns_record`, `cpu_cores`: summed thread CPU time per logical record and
  average CPU core-equivalents (thread CPU seconds divided by wall seconds).
- `cycles_record`, `cycles_inner_byte`: summed per-thread user-mode hardware
  CPU cycles, normalized by logical records or attempted inner bytes. Linux
  perf events are optional; multiplexed counts are scaled by enabled/running
  time. `NA` means unavailable, not zero or estimated from nominal clock.

The smoke test checks both algorithms for roundtrip, reused contexts, distinct
nonces, rejection of changed AAD/ciphertext/tag, cleared rejection staging,
and successful multi-worker and large-record runs. AES-GCM is also checked
against the specification's main challenge known-answer vector. The smoke test
is correctness-only and deliberately has no throughput threshold. Integrated
packet loss, rekey, TLS and io_uring tests remain later work. No extra network
probe is introduced by this benchmark; the existing encrypted MTU and
throughput probes will measure actual secure transport when implemented.

## Integrated authenticated UDP probe benchmark (patch 44)

Build the security control integration executable in an optimized test build.
The normal CTest smoke test verifies accounting and usable rekeys without a
performance threshold. Run the longer workload explicitly:

```sh
cmake --preset release -DWAYDISPLAY_ENABLE_SECURITY=ON \
    -DWAYDISPLAY_BUILD_TESTS=ON -DCMAKE_EXPORT_COMPILE_COMMANDS=ON
cmake --build --preset release --target waydisplay_test_security_control -j
ctest --test-dir build-release -R '^waydisplay.security_transport_benchmark_smoke$' --output-on-failure
./build-release/waydisplay_test_security_control --benchmark > transport.csv 2> transport-environment.txt
```

Save the existing AEAD benchmark results and metadata alongside these results.
For a reference comparison, record `lscpu`, `uname -a`, `openssl version -a`,
`cc --version`, `taskset -pc $$`, CPU governor (if exposed), host load, build
flags and CPU quota. Optionally pin both measurements to the same allowed CPU.

Each size/repetition creates a fresh TLS-authenticated session, validates its
UDP endpoint and performs exactly one real encrypted throughput probe round.
The production probe START/RESULT messages, AES-GCM envelope, replay window,
source endpoint checks, synthetic inner packet, completion ticket and report
accounting are used without altering the wire format or duration. The tested
payload sizes are the configured minimum, the midpoint and the conservative
fallback maximum (512, 840 and 1168 bytes with current constants). Larger
negotiated MTUs and jumbo packets remain outside this integrated workload.

The measured loop is capped at `WD_SECURITY_BENCH_DEFAULT_PACKETS` (32768)
plus `WD_SECURITY_BENCH_WARMUP_PACKETS` (1024), or the actual probe send
deadline, whichever comes first. Each packet has unique production crypto
state; warmup packets count toward the real report but not the timing CSV.
The comparison uses the same packet count, warmup, synthetic bytes and inner
header size over independent plaintext IPv4 loopback sockets. It serializes
and parses the existing header without AEAD/replay/session policy. Plaintext
is an offline comparator only; it is never sent on the authenticated path.
The secure case is always measured first. Report results as paired loopback measurements.

The integrated CSV is separate from the offline AEAD CSV:

| Field | Definition |
| --- | --- |
| `mode`, `repeat`, `payload_bytes`, `datagram_bytes` | Paired workload and actual UDP payload size |
| `packets`, `warmup_packets` | Measured and excluded warmup packets |
| `elapsed_ms`, `payload_Gbps`, `wire_Mbps`, `packets_per_s` | Wall time from first timed preparation through final receive validation, decimal bit rates; wire excludes UDP/IP/link headers |
| `prepare_ns_per_packet` | Mean synthetic packet construction and, for secure mode, seal/ticket issuance |
| `transport_ns_per_packet` | Mean send, poll, receive and, for secure mode, completion accounting |
| `receive_ns_per_packet` | Mean source/header validation and, for secure mode, authenticated open, replay and probe accounting |
| `p50_ns`, `p95_ns`, `p99_ns` | Nearest-rank percentiles of all measured one-way serialized service times, including clock calls and scheduling |

Latency storage is allocated before sending and sorted outside the timed
loop. There is no explicit benchmark allocation per packet. This does not
establish absence of allocations inside the library/kernel. The real probe
report includes warmup traffic, and its selected wire rate uses the fixed
protocol probe duration and safety margin; it is not the short active-loop
saturation estimate in the CSV. A capped round deliberately waits for the
normal report deadline. The benchmark checks both endpoints' packet/byte
accounting and selected rate before proceeding.

After the round, activate the control path and perform three successive UDP
rekeys over genuine TLS control sockets (one in smoke mode). Stderr records
request-to-promotion time and request-to-usable time, with an ordered control
message and a fresh authenticated compressed tile verified under the new epoch
at sequence zero. Authentication timing is also reported, but uses the existing
low-cost test Argon2id verifier, not production password-hashing parameters.

These measurements are single-threaded, hot-buffer, serialized loopback
service measurements with one packet in flight. They exclude production
io_uring scheduling, NIC saturation, queue occupancy, independent peer CPU
scaling, sustained TLS application-data throughput, capture/encode/render,
input-to-present latency and allocation profiling. They do not establish the
1/2.5/10 Gbps deployment targets.
Use the patch 19 tool for isolated cipher cost and larger record sizes. Do not
change crypto policy or production probe duration to improve benchmark results.
