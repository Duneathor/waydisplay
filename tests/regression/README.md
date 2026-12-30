# Arch regression and performance suite

Run from the repository root on an x86-64 Linux Docker host with BuildKit.

```sh
bash tests/regression/run.sh
```

The base suite measures **six minutes and fifteen seconds of live traffic** across fifteen independent cases.
GPU discovery is on by default. Hardware cases can extend the run.
Allow additional time for the image build, CTest, component benchmarks, startup,
warm-up per case, reconnects and shutdown. Use a shorter run
while changing the harness, or increase the duration for longer samples.

```sh
bash tests/regression/run.sh --seconds 10
JOBS=4 RESULTS_DIR=out/regression/long bash tests/regression/run.sh --seconds 120
```

The argument sets **seconds per case** from 10 to 300. The default is 25.
Results go to a new directory under `out/regression/`. An existing destination
is rejected to keep previous measurements intact. `JOBS` defaults to 4 build
workers. `IMAGE` defaults to `waydisplay-regression:local`.

For a manual GitHub run, put the workflow on the default branch. Under **Actions**
open **Arch regression and performance**, choose **Run workflow**, select the
branch, suite and duration, then download the artifact from the completed run.
The workflow has no automatic triggers. It uploads available diagnostics on
failure and keeps them for 14 days.

## Automatic GPU selection

The launcher checks local `/dev/dri/renderD*` devices after building the image. It probes each real render node separately with the benchmark image, unprivileged user and device group. Each probe has network access disabled. The benchmark container receives only the selected nodes. Use a local Docker daemon so host device paths refer to the same machine.

- **AMD and Intel** use the image's `vainfo` to discover 8-bit VAAPI encode and decode support. The three codec cases select hardware separately for each direction and keep software for unsupported directions. Each supported encoder with a video processing entrypoint also gets a GLES2 direct capture case. AMD-only machines need no NVIDIA tools.
- **NVIDIA** nodes are identified by PCI vendor. The launcher resolves the GPU UUID and tries a one-frame FFmpeg encode for H.264, HEVC and AV1 in the container. Each working codec gets an upload and a direct capture run.
- **Mixed systems** can select one node for each backend. The launcher prefers the most supported VAAPI codec directions, breaking ties by direct capture coverage, and the most working NVIDIA codecs. Equal scores keep the first node in discovery order. Each direct capture case sets the compositor render device separately.
- **No usable GPU** leaves all fifteen base cases enabled with software codecs. Discovery failures are recorded. A failed benchmark on a selected device still fails the suite.

To avoid probing or exposing GPU devices, run `bash tests/regression/run.sh --cpu-only`. Supplying either `--vaapi PATH` or `--nvenc PATH` disables automatic selection. Pass both to test specific devices together. Explicit requests are strict. `--io-uring` remains independent and opt-in.

See `gpu-discovery.log` and `probe-renderD*.log` for decisions and diagnostics. The JSON reports include `gpu_mode`, `gpu_discovery`, `render_node`, `vaapi_paths`, `vaapi_prime_codecs`, selected NVIDIA settings when applicable, and `planned_live_seconds`.

## Using NVIDIA encoding

Use a Linux host with the NVIDIA driver, NVIDIA Container Toolkit configured for Docker and a working NVIDIA DRM render node. Identify the matching PCI device with `nvidia-smi --query-gpu=pci.bus_id,name --format=csv` and `ls -l /dev/dri/by-path`. Substitute that node below.

```sh
bash tests/regression/run.sh --nvenc /dev/dri/renderD128
```

This explicit override adds four measured runs (100 seconds at the default duration). H.264 and HEVC each get a CPU-upload baseline followed by a direct DMA-BUF run. Both use the same GLES2 compositor, software decoder, full security and motion workload. Use `--nvenc-codec h265` to limit the comparison, or repeat the option for any combination of `h264`, `h265` and `av1`. Only request codecs that the GPU and FFmpeg can encode. AV1 encoding requires a capable GPU. Using `--nvenc-codec` alone requires automatic selection to find a device that supports every requested codec.

The launcher passes the selected GPU UUID and render node to Docker with compute, video, graphics and utility driver capabilities. The selected node is also used for the CUDA color test. Its linear GBM fixture may skip on drivers without a mappable test surface. A requested live PRIME run fails if only uploads occur, if conversion failures are measured or if no video reaches the decoder. Startup and occasional pinned-buffer snapshots can use CPU uploads and are counted separately.

