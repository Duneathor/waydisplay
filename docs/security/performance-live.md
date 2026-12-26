# Live performance tests

The runner starts the real server and viewer on one computer. Run from a terminal on the desktop that will display the viewer. Use the same machine, workload, graphics settings, and build options for every comparison.

## Build and prepare

```sh
cmake -S . -B bench-secure -DCMAKE_BUILD_TYPE=Release \
  -DWAYDISPLAY_ENABLE_SECURITY=ON -DWAYDISPLAY_BUILD_PERFORMANCE=ON \
  -DWAYDISPLAY_LOG_LEVEL=STATS
cmake --build bench-secure --target waydisplay_server_wlroots waydisplay_client_sdl \
  waydisplay_security_tool waydisplay_perf_live_workload
```

Use `--lite bench-secure --provision-security` for a password-only run or `--full bench-secure --provision-security` for encrypted transport. The diagnostics script also accepts `WAYDISPLAY_DIAGNOSTIC_PROFILES=lite`.

For unattended loopback tests, the runner creates a temporary configuration and a random password per run. Full mode also creates and pins a local identity. The runner uses `setsid` from util-linux to give each process a private terminal. It answers both `set-password` prompts during setup and the viewer’s login prompt on each connection. It checks that echo is disabled before every response. The runner removes the configuration when both endpoints stop.

