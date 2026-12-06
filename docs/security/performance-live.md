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

Use the [secure setup instructions](../../README.md#connect-securely) with `bench-secure/waydisplay-security`. Save the fingerprint for `127.0.0.1:5000`. Use your current identity and password if already set up. Let the runner start the server and viewer. Close any WayDisplay server that already uses that port.

## Run a five-second check

```sh
python3 tools/performance/live_runner.py \
  --required bench-secure --workload bench-secure/waydisplay_perf_live_workload \
  --warmup 0 --duration 5 --repeats 1 --out results/required-smoke
```

Enter the WayDisplay password when prompted. The check must authenticate and present a remote frame. If it fails, read the endpoint logs under the result directory. For a retry, give `--out` a new directory name.

## Compare plaintext and required mode

Use the same build for both modes to compare their runtime behavior directly.

```sh
python3 tools/performance/live_runner.py \
  --plaintext bench-secure --required bench-secure \
  --workload bench-secure/waydisplay_perf_live_workload \
  --warmup 5 --duration 30 --repeats 3 --out results/motion
```

The runner alternates the order and prompts once per required session. This workload uses tiles with audio disabled. For input latency, add `--scenario input`, keep the viewer focused, and press **Space** repeatedly during each measurement. Each press changes the picture. Use `--input-driver PATH` for an input program that accepts duration in seconds as its only argument.

For a video test, add `--video-mode force --video-codec h265` and check the logs for successful encode and decode. For an audio test, add `--audio` and use an audio-producing workload. A custom workload receives `motion` or `input` and writes `perf-workload-ready` to stderr after its first frame.

## Read the results

- `results.csv` contains one row per run. `manifest.json` records build hashes, settings and run status. Logs are saved for each run.
- `remote_present_fps` counts remote frame presentations. Input percentiles use matched inputs through successful SDL presentation. Blank percentiles mean there were no matched samples. These timings do not measure physical display scanout.
- Periodic UDP and render counters need complete 60-second log intervals. Use at least `--duration 130` with the default warmup to collect those counters. Process CPU and final memory samples are separate.
- These runs measure loopback. Use two hosts for physical network measurements. [Component benchmarks](benchmarks.md)