Check `summary.json` for `gpu_nvenc_prime_ok`, `gpu_nvenc_upload_ok`, `gpu_nvenc_prime_failed`, `nvenc_prime_pct` and `nvenc_convert_avg_us`. Compare the signed `prime_minus_upload` differences in traffic, frame timing, CPU and memory for passing pairs. The first interval is discarded to exclude warmup. Use the full report for raw interval records and failures.

## Using host io_uring and VA-API

On a trusted Linux Docker host, choose the same render node that works with
`vainfo` on the host. Each option works independently.

```sh
ls -l /dev/dri/renderD*
bash tests/regression/run.sh --io-uring --vaapi /dev/dri/renderD128
```

* `--io-uring` uses host Python 3 to fetch the SHA-256 pinned Moby seccomp
  v0.3.0 profile from GitHub. It adds only `io_uring_setup`, `io_uring_enter`
  and `io_uring_register` to that profile. The generated `seccomp.json` is
  saved in the output. This replaces Docker's selected profile for this
  container. Use it only where local policy permits the Moby baseline and
  native rings. The suite fails if the secure UDP test skips, a native
  transport benchmark skips, an endpoint reports socket fallback or the
  uncapped tile run lacks ring completions on either peer.
* `--vaapi PATH` gives the builder read/write access to one DRM render node
  and adds its numeric group. The image includes Mesa and Intel media drivers.
  The runner saves `vainfo.log` and matches H.264 High, HEVC Main and AV1
  Profile 0 for encode and decode separately. Each advertised direction is
  required to work in that codec's live case. Other directions use software.
  A failed explicit probe or no matching profile fails the run. The base
  cases retain Pixman capture. Additional `vaapi-<codec>-prime` cases require
  measured DRM PRIME export and successful hardware encoding with GLES2.
  See [hardware acceptance](../../docs/hardware-acceptance.md) for details.

Check `summary.json` for `kernel_settings`, `require_io_uring`, `socket_fallbacks`,
`uring_completions`, `render_node` and `vaapi_paths`. The completion counts
include setup and shutdown. A nonzero `io_uring_disabled` sysctl, a parent
seccomp policy, or resource limits can still restrict rings. Rootless Docker
may map the device group differently. Check host device permissions and the
container driver if the host probe succeeds and the container probe fails.
These options are opt-in. The hosted GitHub workflow uses portable defaults.

## What runs

The image builds the checkout with [the Arch PKGBUILD](../../packaging/arch/PKGBUILD)
as an unprivileged builder and installs the resulting Release package. The image
sets `WAYDISPLAY_PACKAGE_REGRESSION=1` and `WAYDISPLAY_PACKAGE_LOG_LEVEL=DEBUG`.
Both build trees include performance targets, lock tracing, io_uring counters and
two-second stats. Normal builds retain the 60-second stats interval. The Debug
tree runs CTest at container startup. The Release tree supplies the benchmarks
and workload. The live runner uses the installed client, server and security tool.

The loopback server binds TCP and UDP 5000. The suite leaves the client
receive port unspecified to exercise automatic selection of a free local
port. The fallback case binds the client on a different loopback address
to simulate a missing UDP path.

The suite checks private sessions and window switching, checks report generation, runs CTest, benchmarks synthetic workloads
and tries native UDP and TCP transport benchmarks. The desktop checks use loopback ports 5500 through 5502. The following cases each start
at 800×600 with a requested 60 FPS. By default they use Xvfb, Mesa software Vulkan, the
Pixman compositor and software codecs.

| Case | Security | Exercise |
| --- | --- | --- |
| private-bus | off | Run two independent servers under a third bus. Check distinct D-Bus IDs, independent shutdown and explicit host reuse. |
| taskbar | off | Drive the SDL viewer over TCP against two Wayland windows and one Xwayland window. Verify shared private bus, actual keyboard targets, minimize and restore, forward and reverse cycling, menu commands and rendered pixels before and after hiding the bar. |
| tiles, tiles-tcp | off | Motion with auto selecting UDP and with forced TCP |
| capped, capped-tcp | off | Same motion with a 512 KiB/s budget verified in the server log |
| input, input-tcp | lite | Reconnect the viewer, inject pointer and keyboard events, resize and correlate presentations |
| full, full-tcp | full | Compare authenticated UDP tiles with tiles on the TLS control channel |
| fallback | full | Bind the client UDP socket to a different loopback address. Require the authenticated UDP path timeout and frames delivered over TCP in auto mode. |
| h264 | full | Force H.264, inject input, resize, check recovery tiles and video resumption |
| h265 | full | Force H.265 and check decoded presentations |
| av1 | full | Force AV1 and check decoded presentations |
| windows-video-h264, windows-video-h265, windows-video-av1 | off | Run the MinGW release client with bundled DLLs under Wine against the Arch server over TCP. Verify negotiation and sustained video presentation. |

