# Rocky Linux 9.9 (x86_64)

The RPM includes the client, server and optional security utility. Before installation, review the [system-wide io_uring setting](../rhel/README.md#install-and-connect). Both EL9 builds install a sysctl setting that enables unprivileged io_uring by default.

Build and install from the repository root.

```sh
docker buildx build -f packaging/rocky/Dockerfile.9.9 --target artifacts --output type=local,dest=./out/rocky9 .
sudo dnf install ./out/rocky9/RPMS/x86_64/waydisplay-[0-9]*.rpm
```

Run `waydisplay-server` on Linux and connect with `waydisplay-client 192.168.1.50` using your server address. The server listens on TCP 5000 and sends tiles from UDP 5000. See [network setup](../../docs/deployment.md) for alternate ports and TCP-only connections.

Podman supports the same build arguments. Use `--build-arg WAYDISPLAY_ENABLE_SECURITY=OFF` to omit security. Security is off at runtime by default. Native OpenSSL 3.5 is required for security builds.

The RPM replaces the old client-only RPM. It uses native Mesa, PipeWire, OpenSSL and liburing; newer compositor libraries, SDL3 and the existing RPM Fusion FFmpeg snapshot are private to `/opt/waydisplay`. Enable EPEL and CRB on the target if required by compositor dependencies (notably libseat). RPM Fusion is not required at runtime. The source RPM contains the compositor source snapshots and their revision manifest. System graphics libraries are not replaced.

The build and clean-runtime stages check library resolution and run codec and security fixtures. The clean runtime starts and stops the installed server on loopback with Pixman and no XKB overrides. See [keyboard initialization on older EL9 builds](../rhel/README.md#keyboard-initialization-on-older-el9-builds) for a temporary workaround. GPU rendering, audio capture, Xwayland applications and network interoperability require host testing. Private compositor libraries must be rebuilt for upstream security fixes.

The compositor build uses Meson 1.9.2 from the pinned source archive in the SRPM, compatible with EL9 Python 3.9. No system Meson upgrade or pip installation is required. EGL and GLES development dependencies are resolved using pkg-config RPM capabilities.

For NVIDIA encoding, the bundled FFmpeg must include `h264_nvenc` or `hevc_nvenc` and the host driver must provide `libcuda.so.1` and `libnvidia-encode.so.1`. The build needs no CUDA toolkit. Check `waydisplay-server -v --video-encoder nvenc` with an active video session. For direct GPU input, the compositor must use the NVIDIA render node with working GBM, EGL and CUDA interoperability. Look for `NVENC DRM PRIME first packet` during video playback. Use `--video-encoder nvenc-upload` to test with CPU uploads. The system `ffmpeg` command may use different libraries from the RPM.

The Rocky build enables H.264 and HEVC encoding and keeps AV1 decoding.
Server AV1 encoding is off by default because RPM Fusion's FFmpeg 7.1.5
can corrupt the heap while initializing the software AV1 encoder.
With a patched FFmpeg package, enable server AV1 encoding with
`--build-arg WAYDISPLAY_ENABLE_AV1_ENCODER=ON` in Docker, or
`WAYDISPLAY_ENABLE_AV1_ENCODER=ON` when invoking `build-rpm.sh` directly.
