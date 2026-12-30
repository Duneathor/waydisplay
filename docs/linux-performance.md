# Linux performance and diagnostics

The primary compute target is 1920×1080 at 60 FPS. The Linux matrix also requests 24 and 120 FPS to expose pacing errors and saturation. These are benchmark settings. They leave session defaults and the wire protocol unchanged.

## Frame scheduling

The server uses an absolute monotonic timer for frame service and the next capture opportunity. It keeps the earlier deadline when input wakes the compositor. If timerfd setup fails, the Wayland event loop supplies a millisecond timer. A tracked surface commit wakes the compositor to check wlroots damage after the commit listeners run. A worker completion can start the next eligible capture immediately. The SDL viewer preserves the original cadence across wake delays of up to half a frame. A longer delay starts a fresh interval.

A newly injected input can advance a dirty tile capture by half a frame interval when the fresh tile bucket has room and the TCP queue has no known backlog. The next slot stays on the original schedule. The usual byte budget, tile admission and repair checks still apply. The SDL viewer can also advance an input-correlated presentation by half an interval. Repairs keep their own priority deadline.

With the software renderer explicitly selected on X11, the viewer uses the native window framebuffer and its own session clock. This avoids a second simulated refresh delay. Set `SDL_RENDER_VSYNC=1` to request the SDL wait, or `SDL_FRAMEBUFFER_ACCELERATION=1` to restore the accelerated framebuffer. The `--no-vsync` option still takes precedence. Hardware renderers and Wayland retain their existing refresh settings.

UDP completions release packet storage and retire input markers. A busy service pass drains up to eight groups of 32 completions. It checks a 250 µs budget between groups and stops if the queue stops shrinking. Control, selection and video senders are serviced first.

## CPU placement and memory

At startup, each process counts distinct physical cores in its allowed CPU mask. It limits encoder workers using the visible cgroup v2 CPU quota, reserves one core when possible and starts between one and four workers. Missing topology information makes each visible logical CPU eligible.

Set `WAYDISPLAY_CPU_PLACEMENT=1` to test explicit placement on systems with at least three visible cores. Frame processing and maintenance use the first core, network handling uses the second and encoder workers use the remaining cores. The compositor and SDL main threads retain their inherited masks so child processes keep the original CPU set. Apply a cpuset or `taskset` before starting the endpoints to limit that set. This option leaves scheduling policy and host CPU isolation unchanged.

For complete Pixman snapshots the server rotates its live and comparison buffers. The old live image supplies the comparison pixels until the next full copy. A transition to in-place readback rebuilds the comparison image. The compositor caches up to three read-only mappings of its own swapchain, keyed by backing file identity and span. It drops them on resolution change or teardown.

When every base tile changes, the server registers each aligned top-level region once. A large fresh queue with room for at least one target datagram per job can use up to 24 jobs per encoder worker. Repairs and tight budgets retain the smaller four-job limit per worker. The sender still checks actual bytes and freshness before each transmission.

Server framebuffers and scratch buffers use private mappings. The default requests transparent huge pages above the configured threshold. Heap fallback receives no page advice. The optional `WAYDISPLAY_MEMORY` settings apply at allocation time.

| Setting | Request |
| --- | --- |
| `default` | Use the build settings for page size and writable prefaulting |
| `base` | Request base pages with `MADV_NOHUGEPAGE` |
| `huge` | Also request huge pages below the threshold when huge page advice is enabled |
| `prefault` | Request `MADV_POPULATE_WRITE` where available |

Build with `WAYDISPLAY_BUILD_PERFORMANCE=ON` and run `waydisplay_perf_memory` for five trials at each of three resolutions. Compare allocation plus first write separately from steady copy time. The advice flags describe successful calls on the live buffer. Check `AnonHugePages` in the process memory map for actual promotion.

## Network controls

The server estimates TCP throughput from client delivery reports. A depleted fresh-tile budget can double the estimate when the viewer confirms delivery of at least 60% of the current link estimate and the send queue stayed below its limit. Without that demand, growth is limited to 12.5% per sample. Startup allows two controller ticks for feedback and an increase allows one more tick for feedback at the new rate. Queue pressure and the configured link cap remain effective during this period.

