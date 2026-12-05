# Plaintext production transport-owner benchmarks (patch 48)

This benchmark links the same production UDP and TCP owner source files used by the client and server. It exercises IPv4 loopback sockets and real io_uring operations; it does not launch the compositor, SDL renderer, protocol dispatch, encoders or decoders. A missing ring is exit 77 (CTest skip); a transition to syscall fallback fails the workload. No performance threshold is imposed by CTest.

## Build and execute

Build two independently configured Release trees with identical options except `WAYDISPLAY_INSTRUMENT_IO_URING`:

```sh
cmake -S . -B build-perf-off -DCMAKE_BUILD_TYPE=Release -DWAYDISPLAY_BUILD_PERFORMANCE=ON -DWAYDISPLAY_ENABLE_SECURITY=OFF -DWAYDISPLAY_INSTRUMENT_IO_URING=OFF
cmake -S . -B build-perf-on -DCMAKE_BUILD_TYPE=Release -DWAYDISPLAY_BUILD_PERFORMANCE=ON -DWAYDISPLAY_ENABLE_SECURITY=OFF -DWAYDISPLAY_INSTRUMENT_IO_URING=ON
cmake --build build-perf-off --target waydisplay_perf_transport -j
cmake --build build-perf-on --target waydisplay_perf_transport -j
```

Run the smoke tests (build the transport target first):

```sh
ctest --test-dir build-perf-on --output-on-failure -R '^waydisplay\.performance_transport_'
```

Run a paired comparison; repeat for `tcp-server` and `tcp-client`:

```sh
python3 tools/performance/transport_runner.py build-perf-off/waydisplay_perf_transport build-perf-on/waydisplay_perf_transport results/udp-64 \
  --source-revision "$(git rev-parse HEAD)" --build-profile Release --mode udp --batch 64 --entries 256 --payload 1168
```

The defaults are in `wd_config.h`. Vary `--batch` (e.g. 8, 32, 64, 128), `--entries` (at least batch), `--socket-bytes`, and `--payload` (UDP only; use 512, 840, 1168 for patch 44 comparison). The actual socket buffer sizes are recorded because Linux can cap or double requests. `--warmup`, `--duration`, `--repeats` configure the workload. Each measured phase uses a fresh socket and ring so warmup traffic and teardown do not enter elapsed measurement. Warmup primes process/host code and caches, not the measured ring's request pools. `--defaults` reports the compiled configuration.

## Workload and accounting

UDP sends an immutable, deterministic shared `wd_buffer` through `wd_async_udp_send_packet_owned` with an eight-byte synthetic sequence prefix. The receiver uses `client_async_udp_receiver_drain`. Bounded batches permit multiple outstanding requests, with no per-packet round trip. Each batch waits for completion, then receives until all expected datagrams arrive or a bounded grace interval expires; the deadline is included in elapsed measurement. Old-batch datagrams are counted as late and not credited; duplicates within a batch cannot increase useful throughput. Invalid contents or sender failures fail the run. This is a paced batch/barrier workload, not continuously saturated independent workers. Receiver buffers are sized to the expected datagram; the workload is isolated from untrusted traffic.

TCP uses real loopback TCP connections and production server/client asynchronous senders in separate workloads. Server sends `WD_MSG_LINK_PROBE_PING`, client sends `WD_MSG_LINK_PROBE_PONG`. The peer reads with nonblocking `recv`, validates frame header and exact ordered payload contents. Messages are not coalescible selection or pointer updates. These are small control messages, not bulk audio/video throughput. Queued messages are distinct from outstanding SQEs (the production TCP owner serializes sends). `partial` is UDP partial submissions or TCP partial-send resubmissions depending on mode.

