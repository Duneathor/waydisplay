# WayDisplay tests

Choose a directory by the behavior under test. Cross-component tests live with the feature they exercise. Shared assertions are in `test_check.h`.

| Directory | What belongs here |
| --- | --- |
| [audio](audio/) | Capture, playback, clocks, buffering, routing and A/V sync |
| [client](client/) | Client configuration, command line and runtime linkage |
| [clipboard](clipboard/) | Selection capture, delivery and synchronization |
| [common](common/) | Buffers, frame storage, logging, wakeups and compiler checks |
| [compositor](compositor/) | wlroots scenes, readback, XDG, Xwayland and manual desktop probes |
| [input](input/) | Keyboard state and SDL input translation |
| [network](network/) | Handshake, listener binding and port conflicts, TCP and UDP queues, admission and bandwidth |
| [performance](performance/) | Lock tracing and io_uring counters |
| [regression](regression/) | Arch Docker suite, paired UDP and TCP runs, automatic fallback and JSON reports |
| [render](render/) | Dirty regions, SDL uploads, presentation scheduling and telemetry |
| [security](security/) | Authentication, secure transports, provisioning and security fuzzers |
| [server](server/) | Server CLI, capture pacing, dispatch, encoder workers and processes |
| [session](session/) | Connection lifecycle, resize, mode transitions and soak tests |
| [tiles](tiles/) | Tile sizing, codecs, protocol, reassembly, repair and tile fuzzers |
| [vaapi](vaapi/) | VAAPI policy, DRM PRIME import and hardware diagnostics |
| [video](video/) | Codec round trips, frame validation, pacing and video recovery |
| [cmake](cmake/) | Build and source contract checks |
| [fixtures](fixtures/) | Shared media samples and manifests |

## Running a group

From the repository root, use a configured build directory. CTest labels overlap so a test may appear in several groups. For example, the pointer ordering test in the network queue also carries the `input` label.

```sh
ctest --test-dir build-tests-full --print-labels
ctest --test-dir build-tests-full -L '^tiles$' --output-on-failure
ctest --test-dir build-tests-full -L '^network$' --output-on-failure
ctest --test-dir build-tests-full -R '^waydisplay\.tile_repair$' --output-on-failure
```

For a new executable, register its source explicitly with `waydisplay_add_test` in [WayDisplayTests.cmake](../cmake/WayDisplayTests.cmake). Include the directory name in `LABELS` and add other relevant feature labels. Keep the CTest name stable when moving a test. Put feature-specific helpers beside their consumers. Keep assertions enabled in Release builds with `WD_TEST_CHECK` or the suite's existing check helper.

See [testing instructions](../docs/testing.md) for live checks, sanitizers, fuzzing and hardware requirements.
