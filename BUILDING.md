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

Use little-endian Linux with a kernel that lets your account use io_uring. Install GCC and G++ with C++20 support, CMake 3.20 or newer, Make, pkg-config, and the development packages for liburing, Zstandard, SDL3, Wayland, Wayland protocols, wlroots 0.20, libxkbcommon, Pixman, libdrm, and OpenSSL 3.5 or newer. Package names vary by distribution. Install Konsole on the server or choose a different installed app with `--launch-command`.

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
