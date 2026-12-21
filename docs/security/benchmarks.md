# Component benchmarks

Use [the live runner](performance-live.md) to measure the real desktop. Component tools isolate transport and cipher work on the same machine. For paired UDP and TCP tile measurements and automatic fallback checks, use the [Arch regression suite](../../tests/regression/README.md).

```sh
cmake -S . -B build-perf -DCMAKE_BUILD_TYPE=Release \
  -DWAYDISPLAY_ENABLE_SECURITY=ON -DWAYDISPLAY_BUILD_PERFORMANCE=ON \
  -DWAYDISPLAY_BUILD_TESTS=ON
cmake --build build-perf --target waydisplay_perf waydisplay_perf_transport \
  waydisplay_perf_secure_udp waydisplay_bench_aead waydisplay_test_security_control
```

| Measure | Command |
| --- | --- |
| Synthetic operation timing | `build-perf/waydisplay_perf --help` |
| Plaintext UDP transport on loopback | `build-perf/waydisplay_perf_transport --mode udp` |
| Plaintext TCP transport on loopback | Use `--mode tcp-server` or `--mode tcp-client` with the same executable. |
| Authenticated UDP loopback | `build-perf/waydisplay_perf_secure_udp --benchmark-uring` |
| Authenticated TCP media framing | `build-perf/waydisplay_test_security_control --benchmark-media 30` |
| Authenticated loopback probe and syscall comparator | `build-perf/waydisplay_test_security_control --benchmark` |
| Cipher cost | `build-perf/waydisplay_bench_aead` |

Save stdout (CSV) and stderr (configuration and diagnostics) separately. Compare repeats using the same compiler, CPU affinity, kernel, and socket settings. Useful throughput counts payload accepted by the receiver. Send completions, wire bytes, and useful bytes are separate counters. An exit status of 77 from an io_uring workload means the required ring could not initialize.

For instrumentation overhead, build the same plaintext transport target twice with `WAYDISPLAY_INSTRUMENT_IO_URING` off and on. Pass both binary paths to `tools/performance/transport_runner.py`. See its `--help` for the output directory, source revision and workload options. Compare begin/end snapshots for additive counters. Peak queue depth and timing maxima are reported directly.

These tools do not measure real NIC bandwidth, codec quality, or input-to-display latency. See [Testing](../testing.md) for functional checks.
