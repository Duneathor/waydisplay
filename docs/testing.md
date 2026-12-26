# Testing WayDisplay

Follow the [build instructions](../BUILDING.md) to enable the tests you need. Run the commands in this guide from the repository root.

## Live checks

1. For the Linux viewer use a working Wayland or X11 desktop. Start both peers in the security mode you intend to use.
2. With `--video-mode off`, check that the remote image appears and changes, keyboard and mouse input work, and text copies in both directions. Resize the window and check that the remote image recovers.
3. For full mode, verify a valid login and use a disposable profile to check rejection of a missing pin and an incorrect password. Reconnect after stopping and restarting the server.
4. For video, allow continuous motion and use `--video-mode force` with `--video-codec h264`, `h265`, or `av1`. Run both programs with `-v` and verify that the logs show the expected encoder, decoder and stream mode. For audio, play a sound inside the remote session and listen for gaps.

### Verify network setup

On two hosts use the default ports with verbose logging. Confirm `tcp=` and `udp_sender=` both show port 5000 on the server, the viewer binds UDP 5000 and auto selects UDP. On one Linux host expect a free viewer port if the server already owns UDP 5000. Try the [independent port overrides](command-line.md#addresses-and-ports) and check the actual endpoints in the logs.

On a TCP-only path confirm that auto displays changing pixels over TCP, TCP only skips UDP probes and UDP only fails to connect. Repeat with full security and verify the fingerprint and password are still required. In the [Windows viewer](../packaging/windows/README.md), use **Tile transport** and **Write log** to check the same choices. Windows supports tiles and CPU video decoding. Test **Force video** with each codec, then resize and check the log for resumed presentations. For Windows, verify playback with **Audio** set to **On**, then disable it with **None**. Test a low link cap in **Auto**. Enable clipboard sync on a test desktop, copy Unicode text and a PNG in both directions and check that Ctrl+V pastes once. Reconnect with sync disabled and confirm that the local clipboard stays unchanged.

Save a named Windows connection with a nondefault FPS and link cap. Reload it after restarting the viewer and verify that the password is blank. Delete the profile and check that it disappears. Use **Ctrl+Alt+right-click → Launch application** to start a second remote window, then repeat with an empty command to start the default application.

### Check audio on a limited link

Use a Linux server and viewer with working Opus, PipeWire capture and SDL playback. Connect with `-v --tile-transport tcp --link 512` to set a repeatable upper bound of 512 KiB/s. Reconnect for each case.

| Viewer option | Expected result |
| --- | --- |
| `--audio auto` or omitted | Both peers report that audio was disabled below 1 MB/s. The viewer suggests `--audio on`. |
| `--audio on` | The viewer reports `audio stream negotiation: enabled` and selects Opus. |
| `--audio none` | The viewer reports `audio playback: requested=no` and opens no audio channel. |

Hold **Ctrl+Alt** and right-click the viewer, then choose **Toggle stats**. Check that the overlay starts hidden and that toggling it leaves the connection active. This check requires `WAYDISPLAY_STATS_OVERLAY=ON`.

### Check the clipboard

Copy text and a PNG image between Linux applications in each direction. Confirm that the primary selection still transfers text. The [Arch regression suite](../tests/regression/README.md) exercises PNG clipboard transfers, composed text, statistics and window switching in a virtual desktop.

### Verify Windows resizing

Start the server with `-v --display-size 800x600`. In the Windows viewer, enable **Write log** and connect with **Auto (prefer UDP)** on a working UDP path. Drag the window through several sizes, pause, then shrink it and maximize it. For each settled size, check that `Requested display` and `Applied server display` in `waydisplay-client.log` match the server's `client resized display to` entry. Confirm that new pixels arrive and clicks still land at the pointer. Minimize and restore the viewer and check that no zero-sized request was sent. Repeat with **TCP only**.

## Automated checks

For a packaged end-to-end run, use the [Arch Docker regression suite](../tests/regression/README.md). It measures 375 seconds of base traffic including Windows software video under Wine, discovers VAAPI and NVIDIA render nodes for additional hardware cases, and runs CTest and component benchmarks. Use `--cpu-only` to disable GPU discovery.

The [test directory guide](../tests/README.md) lists the feature groups and shows how to select them by CTest label. Use `ctest --test-dir build-tests-full -V -R '^waydisplay\.udp_receive$'` to check which UDP receive backend ran on this host.

```sh
ctest --test-dir build-tests-full --output-on-failure -R 'async_udp|udp_receive|async_sender_shutdown'
ctest --test-dir build-tests-full --output-on-failure -L security
ctest --test-dir build-tests-full --output-on-failure -R 'video_(encoder|decoder|resize_roundtrip|codec_roundtrip)|xwayland'
```

Run `ctest --test-dir build-tests-asan-ubsan -R server_startup_shutdown --output-on-failure` with the wlroots server, PipeWire, Opus and error logging enabled. The test selects a missing PipeWire remote and unsets the Wayland runtime directory in the child. It expects an initialization error before listener startup and rejects sanitizer diagnostics even if the exit code matches. Use the normal PipeWire client configuration and SPA plugins to exercise D-Bus plugin teardown. Missing plugins can cause capture to fail earlier. Check a successful audio session separately with the [live runner](security/performance-live.md).

When the D-Bus development files and `dbus-run-session` are available, run `ctest --test-dir build-tests-asan-ubsan -R audio_dbus_shutdown --output-on-failure`. This test holds a connection to a private bus across a failed PipeWire capture and checks that the connection remains usable after audio shutdown.

The UDP ownership test first uses the available sender backend. It then forces syscall fallback in the test executable and injects one send error at a time. Loopback receives verify retry order, packet boundaries and absence of duplicates. The queue test blocks automatic reaping at capacity, frees one slot and aborts the remaining sends. These checks cover fallback behavior even on io_uring hosts. Native ring performance and physical network congestion require separate measurements.

The security suite covers local provisioning, TLS and pin checks, authentication, channel binding, replay and key rotation, and simulated loss. Real desktop and NIC tests are separate. Use the `tests-asan-ubsan`, `tests-tsan`, and `tests-coverage` presets for sanitizer and coverage builds.

## Coverage-guided fuzzing

Use a separate build directory with Clang and libFuzzer installed. The fuzz build instruments the implementation and the harnesses with AddressSanitizer and UndefinedBehaviorSanitizer. The regular build profiles use GCC.

```sh
cmake -S . -B build-fuzz -DCMAKE_C_COMPILER=clang -DCMAKE_CXX_COMPILER=clang++ \
  -DWAYDISPLAY_BUILD_FUZZERS=ON -DWAYDISPLAY_BUILD_TESTS=OFF \
  -DWAYDISPLAY_BUILD_CLIENT_SDL=OFF -DWAYDISPLAY_BUILD_WLROOTS_SERVER=OFF -DWAYDISPLAY_ENABLE_AUDIO=OFF
cmake --build build-fuzz --target waydisplay_fuzz_tile_protocol waydisplay_fuzz_tile_reassembly
build-fuzz/waydisplay_fuzz_tile_protocol -runs=10000
build-fuzz/waydisplay_fuzz_tile_reassembly -runs=10000
```

To include the security parsers, install OpenSSL 3.5 or newer and run the following commands.

```sh
cmake -S . -B build-fuzz -DCMAKE_C_COMPILER=clang -DCMAKE_CXX_COMPILER=clang++ \
  -DWAYDISPLAY_ENABLE_SECURITY=ON -DWAYDISPLAY_BUILD_FUZZERS=ON
cmake --build build-fuzz --target waydisplay_fuzz_security_replay waydisplay_fuzz_security_udp
python3 tests/security/seed_fuzz_corpus.py build-fuzz/corpus
build-fuzz/waydisplay_fuzz_security_replay build-fuzz/corpus/replay -runs=10000
build-fuzz/waydisplay_fuzz_security_udp build-fuzz/corpus/udp -runs=10000
```

Pass a saved crash file as the sole argument to the corresponding fuzz executable to reproduce a failure. [Decoder fixture inputs](../tests/fixtures/README.md)

## Graphics troubleshooting

- **Rendering fails on a server without a GPU**. Start the server with `--compositor-renderer pixman`. This also selects software encoding when the encoder is set to auto.
- **NVENC probes pass but GBM cannot allocate the first output buffer**. With `--compositor-renderer auto -v`, look for `retrying with pixman`, then `server ready` with `renderer=pixman`. To test NVIDIA uploads independently, use `--compositor-renderer pixman --video-encoder nvenc-upload` and a video-capable client with `--video-mode force --video-codec h264`. Check the negotiated codec and decoded frames. A session with `video_stream=no` uses tiles and does not exercise NVENC.
- **Video is blank, soft, or uneven**. Start with tiles, then compare the same content, resolution and scale with video forced. Use `--video-decoder software` to narrow down a hardware decoding issue. A build with STATS logging reports capture, decode, and present rates separately when run with `-v`.
- **An X11 app has a menu or focus problem**. Build the popup fixture below, then run it in a terminal launched inside WayDisplay. Check popup clicks and focus changes after resizing. Add `--check-software` when checking the Pixman/Xwayland software path. The probe reports whether the X server advertises DRI3.

```sh
cc -std=c11 tests/compositor/xwayland_popup_smoke.c -lX11 -o /tmp/waydisplay-xwayland-check
/tmp/waydisplay-xwayland-check
```

The fixture needs Xlib development headers. For performance numbers, use the [benchmark guide](security/performance-live.md) and [hardware acceptance procedure](hardware-acceptance.md).
