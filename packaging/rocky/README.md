# Rocky Linux 9.9 (x86_64)

Build one RPM containing WayDisplay client, server and optional security utility:

```sh
docker buildx build -f packaging/rocky/Dockerfile.9.9 --target artifacts --output type=local,dest=./out/rocky9 .
sudo dnf install ./out/rocky9/RPMS/x86_64/waydisplay-0.1.0-12.el9.x86_64.rpm
```

Podman supports the same build arguments. Use `--build-arg WAYDISPLAY_ENABLE_SECURITY=OFF` to omit security. Security is off at runtime by default. Native OpenSSL 3.5 is required for security builds.

The RPM replaces the old client-only RPM. It uses native Mesa, PipeWire, OpenSSL and liburing; newer compositor libraries, SDL3 and the existing RPM Fusion FFmpeg snapshot are private to `/opt/waydisplay`. Enable EPEL and CRB on the target if required by compositor dependencies (notably libseat). RPM Fusion is not required at runtime. The source RPM contains the compositor source snapshots and their revision manifest. System graphics libraries are not replaced.

The build and clean-runtime stages check library resolution and run codec/security fixtures. Actual compositor startup, GPU rendering, audio capture, Xwayland and network interoperability require host testing. Private compositor libraries must be rebuilt for upstream security fixes.

The compositor build uses Meson 1.9.2 from the pinned source archive in the SRPM, compatible with EL9 Python 3.9. No system Meson upgrade or pip installation is required. EGL and GLES development dependencies are resolved using pkg-config RPM capabilities.

The Rocky build enables H.264 and HEVC encoding and keeps AV1 decoding.
Server AV1 encoding is off by default because RPM Fusion's FFmpeg 7.1.5
can corrupt the heap while initializing the software AV1 encoder.
With a patched FFmpeg package, enable server AV1 encoding with
`--build-arg WAYDISPLAY_ENABLE_AV1_ENCODER=ON` in Docker, or
`WAYDISPLAY_ENABLE_AV1_ENCODER=ON` when invoking `build-rpm.sh` directly.