To use an existing identity, omit `--provision-security` and follow the [secure setup instructions](../../README.md#connect-securely) with `bench-secure/waydisplay-security`. Pin the fingerprint for the loopback TCP endpoint, normally `127.0.0.1:5000`. Leave the port free for the runner and enter the password at the viewer prompt.

## Select endpoints and transport

By default the runner binds the server to 127.0.0.1 on TCP and UDP 5000.
It leaves the viewer's local port unspecified so Linux can resolve the
loopback conflict automatically. To pin all sockets use
`--tcp-port 5500 --server-udp-port 5501 --udp-port 6500`. The runner's
`--udp-port` sets the viewer destination. In the server executable that
flag sets the tile source.

Use `--tile-transport udp` or `--tile-transport tcp` to require a transport
and verify the endpoint logs. Use `--tile-transport auto` to record what
negotiation selects. For paired measurements see the
[Arch regression suite](../../tests/regression/README.md).

## Run a five-second check

```sh
python3 tools/performance/live_runner.py \
  --full bench-secure --workload bench-secure/waydisplay_perf_live_workload \
  --warmup 0 --duration 5 --repeats 1 --out results/full-smoke
```

Enter the WayDisplay password when prompted. The check must authenticate and present a remote frame. If it fails, read the endpoint logs under the result directory. For a retry, give `--out` a new directory name.

## Compare plaintext and full mode

Use the same build for both modes to compare their runtime behavior directly.

```sh
python3 tools/performance/live_runner.py \
  --plaintext bench-secure --full bench-secure \
  --workload bench-secure/waydisplay_perf_live_workload \
  --warmup 5 --duration 30 --repeats 3 --out results/motion
```

The runner alternates the profile order. Without `--provision-security`, enter the password once per authenticated connection. The runner starts with video and audio disabled. The standalone viewer uses automatic negotiation for both. For input latency, add `--scenario input`, keep the viewer focused, and press **Space** repeatedly during each measurement. Each press changes the picture. Use `--input-driver PATH` for an input program that accepts duration in seconds as its only argument.

For a video test, add `--video-mode force --video-codec h265`. The runner checks codec negotiation and requires decoded video presentation within the measurement window. Add `--nvenc-video` to require NVIDIA encoding and software decoding. The runner checks the [configured NVENC backend](../hardware-acceptance.md#check-nvidia-encoding) and rejects runs that use another encoder. Use `--nvenc-path prime` or `--nvenc-path upload` for a measured comparison. Each requires STATS or DEBUG logging and complete server intervals after warmup. Use `--link N` to pass a cap in KiB/s to the viewer.

To measure audio, add `--audio` to the runner command and use a working PipeWire session manager and playback device. The runner selects `--audio on` for this test and `--audio none` otherwise. The supplied workload plays a 500 Hz tone. The client must queue non-silent PCM while its playback clock advances. A custom workload receives `motion` or `input` and writes `perf-workload-ready` to stderr after its first frame.

## Interactive sessions

Use a dedicated X11 viewer display with xdotool installed. The driver selects the viewer by PID and title, focuses it, moves the pointer, presses Space repeatedly and resizes the window. Run on a display with room to grow by 64 by 32 pixels.

```sh
python3 tools/performance/live_runner.py \
  --full bench-secure --provision-security --interactive --reconnect --audio \
  --video-mode force --video-codec h264 --software-video --compositor-renderer pixman \
  --workload bench-secure/waydisplay_perf_live_workload --display-size 800x600 \
  --duration 30 --warmup 5 --repeats 1 --out results/interactive
```

Reconnect restarts the viewer against the same server and workload before measurement. The interactive check requires remote key and pointer events, a correlated presentation, a new remote size and clean shutdown. Forced video must present before and after resize. The server must also receive the recovery tile epoch from the viewer. Returning to video after a recovery timeout fails this check. For another viewer backend, supply `--input-driver PATH`. The driver receives the viewer PID through `WAYDISPLAY_CLIENT_PID`. Custom interactive workloads must emit `perf-workload-key` and `perf-workload-pointer` when they receive events.

The [runtime diagnostics script](../../tools/run-runtime-diagnostics.sh) accepts `WAYDISPLAY_DIAGNOSTIC_INTERACTIVE=1` and `WAYDISPLAY_DIAGNOSTIC_PROFILES=full`. It provisions disposable credentials automatically for full sessions. Build the security tool in both endpoint builds. When invoking the Python runner directly, pass `--provision-security` for the same behavior. Run native measurements separately from Memcheck and sanitizers. Diagnostic failures and endpoint exit codes are retained in the manifest. Use Memcheck with its default VEX optimization level. Disabling VEX optimization changed the number of undefined-value reports in the full-process test. Record the Valgrind version and options when comparing results. Any nonzero error summary in an endpoint log fails validation, even if another process in the log reports zero.

## Read the results

For DRM PRIME and VAAPI checks, see [Hardware acceptance](../hardware-acceptance.md). It covers the optional `--require-gpu-encode` check and software controls.

- `results.csv` contains one row per run. `manifest.json` records build hashes, settings and run status. Logs are saved for each run.
- `remote_present_fps` counts remote frame presentations. Input percentiles use matched inputs through successful SDL presentation. Blank percentiles mean there were no matched samples. These timings do not measure physical display scanout.
- Periodic tile and render counters need complete 60-second log intervals. Use at least `--duration 130` with the default warmup to collect those counters. Process CPU and final memory samples are separate.
- These runs measure loopback. Use two hosts for physical network measurements. [Component benchmarks](benchmarks.md)

Each run writes `intervals.json` with monotonic client windows and separately timestamped server reports. Video inputs are matched by content epoch and frame ID using the latest injection preceding capture. The sample records elapsed time to a successfully presented frame. Multiple inputs can precede one capture. The built-in driver spaces pointer movement, key press and release so each can reach a different capture. The server still tags only the latest injection. A late presentation is counted in both `inputs_presented_late` and `inputs_without_correlation` and is excluded from input percentiles. Read the counts of rejected and unmatched events alongside the percentiles.

Every profile requires clean endpoint exits and the server shutdown record. An input scenario with no offered events is marked `insufficient` and exits unsuccessfully. A measured input run also needs a remote presentation and a correlated input. A readiness frame alone does not qualify.

Comparisons require schema 2 manifests from builds with CMake cache metadata. Regenerate older baselines. Build type, compiler settings, active configuration flags, feature toggles, instrumentation and logging must agree. Requested and negotiated tile transports must match across baselines. Executable hashes may differ between revisions. Check runtime drivers and hardware separately.

Supply `--baseline results/previous/manifest.json` to generate `comparison.json`. It reports the median of each run-level metric by profile, sample counts and the current median minus the baseline median. Use matching workload paths and hashes, timing, CPU affinity, drivers and media options. Only successful runs contribute. Compare the recorded builds and endpoint logs before attributing a change to code.

For tile sessions, `inputs_received_on_tiles` counts distinct offered inputs whose tagged first fragment reached the viewer. The `input_tile_receive_*_ms` percentiles use the viewer's monotonic clock at both ends. A packet arriving does not establish presentation. The viewer can replace a pending tile with a newer generation before uploading it. Only exact matches on successful presentation count toward the smoke test. For forced interactive video, `video_resize_recovery_ms` measures the gap from the first resized presentation to video in a newer epoch after recovery tiles were shown. It excludes the window resize debounce.

### Reproducing dependency diagnostics

Keep the installed-library results alongside any comparison with alternate libraries. On Debian 13, the software Vulkan client with Mesa 25.0.7 triggered a zero-size reallocation report in Lavapipe. A separate run using Mesa 26.1.6 and one Lavapipe worker was clean. The isolated AV1 encoder reported invalid writes inside FFmpeg 7.1.5 during codec setup. Repeat with 7.1.6. For HEVC, compare the distribution x265 4.1 library with the same release built with `-DENABLE_ASSEMBLY=OFF` in a separate directory. Verify the resolved paths printed by `tools/run-codec-memcheck.sh`. The scalar build isolates assembly-specific reports and must not be used to claim that the optimized library passed. These are test environment choices. Production codec and renderer selection are unchanged.
