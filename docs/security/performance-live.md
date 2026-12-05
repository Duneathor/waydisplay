# Live compositor and SDL benchmarks

The live runner starts the real headless compositor and SDL viewer on one Linux desktop over IPv4 loopback. Its SDL workload runs inside the compositor. It supports plaintext and required-security transport. Run from a terminal in the desktop session that will display the viewer.

## Build both profiles

Use the same compiler, dependencies and CMake build type for both profiles. Enable STATS logging to collect periodic UDP and render counters.

```sh
cmake -S . -B bench-plain -DCMAKE_BUILD_TYPE=Release \
  -DWAYDISPLAY_ENABLE_SECURITY=OFF -DWAYDISPLAY_LOG_LEVEL=STATS
cmake --build bench-plain --target waydisplay_server_wlroots waydisplay_client_sdl

cmake -S . -B bench-secure -DCMAKE_BUILD_TYPE=Release \
  -DWAYDISPLAY_ENABLE_SECURITY=ON -DWAYDISPLAY_LOG_LEVEL=STATS \
  -DWAYDISPLAY_BUILD_PERFORMANCE=ON
cmake --build bench-secure --target waydisplay_server_wlroots waydisplay_client_sdl \
  waydisplay_security_tool waydisplay_perf_live_workload
```

Provision under the desktop account. For a new identity only, run `bench-secure/waydisplay-security init` and `bench-secure/waydisplay-security set-password`. An existing identity can be reused with its current password. [Provisioning and storage details](runtime-configuration.md#provisioning-local-only)

For this single-host setup, read the fingerprint directly from the local server identity and pin it for the runner's exact address and port.

```sh
security=bench-secure/waydisplay-security
endpoint=127.0.0.1:5000
"$security" check-server &&
  pin=$("$security" fingerprint) &&
  { [ "$("$security" trust-show "$endpoint" 2>/dev/null)" = "$pin" ] ||
    "$security" trust "$endpoint" "$pin"; } &&
  "$security" check-client "$endpoint"
```

If you use `--tcp-port` on the runner, set `endpoint` to that port. If a different pin is already stored, verify the identity before using `trust-replace`. If a run fails, the runner prints its endpoint error and keeps the full logs under the run directory. A retry needs a new `--out` directory.

## Verify and measure

First verify that the authenticated client presents a live desktop. Enter the password at the SDL client's terminal prompt. A successful run requires a frame to reach SDL after the workload starts.

```sh
python3 tools/performance/live_runner.py \
  --required bench-secure --workload bench-secure/waydisplay_perf_live_workload \
  --warmup 0 --duration 5 --repeats 1 --out results/required-smoke
```

For an interactive end-to-end check, extend the required run to 60 seconds or launch the same peers directly. Check that Space changes the remote pattern, resize the viewer, and use a text-capable Wayland app to check clipboard transfers in both directions. With an isolated test profile, verify that an incorrect password or missing pin prevents the session. After a control disconnect, start a fresh viewer and authenticate again.

Then run the matched tile workload. The default workload updates a fullscreen pattern at 60 Hz. Tile mode and no audio are defaults for this comparison. The runner rotates profile order across repeats and prompts once per required session.

```sh
python3 tools/performance/live_runner.py \
  --plaintext bench-plain --required bench-secure \
  --workload bench-secure/waydisplay_perf_live_workload \
  --warmup 5 --duration 30 --repeats 3 --out results/motion
```

For input latency, add `--scenario input` and press Space at a steady cadence during the measurement window. Space changes the test pattern. Keep the SDL viewer focused and the pointer stationary to reduce unrelated input. To automate this, add `--input-driver /absolute/path/to/executable`. The runner starts that executable at the beginning of each measurement and passes the requested duration in seconds as its only argument. Use the same input schedule for every profile. The input driver operates in the viewer's desktop session.

For a video pass, use `--scenario motion --video-mode force --video-codec h265` and confirm from the logs that encoding and decoding actually activated. Use a separate output directory for every scenario. The built-in workload has no audio source. Use an audio-producing Wayland workload and `--audio` for audio testing. A custom workload executable receives `motion` or `input` as its first argument, and must write `perf-workload-ready` to stderr after it presents its first frame. It may write `perf-workload-error:` before a failure. For two-host, NIC, physical input or measured scanout runs, launch the peers directly using the same build and workload. [Command-line options](../command-line.md)

## Read the results

- `manifest.json` records the schedule, binary and workload hashes, build settings, environment and run status. `results.csv` has one row per run. Endpoint and optional input-driver logs are kept in each run directory.
- Resource samples cover the compositor, viewer and startup workload processes. CPU uses Linux process accounting over the measurement window. RSS is the final sample. The common `interval_*` counters sum complete STATS records captured inside the window, with the number of intervals reported alongside each total. Short or quiet runs may have no complete intervals.
- Both profiles record exact remote-present counts within the monotonic window and sequence-correlated input latency percentiles. A sample ends when `SDL_RenderPresent` succeeds. The runner allows one second for a match by default and reports queue rejections and offered inputs without a match. The unmatched count includes inputs that did not cause a correlated tile update. Blank percentiles mean no matching sample was collected.
- `WAYDISPLAY_PERF_TRACE=1` enables per-frame and per-input logging on the client, and the runner applies it for both profiles. Keep both profiles on the same host and use the same logging and workload settings throughout. Use the component harness for dedicated owner throughput, and record hardware and profiler runs separately. [Transport owner benchmarks](performance-transport.md)