The launcher builds the Windows artifacts with `packaging/windows/Dockerfile.mingw`
and copies them into the regression container before startup. Each Windows
case warms up for one second after the first video presentation. The report
records presented FPS, compressed video payload KiB/s, superseded decoded
frames, recovery requests and p50/p95/p99 timings. Decode includes CPU color
conversion. Presentation runs from receipt of a complete video packet through
the SDL surface update, including queuing and decode. It excludes network
travel and physical scanout. The runner also moves the pointer five times
per second and reports input-to-presentation percentiles in `input_p50_ms`,
`input_p95_ms` and `input_p99_ms`. These include network transport. The
viewer and server logs are joined by content epoch, frame ID and input
sequence. Check `inputs_correlated` and `inputs_without_correlation` before
interpreting the percentiles. These are Wine loopback measurements. Use
the same environment and workload for comparisons. Each case retains
`viewer.log` and `server.log`.

The container uses isolated loopback with no external network, published
ports, host display or host credentials. GPU access depends on device selection. The build needs network access.
Secure cases generate temporary local credentials. Run trusted checkouts and
review logs before sharing them. Live audio is disabled. Without a PipeWire
service, the server can log a private sink creation error at startup. Separate
audio tests run in CTest.

A failed test, missing measurements, failed negotiation or unclean exit fails the
suite. Each completed step updates the report so later failures retain earlier
results. By default, native transport benchmarks that return 77 because io_uring is
unavailable are listed as skipped. The live sessions can still use sockets.
Check the CTest skip list for hardware and kernel coverage.

## Reading a result

Start with `summary.json`. Each live case checks the server and viewer selections,
including both viewers in reconnect runs. The `tcp_minus_udp` section gives
signed differences for matched pairs. Loopback TX counts both directions and
all channels, including acknowledgements. The 512 KiB/s case compares equal
configured budgets. Uncapped UDP uses a probe estimate while TCP starts at
1 MiB/s. Check presentation rate together with traffic and input latency.
The fallback case uses a regression-build-only loopback bind and needs no
changes to host firewall rules.

Look at measured seconds, failures and skips before
comparing performance. For each live case, check loopback traffic, the number
of inputs correlated versus offered, input latency, presentation cadence, CPU
and memory. Missing input percentiles mean there were no correlated samples.
Use the same machine and build options for timing comparisons. Performance
values are measurements with tracing overhead. There are no fixed speed gates.

| File | Contents |
| --- | --- |
| `report.json` | Schema version, revision, environment, each command and outcome, CTest cases, benchmark samples, endpoint metrics, options, hashes and log indexes |
| `packages.txt`, `build.log`, `run.log`, `ctest.xml` | Installed package versions, build and run transcripts, JUnit results |
| `<case>/manifest.json`, `<case>/results.csv` | Reproducible live run parameters and measurements |
| `<case>/01-*/intervals.json` | Client time windows and server reports from the live runner |
| `<case>/01-*/<endpoint>.jsonl` | One event per log line with line number, timestamp when available, level, group, parsed fields and measurement flag |
| `<case>/01-*/<endpoint>.intervals.json` | Count and last value for every measured interval field, plus minimum and maximum for numeric values |
| `<case>/01-*/<endpoint>.log` | Original log, including startup, teardown, debug messages and lock traces |

The input case measures `reconnected.log` and keeps the initial `client.log` for
diagnostics. `in_window` uses byte offsets at the measurement boundaries.
An interval emitted in the window can include some warm-up traffic. Look for
lock summaries at shutdown outside the window. To inspect capped tile choices,
open `capped/01-plaintext/server.intervals.json` and find `tile-stream/interval`.
For individual samples and any new fields, filter the matching JSONL by group.

