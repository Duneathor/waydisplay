# Production io_uring instrumentation

Configure with `-DWAYDISPLAY_INSTRUMENT_IO_URING=ON` (default OFF).
The server UDP/TCP senders and client UDP receiver/TCP sender retain owner-local
counters under their existing serialization. Disabled builds contain neither
counter storage nor timing calls. No wire or queue policy changes are made.

Each ring teardown emits one `wd_uring_perf owner=...` key/value record to stderr.
Capture stderr independently of the benchmark CSV. The records cover the entire
ring lifetime, including startup, warmup, drain and cancellation; use fresh
processes for independent cases. The production workload adapter will provide
measurement phase isolation in later patches.

- `prepared`, `submitted`, `completions`: separate SQE preparation, positive
  submit return totals and observed CQEs. `submit_calls` counts API calls, not
  necessarily syscalls. `partial_batches` compares positive submit returns to
  SQ readiness before the call. Zero and negative returns are separate.
- `pending` and `pending_peak`: prepared minus observed completions, including
  not-yet-submitted requests and cancellation SQEs. Outstanding requests at
  forced teardown are reported rather than fabricated as completions.
- `bytes`: positive non-cancel CQE results (kernel bytes, not peer-validated
  payload). `errors` includes negative cancellation results; `canceled` counts
  ECANCELED, and `cancel_cqes` counts cancellation operation completions.
- `partial_tcp`: existing CQE partial-resubmit events, excluding syscall fallback.
- `prep`: successful SQE acquisition through request preparation; `submit`:
  submit call duration; `dispatch`: successful CQE peek through CQE acknowledgement
  (includes existing callbacks); `residency`: sampled data request acquisition
  through observed CQE dispatch entry, including queue and kernel time. Receive
  residency includes waiting for traffic; it is not CPU overhead. Cancellation
  requests are excluded from residency timing.

Timing groups report count, total and maximum nanoseconds; mean is total/count.
Sampling uses `WD_PERF_SAMPLE_INTERVAL` in wd_config.h. This is deterministic
sampling, not a latency distribution; periodic workloads can bias samples.
No new per-packet allocation or lock is introduced. The report serializes stderr
only at ring teardown. Syscall fallback is not instrumented by these counters.

Build and run the counter regression with CTest:

```
cmake --preset release -DWAYDISPLAY_INSTRUMENT_IO_URING=ON -DWAYDISPLAY_BUILD_TESTS=ON
cmake --build --preset release --target waydisplay_test_uring_perf
ctest --test-dir build-release -R '^waydisplay\.performance_uring_counters$' --output-on-failure
```

Real production throughput and instrumentation overhead comparisons are patch 48
work; no throughput claims follow from the counter unit test.
