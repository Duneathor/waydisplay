# Install from source

Start in the WayDisplay folder in a terminal. Run the build as your normal user.

## Choose your platform

| Platform | Instructions |
| --- | --- |
| Arch Linux | [Install the local Arch package](README.md#install). This includes secure mode. |
| Ubuntu 24.04 or 26.04 | [Build and install a Debian package](packaging/ubuntu/README.md). These recipes build plaintext mode. |
| RHEL 9.9 x86-64 | [Build and install the client RPM](packaging/rhel/README.md). That recipe builds a plaintext client. |
| Other Linux distributions | Use the manual build below. |

## Manual build with secure mode

Use little-endian Linux. The network endpoints prefer io_uring and automatically use nonblocking sockets when ring setup or the required opcode probe fails. Install GCC and G++ with C++20 support, CMake 3.20 or newer, Make, pkg-config, and the development packages for liburing, Zstandard, SDL3, Wayland, Wayland protocols, wlroots 0.20, libxkbcommon, Pixman, libdrm, and OpenSSL 3.5 or newer. Package names vary by distribution. Install Konsole on the server or choose a different installed app with `--launch-command`.

FFmpeg provides encoded video. Opus and PipeWire enable audio. Xwayland enables X11 apps on the server. Check CMake’s output to see which features it found.

```sh
cmake --preset release -DWAYDISPLAY_ENABLE_SECURITY=ON -DWAYDISPLAY_REQUIRE_RUNTIME_TARGETS=ON
cmake --build --preset release --target waydisplay_server_wlroots waydisplay_client_sdl waydisplay_security_tool
```

The commands are in `build-release/`. Use `./build-release/waydisplay-server`, `./build-release/waydisplay-client`, and `./build-release/waydisplay-security` in the [connection instructions](README.md#connect-securely). To install them system-wide, run `sudo cmake --install build-release`.

## Developer builds and tests

Use `cmake --list-presets` to see available build presets. Use `release` for optimized portable binaries, `debug` for debugging, and `native` for a build tuned to the build machine. The `profile` and `native` presets share `build-native` for GCC profile-guided optimization.

```sh
cmake --preset tests-full -DWAYDISPLAY_ENABLE_SECURITY=ON
cmake --build --preset tests-full
ctest --preset tests-full
```

Use `tests-core` for dependency-light tests, `tests-codecs` for codec tests, or `tests-wlroots` for compositor tests. A skipped test records an unavailable dependency or runtime capability. Build with `-DWAYDISPLAY_LOG_LEVEL=STATS` and start each program with `-v` to collect periodic counters.

See [Testing](docs/testing.md) for focused checks and [Benchmarks](docs/security/performance-live.md) for the live performance runner.

### Software codec memory diagnostics

The encoder and roundtrip CTests have independent `.h264`, `.hevc` and `.av1`
registrations. Unsupported codecs return CTest skip code 77; the Rocky installed
package checks require all three. Software capability queries do not probe VAAPI;
`waydisplay.video_decoder_discovery` and the existing VAAPI tests cover hardware.

Run Memcheck against an existing non-sanitized test build (all six cases, no
suppressions, reduced VEX translation blocks):

```sh
bash tools/run-codec-memcheck.sh build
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
compositor backend, and free loopback ports 5000/6000. On Arch:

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

Use a fresh output directory for each run. The default profile is plaintext
on loopback only. To also exercise authenticated TLS/UDP sessions, provision the
local identity and trust using the README secure setup instructions, then set
`WAYDISPLAY_DIAGNOSTIC_PROFILES="plaintext required"`; the required sessions
need a controlling terminal for password entry. Override the ports using
`WAYDISPLAY_DIAGNOSTIC_TCP_PORT` and `WAYDISPLAY_DIAGNOSTIC_UDP_PORT` (provision
trust for the selected TCP port). The motion workload has no audio or input
injection; this is a memory diagnostic smoke matrix, not a latency benchmark or
complete hardware/audio/input integration test. GPU drivers and third-party
libraries are not instrumented by the WayDisplay sanitizer build; Memcheck
still observes their CPU memory accesses. Do not use these timings as release
performance measurements.