The TCP tile path combines application backlog with unsent socket bytes sampled through `SIOCOUTQNSD` at most once every 2 ms. The viewer delivery estimate sets a bounded queue budget of about 100 ms. Once per second the server requests half this budget through `TCP_NOTSENT_LOWAT` and samples RTT and retransmissions with `TCP_INFO`. Bytes already sent and awaiting acknowledgements stay outside this unsent budget. Look for `tcp-queue` in statistics logs.

The standard io_uring UDP paths consume completions in batches. The socket receiver uses up to 16 reusable datagram slots per `recvmmsg` call. An unavailable syscall falls back to `recvmsg`. Source validation, packet boundaries and normal transport checks apply after splitting any aggregates. The Linux socket overflow counter is cumulative and can already include bandwidth probe traffic when tile presentation begins.

The following experiments are opt-in. Run them separately before combining them.

| Environment variable | Endpoint and behavior |
| --- | --- |
| `WAYDISPLAY_UDP_RX=batch` | Client uses batched socket receives even when io_uring is available |
| `WAYDISPLAY_UDP_RX=multi` | Client requests multishot recvmsg, provided buffers, a registered socket when available, single issuer and cooperative task running |
| `WAYDISPLAY_UDP_RX=defer` | Client requests deferred task running and explicitly enters the ring on the reader thread |
| `WAYDISPLAY_UDP_GSO=1` | Server tries UDP_SEGMENT for consecutive equal-length datagrams to one destination, with sendmmsg fallback |
| `WAYDISPLAY_UDP_GRO=1` | Client requests UDP_GRO on the socket receive path. This takes precedence over multishot when enabled |
| `WAYDISPLAY_VIDEO_SEND_ZC=1` | Server probes SEND_ZC for owned plaintext video payloads of at least 16 KiB. The message retains the buffer through the final notification |

Multishot and SEND_ZC require liburing 2.6 or newer at build time and kernel support at runtime. Ordinary io_uring and socket paths remain available on older installations. Configure with `-DWAYDISPLAY_ENABLE_MODERN_URING=OFF` to test the baseline build. Check verbose logs for actual activation and fallback. SEND_ZC can hold the video queue head until acknowledgement and the kernel may copy the payload. Test this mode on the target network. TLS, tile messages and small messages use their existing send paths.

## DMA-BUF

The compositor worker caches up to three linear DMA-BUF mappings with retained file descriptors. It waits for the acquire fence and brackets each CPU read with DMA-BUF synchronization. Sparse updates publish only validated damage regions after a successful read. Geometry changes and failed access invalidate cached mappings. Unsupported formats and modifiers use existing readback paths.

On a Linux client built with VAAPI, EGL, GLES2 and libdrm, try the following with a compatible server and GPU.

```sh
WAYDISPLAY_DMABUF=1 waydisplay-client HOST -v --video-decoder vaapi --video-mode force
```

This selects the SDL GLES2 renderer for an EGL external texture probe. The viewer accepts NV12 exports with two planes, retains the decoder surface until drawing completes and downloads the frame if import fails. Explicit SDL software rendering disables the experiment. Check the server's `client-gpu-present/interval` counts for presented frames, failures and fallbacks. A successful decoder probe alone cannot establish that the GPU presented a frame. Test resize, codec switches and reconnects as described in [hardware acceptance](hardware-acceptance.md).

## Optional host tracing

On an Arch host with bpftrace and access to the scheduler, TCP and UDP tracepoints, run the following while the benchmark is active. Supply the server TCP port as the final argument.

```sh
sudo timeout -s INT 60s bpftrace tools/performance/linux_trace.bt 5000
```

The trace collects wake-to-run latency histograms by thread name, dispatch counts by CPU, migrations, TCP retransmissions on the selected port and host-wide UDP receive queue errors. It reads no payloads. Thread names and ports can match multiple sessions. Use one session on a quiet host and keep traced results separate from timing baselines. The regression container needs no BPF privileges.

See the [Arch suite](../tests/regression/README.md#linux-compute-and-network-matrix) for paired commands and report interpretation.
