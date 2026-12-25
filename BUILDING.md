# Install from source

Start in the WayDisplay folder in a terminal. Run the build as your normal user.

## Choose your platform

| Platform | Instructions |
| --- | --- |
| Arch Linux | [Install the local Arch package](README.md#install). This includes secure mode. |
| Windows x64 | [Build the software-only client with Docker](packaging/windows/README.md). |
| Ubuntu 24.04 or 26.04 | [Build and install a Debian package](packaging/ubuntu/README.md). Both recipes include the security backend by default. Select full security at runtime for encryption. |
| Rocky Linux 9.9 x86-64 | [Build and install the client and server RPM](packaging/rocky/README.md). |
| RHEL 9.9 x86-64 | [Build and install the client and server RPM](packaging/rhel/README.md). |
| Other Linux distributions | Use the manual build below. |

## Manual build with secure mode

Use little-endian Linux. The network endpoints prefer io_uring and automatically use nonblocking sockets when ring setup or the required opcode probe fails. Install GCC and G++ with C++20 support, CMake 3.20 or newer, Make, pkg-config, and the development packages for liburing, Zstandard, SDL3, Wayland, Wayland protocols, wlroots 0.20, libxkbcommon, Pixman, libdrm, Pango with Cairo (`pangocairo`), and OpenSSL 3.5 or newer. Package names vary by distribution. Install `dbus-daemon` and a sans-serif font such as DejaVu Sans for the server. Install Konsole on the server or choose a different installed app with `--launch-command`.

FFmpeg provides encoded video. Opus and PipeWire enable audio. Xwayland enables X11 apps on the server. Check CMake’s output to see which features it found.

```sh
cmake --preset release -DWAYDISPLAY_ENABLE_SECURITY=ON -DWAYDISPLAY_REQUIRE_RUNTIME_TARGETS=ON
cmake --build --preset release --target waydisplay_server_wlroots waydisplay_client_sdl waydisplay_security_tool
```

The commands are in `build-release/`. Use `./build-release/waydisplay-server`, `./build-release/waydisplay-client`, and `./build-release/waydisplay-security` in the [connection instructions](README.md#connect-securely). To install them system-wide, run `sudo cmake --install build-release`.

### Linux server framebuffer memory

The live framebuffer, readback scratch space, shadow image and software video snapshots use private anonymous mappings. The server requests exclusion from core dumps with `MADV_DONTDUMP`. If mapping fails, it falls back to zeroed heap storage without page advice. Other copies of desktop data may still appear in dumps.

By default the server requests transparent huge pages for each buffer of at least 4 MiB. It aligns these mappings to 2 MiB and lets the kernel choose backing pages. No reserved huge pages or elevated privileges are required. To adjust the policy, pass these options to CMake when configuring the server.

| CMake option | Default | Effect |
| --- | --- | --- |
| `WAYDISPLAY_SERVER_THP_MIN_MIB` | `4` | Minimum size per allocation for `MADV_HUGEPAGE`, in MiB. Set to `0` to disable this request. |
| `WAYDISPLAY_SERVER_PREFAULT` | `OFF` | Request `MADV_POPULATE_WRITE` at startup and resize for the live, readback and shadow buffers when supported. |

Prefaulting can reduce first-write faults and increases startup and resize work. At 3840×2160 those three buffers total about 95 MiB. During resize, both the previous and replacement sets may be resident. Leave prefaulting off for sparse workloads or memory-constrained hosts. Unsupported advice is nonfatal. These options do not change GPU mappings or the client.

## Client icon

The [WayDisplay SVG](src/client/icons/waydisplay.svg) is the source artwork.
After editing it, run `bash src/client/icons/generate.sh` with Inkscape and
ImageMagick 7 and commit the updated ICO and BMP alongside the SVG. Regular
builds use the checked-in files. The Windows executable contains the launcher
and viewer icons. The Linux client embeds a bitmap and installs a scalable
icon and desktop ID. The desktop entry stays hidden because the Linux client
requires a server address on the command line.

## Developer builds and tests

Use `cmake --list-presets` to see available build presets. Use `release` for optimized portable binaries, `debug` for debugging, and `native` for a build tuned to the build machine. The `profile` and `native` presets share `build-native` for GCC profile-guided optimization.

```sh
cmake --preset tests-full -DWAYDISPLAY_ENABLE_SECURITY=ON
cmake --build --preset tests-full
ctest --preset tests-full
```

Use `tests-core` for dependency-light tests, `tests-codecs` for codec tests, or `tests-wlroots` for compositor tests. A skipped test records an unavailable dependency or runtime capability. Build with `-DWAYDISPLAY_LOG_LEVEL=STATS` and start each program with `-v` to collect periodic counters.

See [Testing](docs/testing.md) for focused checks and [Benchmarks](docs/security/performance-live.md) for the live performance runner.

### Linux lock and frame timing

Lock tracing is off by default. To profile a short session, use a separate build directory and the unstripped binaries.

```sh
cmake --preset tests-full -B build-trace -DCMAKE_BUILD_TYPE=Release \
  -DWAYDISPLAY_ENABLE_LOCK_TRACING=ON -DWAYDISPLAY_RUN_TESTS_ON_BUILD=OFF
cmake --build build-trace --parallel
ctest --test-dir build-trace -R waydisplay.lock_trace --output-on-failure
```

Use the same security and codec options as your usual build. Run the server and client with their usual arguments and redirect each program's standard error to a separate file. Set `WAYDISPLAY_PERF_TRACE=1` on the client to include individual remote presentation timestamps. Close the client and stop the server normally so threads can write their summaries.

Each `wd-trace` line reports one thread and one lock or operation. Sort by `total_ns` to find cumulative costs and by `max_ns` to investigate occasional stalls. For the largest wait or hold, pass the reported `site` value to `addr2line -f -C -i -e build-trace/waydisplay-server` or use the matching client binary. Optimized C++ sites can resolve to an inline header.

* `wait` counts successful explicit mutex acquisitions. `try_busy` counts failed trylocks that returned busy. Scheduling delay contributes to elapsed time. A slow lock call alone does not prove contention.
* `hold` measures the interval from acquisition to unlock. Wrapped condition waits split this interval and exclude sleep and implicit reacquisition. The hold site identifies the lock or condition wait that began that interval.
* `span` covers timer lateness, time from batch publication to a worker's first claim, encoding, waiting for completions, SDL tile texture uploads, presentation and gaps between presents. Idle time can contribute to gaps. `timer_lateness` measures delay past the requested compositor timer deadline, including zero for early callbacks.
* `slow_10us` counts durations of at least 10 µs. Percentiles are upper bounds from power-of-two nanosecond buckets capped at the observed maximum. `peak_end_ns` and `max_ns` give the end and length of the longest sample. Compare these against frame timestamps on the same host and monotonic clock. Durations on different threads can overlap.

The diagnostic uses thread-local counters and GNU linker wrapping of calls from the executable. It covers selected WayDisplay locks. Shared-library internals and driver locks are outside its scope. Tracing adds overhead, so disable it for throughput comparisons.

For the tile encoder, compare the sum of `encode_pool` wait times across threads with the number of `encode_job` samples. Workers claim jobs and publish results atomically within a batch. The pool mutex still protects batch handoff, worker sleep and shutdown. A consumer that finds no results arms a single wakeup and waits on a semaphore. The `completion_wait` span includes that sleep and time waiting for actual encoding. Check both metrics alongside frame cadence in an untraced build.

The server's `completion_q_avg` and `completion_q_peak` count jobs on the shared list before the consumer detaches them. The consumer preserves publication order in a private FIFO and takes up to four jobs per network-lock interval. Run `ctest --test-dir build-trace -R 'waydisplay[.]encode_(dispatch|completion_queue)' --output-on-failure` to exercise ordering and batch reuse.

### Software codec memory diagnostics

The encoder and roundtrip CTests have independent `.h264`, `.hevc` and `.av1`
registrations. Unsupported codecs return CTest skip code 77; the Rocky installed
package checks require all three. Software capability queries do not probe VAAPI;
`waydisplay.video_decoder_discovery` and the existing VAAPI tests cover hardware.

Run Memcheck against an existing non-sanitized test build (all six cases, no
suppressions, reduced VEX translation blocks):

```sh
bash tools/run-codec-memcheck.sh build-tests-full
```

For an independent GCC ASan/UBSan build, use the Debug profile with
`-DWAYDISPLAY_ENABLE_SANITIZERS=ON -DWAYDISPLAY_RUN_TESTS_ON_BUILD=OFF`, build
the test targets, then run:

```sh
ASAN_OPTIONS=detect_leaks=1:halt_on_error=1 \
UBSAN_OPTIONS=print_stacktrace=1:halt_on_error=1 \
ctest --test-dir build-sanitizers --output-on-failure --no-tests=error \
  -R '^waydisplay[.]video_(encoder[.]|codec_roundtrip[.]|decoder$|resize_roundtrip$)'
```

For Arch packaging, set `WAYDISPLAY_CODEC_SANITIZERS=1` to build and execute a
separate instrumented test tree during `check()`. Set `WAYDISPLAY_CODEC_MEMCHECK=1`
to run Memcheck even when native CTest succeeds. Neither option instruments
the installed release binaries. Memcheck is also run automatically on native
CTest failure; neither native failures nor requested diagnostic failures are ignored.

Buffer audit: encoder XRGB input now stages into an aligned, edge-extended
buffer with initialized trailing padding, because borrowed caller storage has
no SIMD padding guarantee. The decoder keeps the direct YUV420P/NV12 visible
plane copy, and uses an aligned, reusable AVFrame for swscale conversion before
copying the visible planes into packed IYUV storage. Encoder packet ownership
remains AVPacket-clone based; decoder packet borrowing retains the wd_buffer
and checks zero padding, otherwise av_new_packet supplies padded owned storage.
These changes address buffer contracts, not a proven root cause of the Rocky
heap corruption. Memcheck remains necessary for uninstrumented third-party
codec libraries; ASan/UBSan instrument project code only.

## Full-process memory diagnostic smoke tests

Run from a graphical Linux desktop with a working SDL Vulkan renderer,
compositor backend and TCP and UDP port 5000 available for the loopback
server. The viewer picks a free receive port when local UDP 5000 is busy.
On Arch:

```sh
cd packaging/arch
WAYDISPLAY_RUNTIME_DIAGNOSTICS=1 makepkg -sif
```

This opt-in check retains the normal CTest suite, builds a separate Debug
ASan/UBSan tree including the actual server and client, runs the full configured
sanitized CTest suite, then runs the live endpoint matrix. The installed
release tree is unchanged. The normal Debug endpoints run under Valgrind;
the sanitized endpoints run natively (never under Valgrind). A normal Debug
SDL motion workload is launched by the compositor in both cases.

Each tool runs tiles, H.264, HEVC and AV1 in separate sessions. Video sessions
explicitly select software encoding/decoding and require a decoded video frame
presentation during measurement. All sessions require remote presentation and
successful endpoint shutdown. Diagnostics fail the check on tool errors,
missing Memcheck summaries, or abnormal exits; no suppressions are installed.
The matrix continues through failures, retaining endpoint logs, Memcheck logs,
manifest and results CSV under the printed runtime-diagnostics directory.

Repeat the live matrix without rebuilding, from the repository root:

```sh
bash tools/run-runtime-diagnostics.sh packaging/arch/src/build-tests \
  packaging/arch/src/build-sanitizers results/runtime-diagnostics
```

Use a fresh output directory for each run. The default is plaintext loopback.
For all three profiles, build `waydisplay_security_tool` in both trees and set
`WAYDISPLAY_DIAGNOSTIC_PROFILES="plaintext lite full"`. The script provisions
temporary credentials for lite and full and pins the full-mode server without
prompting or changing your normal configuration.
Use `WAYDISPLAY_DIAGNOSTIC_TCP_PORT` and `WAYDISPLAY_DIAGNOSTIC_UDP_PORT`
to change the server port and pin the viewer's UDP port, respectively.
Choose different numbers for a loopback run with an explicit viewer port.
Set `WAYDISPLAY_DIAGNOSTIC_RENDERER=pixman` for a
software compositor.

The default motion test disables audio and does not drive input. Set
`WAYDISPLAY_DIAGNOSTIC_INTERACTIVE=1` for audio, reconnect, keyboard, pointer
and resize checks. Use a dedicated X11 display, xdotool and a working PipeWire
session as described in [Interactive sessions](docs/security/performance-live.md#interactive-sessions).
The driver changes focus and sends real input.

The sanitizer build instruments project code. Memcheck also observes CPU
memory accesses in drivers and codec libraries. Keep diagnostic results
separate from native performance measurements.

## GitHub Releases

[Build, test and publish Ubuntu, Windows and EL9 packages](docs/releases.md).
