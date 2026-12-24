# Hardware acceptance

Use a Linux desktop with access to the GPU render node. Record the source revision, build options, CPU affinity, GPU model, driver versions, kernel, session type and network setup alongside the results. Run native and instrumented builds separately. Use [the live runner build](security/performance-live.md#build-and-prepare) with Release and STATS, adding `-DWAYDISPLAY_BUILD_TESTS=ON`. Build the full tree before running CTest.

## Check available paths

```sh
cmake --build bench-secure
ctest --test-dir bench-secure --no-tests=error -V -L hardware
ctest --test-dir bench-secure --no-tests=error -V -R '^waydisplay[.]performance_(secure_udp|transport_)'
```

Save the individual outcomes. Driver discovery can complete even when no codec is available. A skipped VAAPI import, VPP, encoder, decoder or io_uring case leaves that capability unverified. Check both endpoint logs for transport fallback. Record the actual render node and `vainfo` output if available. A successful loopback connection can use nonblocking sockets.

## Compare steady-state runs

Use a viewer display large enough for the requested window. Keep the tile transport consistent across hardware comparisons. The commands below explicitly require UDP so a fallback cannot change the link estimate between runs. For a TCP-only environment, change the shared option to `--tile-transport tcp` and use separate baselines. The following Bash commands start separate runs with identical workload, timing and requested output. Run each on a fresh results path. Preserve failures and continue with the remaining supported cases.

```bash
run_live() {
    local case_name=$1
    shift
    python3 tools/performance/live_runner.py \
        --tile-transport udp --workload bench-secure/waydisplay_perf_live_workload \
        --display-size 1920x1022 --session-fps 60 --warmup 5 --duration 130 --repeats 3 \
        --out "results/$case_name" "$@"
}
run_live tiles --plaintext bench-secure --compositor-renderer gles2
run_live tone --plaintext bench-secure --compositor-renderer gles2 --audio
run_live cpu-gles --plaintext bench-secure --compositor-renderer gles2 --video-mode force --video-codec h264 --software-video
run_live gpu-avc --plaintext bench-secure --compositor-renderer gles2 --video-mode force --video-codec h264 --require-gpu-encode
run_live gpu-hevc --plaintext bench-secure --compositor-renderer gles2 --video-mode force --video-codec h265 --require-gpu-encode
run_live gpu-vk --plaintext bench-secure --compositor-renderer vulkan --video-mode force --video-codec h265 --require-gpu-encode
run_live cpu-pixman --plaintext bench-secure --compositor-renderer pixman --video-mode force --video-codec h264 --software-video
run_live security --plaintext bench-secure --full bench-secure --provision-security --compositor-renderer gles2
```

The supplied audio workload produces a continuous tone. Repeat the audio case separately with a bursty source using the [custom workload contract](security/performance-live.md#compare-plaintext-and-full-mode). For interaction and resize, use [interactive sessions](security/performance-live.md#interactive-sessions) separately. Loopback cannot establish physical LAN performance, audible quality or display scanout latency.

## Check NVIDIA encoding

With a video-enabled Linux client and an NVIDIA server, use the build and `run_live` function above. Choose a codec supported by the GPU and the server build.

```bash
export WLR_RENDER_DRM_DEVICE=/dev/dri/renderD128
ctest --test-dir bench-secure -V -L nvenc --no-tests=error
for path in upload prime; do
    run_live "nvenc-hevc-$path" --plaintext bench-secure --compositor-renderer gles2 --video-mode force --video-codec h265 --nvenc-path "$path"
done
```

Use the NVIDIA render node on your machine. The direct path builds on 64-bit Linux with EGL, GBM and libdrm development files. It requires FFmpeg CUDA frames, the NVIDIA driver with CUDA/EGL interop and a compatible DMA-BUF format and modifier. The CUDA toolkit is optional. The driver compiles the embedded PTX at runtime.

The color test reads back a test surface to verify channels, chroma, stride and odd edges. Other tests cover resize, dropped references and recovery. Record skips separately. A server log containing `NVENC DRM PRIME first packet` confirms a direct encode. The `drm_prime=yes` configuration line alone only reports readiness.

Use `--nvenc-path prime` to require direct packets in complete measurement intervals and decoded presentations. Check `nvenc_prime_pct` for the fraction of NVENC packets that used direct capture. `nvenc_convert_avg_us` includes fence wait, import, conversion, synchronization and cleanup. Use `--nvenc-path upload` for a matched CPU-upload baseline. Both use software decoding. The more general `--nvenc-video` accepts either NVENC input path. See the [Arch benchmark](../tests/regression/README.md#using-nvidia-encoding) for paired container runs.

## Interpret evidence

- Check `initial_output` and `active_renderer` in each run and the viewer's measured `perf-frame` sizes. The FPS setting is a ceiling. The server's `encoder_policy` records only a selection policy.
- `--require-gpu-encode` requests VAAPI on the server and leaves decoder selection automatic. It requires forced video, matching initial output, an active GLES2 or Vulkan renderer, a decoded presentation and measured DRM PRIME capture, export, eligibility and encode success. Each check applies to the run as a whole. It does not establish which encoded frame reached the display.
- The runner saves the server reports in `intervals.json`. It excludes the first GPU report from totals because it can overlap warmup. At the default 60-second reporting interval, allow at least 130 seconds. Missing complete GPU evidence yields `insufficient` and an unsuccessful exit. Explicit zero activity fails the check. Inspect export errors, import unavailability, backoff and encode failures even on a passing run.
- A passing check establishes use of the path. For coverage, divide total `gpu_eligible` by total `gpu_capture_attempts` when nonzero. Record CPU readbacks separately. The GPU counters exclude frames for which GPU capture was never attempted. Inspect `video-cadence/interval`, `video-stream/interval` and [presentation counters](architecture.md#transport-and-presentation-diagnostics) before making throughput or copy claims. Confirm CPU transfers and GPU utilization with a platform profiler.
- Compare the same cases across revisions with `--baseline`. Keep server and viewer sampling windows distinct. Report input matches and misses, delivery failures, decoder errors, capture overruns, audio underflows and rebases alongside timing distributions. Averages alone cannot establish tail latency. Establish a repeated baseline on the target machine before enforcing performance thresholds.

## Review the targets

Use the following engineering targets when reviewing the evidence. The runner checks path use and functional correctness. It does not enforce these thresholds.

| Observation | Target and evidence |
| --- | --- |
| Input | Mean queue time below 2 ms, queue P99 below 8 ms and dispatch delay P99 below 10 ms. Use `input/interval` for the mean and delivery failures. Input-to-present percentiles measure a different interval. Leave queue and dispatch P99 open without timing samples. |
| Capture and video | Over 99% GPU eligibility on supported paths, worker queue mean below 2 ms and admission over 99%. Check `worker_queue_avg_ms` and `admission_pct` with sample counts. Investigate recurring long callbacks using the server loop and capture reports. |
| Delivery | Zero decode failures, capture overruns and failed input deliveries. Compare client presentation counts and frame intervals against a matched baseline. |
| Audio | Zero rebases and underflows on a steady LAN. Check the audio queue against the negotiated latency budget. A short tone check only establishes delivery and playback progress. |
| Shutdown | Zero definite leaks. Use the [separate diagnostic builds](../BUILDING.md#full-process-memory-diagnostic-smoke-tests) and retain all reports. |
