# Performance measurement framework (patch 45)

Enable `WAYDISPLAY_BUILD_PERFORMANCE=ON` and build `waydisplay_perf`.
This target is not installed and does not change runtime policy. Its initial
adapter measures synthetic probe generation and hashing, not networking.

```sh
cmake -S . -B build-perf -DWAYDISPLAY_BUILD_PERFORMANCE=ON -DCMAKE_BUILD_TYPE=Release
cmake --build build-perf --target waydisplay_perf
ctest --test-dir build-perf -R '^waydisplay.performance_' --output-on-failure
python3 tools/performance/run.py build-perf/waydisplay_perf results/run-01 \
    --source-revision "$(git rev-parse HEAD)" --build-profile Release
```

Defaults in `wd_config.h`: five seconds warmup, 30 seconds measurement, five
repetitions per instrumentation mode. Media and soak durations are reserved
for future adapters. Use `--warmup 0 --duration 1 --repeats 1` for a short
smoke, not for a performance conclusion. A run directory must not already
exist. Capture exact source/dirty-tree and compiler/dependency metadata in the
caller-supplied build profile and revision; the runner records binary SHA-256,
CPU model/affinity, kernel, settings, deterministic workload hashes and status.
Future production adapters must add NIC, ring, codec and network metadata.

Workload helpers generate canonical RGBA bytes, signed little-endian PCM bytes,
synthetic input bytes and probe bytes from a seed and index. These are offline
fixtures, not valid encoded access units, protocol input messages or complete
visual frames. The self-test checks fixed hashes and changed indices. Actual
media and application input adapters remain future work.

CSV schema 1 separates elapsed monotonic nanoseconds, operations, generated
payload bytes, checksum, sampled latency count, histogram overflow and
percentiles. Transport counters (offered, admitted, kernel completed, peer
validated, presented) are empty because this adapter cannot measure them.
Do not interpret missing counters as zero. Future adapters must distinguish
payload, protected bytes and physical link bytes. Latency uses fixed 1-us
buckets up to 4.096 ms; overflow percentiles report the observed maximum as a
conservative upper bound. Percentiles are nearest-rank bucket upper bounds,
not exact observations. Maximum is exact for sampled operations. Timing is
sampled every 128 operations; unsampled runs have empty latency fields.
The two modes alternate order per repetition. Both retain the monotonic phase
clock and checksum; their difference estimates incremental sampling overhead,
not the total cost of all instrumentation. Warmup counters are discarded.

Use the production transport owners to measure runtime networking and preserve existing
security and completion accounting semantics.