`loopback_tx_kib_per_sec` counts the change in Linux loopback TX bytes once
for both directions, including control traffic and IP headers. The client cap
sets the session budget. Loopback does not simulate a physical MTU, packet loss
or a long RTT. Use [live measurements](../../docs/security/performance-live.md)
and [hardware checks](../../docs/hardware-acceptance.md) for those environments.

## Protocol v6 checks

The normal CTest step includes `waydisplay.wan_300ms_loss_reorder` (deterministic virtual time), compact generation framing and the low-bandwidth audio policy. The `generation` step records bytes and CPU time for raw, direct Zstd and v6 batches.

## Linux compute and network matrix

Use these independent runs for the Linux client and server. This mode builds the Arch package, skips the Windows artifact build and runs the selected matrix. Use the main suite for CTest, hardware discovery and the other live scenarios.

```sh
bash tests/regression/run.sh --linux-matrix
bash tests/regression/run.sh --linux-matrix --source sdl --warmup 2
bash tests/regression/run.sh --wan
WAYDISPLAY_UDP_RX=multi bash tests/regression/run.sh --linux-matrix --io-uring
WAYDISPLAY_UDP_GSO=1 WAYDISPLAY_UDP_GRO=1 bash tests/regression/run.sh --linux-matrix
```

The primary case is 1920×1080 at 60 FPS. Every profile exercises 60, 24 and 120 FPS over UDP and TCP on a private Xvfb display. The test checks the workload output, server resolution, negotiated transport, requested cadence and presented dimensions. It uses full-surface motion, Pixman, software SDL, uncapped link estimation, plaintext and no video or audio. A seeded schedule issues eight pointer moves per second at randomized offsets. Use `--seed N` to repeat the timing pattern. The matrix accepts `--seconds 6` through `--seconds 300` per case and defaults to 25.

The matrix draws the SDL workload directly into three reusable Wayland shared-memory buffers. This avoids an extra OpenGL blit through a software GPU on headless systems. Each buffer is reused only after the compositor releases it. The workload still redraws the entire scene and handles input. Building this mode requires the Wayland client development files. The matrix warms up for seven seconds before measuring sustained throughput. To compare the original SDL window path with the shared-memory path, run these commands in the regression environment on separate runs of the same display.

```sh
build=/work/packaging/arch/src/build-release
for source in sdl shm; do
    python3 tests/regression/tile_latency.py linux tcp 0 "$build/waydisplay_perf_live_workload" \
        "/results/tcp-$source" 25 --compute --fps 60 --source "$source" --warmup 7 --seed 108060
done
```

The local matrix measures twelve sessions, first idle and then with competing CPU workers. Both profiles share the same set of up to four allowed CPUs. The load phase adds one busy worker per two CPUs, with a minimum of one. A separate memory benchmark writes `memory.csv`.

The WAN matrix runs six sessions in a new Docker network namespace with only loopback. Only this mode requests NET_ADMIN for network setup. The suite runs as the unprivileged builder. The host needs the `sch_netem` kernel module or built-in support. Each direction adds 150 ms of delay with 2 ms jitter, 1% loss and 2% reordering with 25% correlation. The runner verifies the qdisc and median TCP handshake time before testing. It saves qdisc counters after the run. An unavailable qdisc fails the run. Keep UDP offloads off for this test so a simulated loss corresponds to an individual datagram.

`report.json` includes remote presentation rate, frame interval p99, input percentiles, correlation counts, per-process CPU use, socket drops and total loopback TX KiB/s. CPU use counts one fully occupied CPU as 100% and excludes the separately launched workload. Throughput includes both directions and protocol overhead. Each case saves its timing distributions in nanoseconds in `samples.json`. Compare the following rates over the same measurement window.

| Metric | Event counted |
| --- | --- |
| `source_fps` | The workload submitted a new image. |
| `capture_fps` | The server processed a captured frame. |
| `drained_capture_fps` | A changed capture finished its send pass with the fresh tile queue empty. Data may still be in flight. |
| `remote_present_fps` | SDL presented a remote update, which may cover only part of an image. |

Capture stages record render and dispatch, readback, difference detection and snapshot preparation, then encoding and enqueue time. Each stage includes scheduling delays. A drained capture does not guarantee delivery or atomic presentation. Input percentiles use correlated samples only. A passing run establishes usable traffic and matching settings. Compare achieved FPS with the target, inspect the sample counts and repeat runs before treating tail differences as significant. The [Linux performance guide](../../docs/linux-performance.md) describes the optional backends and hardware checks.