`offered`, `admitted`, `kernel_completed` and `peer_validated` are message/datagram counts. `kernel_completed` counts successful whole-message completions, not raw CQEs. `payload_bytes` is peer-validated useful payload excluding the UDP sequence prefix or TCP frame header. Compute Gbit/s as `8 * payload_bytes / elapsed_ns` and operations/s as `peer_validated * 1e9 / elapsed_ns`. UDP loss within the batch credit window is `kernel_completed - peer_validated`; late traffic is separately counted. No presentation counter applies.

The instrumentation-enabled owners emit cumulative begin/end snapshots in addition to lifetime reports. The runner isolates measured snapshots from warmup and teardown; additive counter differences give interval totals. Do not subtract `pending`, `pending_peak` or timing maxima. Receive residency can begin before the measured interval (initial posted receives) and includes wait time. Use interval `submitted / submit_calls`, timing `total_ns / count`, and `bytes * 8 / elapsed_ns` for submission efficiency, mean sampled time and positive CQE byte rate respectively. TCP submission call count is available in instrumented snapshots only. Timing averages are not percentiles. No new per-packet production allocation or clock call is introduced by this patch; snapshots run outside the measured interval.

The paired runner alternates binary order per repetition, records actual buffer sizes and workload dimensions, preserves each CSV/log and ring-snapshot JSON, fingerprints binaries, records source revision and build profile, and writes combined results, median useful throughput and instrumentation throughput difference. A failed child or invalid accounting cannot produce a passing manifest. Source revision is caller-supplied; the runner cannot prove both binaries are from that revision. Use clean, identical builds.

## Limits

No NIC, jumbo-path negotiation, secure transport, syscall-fallback benchmark, compositor-to-render measurement, or physical input latency is covered. Compare repeated measurements on the same host, with equivalent CPU affinity, kernel, dependencies and socket settings. The benchmark uses one polling thread for both transport endpoints and includes deterministic payload validation cost. It does not establish a throughput ceiling for independently scheduled production workers.

## Authenticated owner benchmarks

Build with `WAYDISPLAY_BUILD_PERFORMANCE=ON` and `WAYDISPLAY_ENABLE_SECURITY=ON`.

```sh
cmake --build build-perf --target waydisplay_perf_secure_udp waydisplay_test_security_control
ctest --test-dir build-perf --output-on-failure -R 'waydisplay\.(performance_secure_udp|security_media_benchmark_smoke|security_transport_benchmark_smoke)$'
build-perf/waydisplay_perf_secure_udp --benchmark-uring > secure-udp.csv 2> secure-udp.log
build-perf/waydisplay_test_security_control --benchmark-media 30 > secure-media.csv
```

The authenticated UDP workload negotiates a pinned TLS session and validates the
UDP endpoint, including an encrypted MTU round for the jumbo case. The measured
phase sends protected probe datagrams through the production UDP sender and
opens datagrams in the production receiver's mutable `RECVMSG` buffers using the
kernel-supplied source address. Batches reuse ciphertext storage after send
completion. The TLS report must agree with local completions and fresh
authenticated receives. The CSV separates offered, admitted, send-completed and
peer-validated packets from useful payload and protected datagram bytes and
records the actual socket buffer sizes. Batch
turnaround and packet validation are included in elapsed time. The probe deadline
can stop sends before the configured packet limit. Exit 77 means the benchmark
could not initialize the required rings. A ring failure after initialization fails
the run. The syscall benchmark also covers encrypted jumbo loopback.

The media workload keeps authenticated video and audio TLS channels busy on
loopback. The producer and receiver run on separate threads and use the secure
owners' framing, partial writes and retained buffers. The receiver validates
order and contents. The CSV records elapsed time including final drain,
peer-validated payload bytes, protected TCP bytes accepted by the kernel, and
send-backpressure events. The default duration is five minutes plus a separate
warmup. `--benchmark-media-smoke` measures one second.

The workloads use deterministic probe and media fixtures. Physical NIC
throughput, codec costs, desktop presentation and input-to-present latency
require measurements on the live application.

For matched compositor and SDL runs in plaintext and required-security modes, see [live compositor and SDL benchmarks](performance-live.md).
