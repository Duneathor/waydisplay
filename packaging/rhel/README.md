# Build and install WayDisplay on RHEL 9.9

The x86-64 `waydisplay` RPM replaces `waydisplay-client` and installs both the SDL3 client and the wlroots server. The client needs Vulkan and X11 or Xwayland. Use plaintext only on a trusted network or VPN.

## Build the RPM

Open a terminal in the WayDisplay folder on a subscribed RHEL build host with Podman. The build requires full RHEL 9 CodeReady Builder access, EPEL 9 and RPM Fusion Free on the builder. Enable BaseOS, AppStream, CodeReady Builder and EPEL 9 on the target for compositor dependencies such as libseat. RPM Fusion is needed only on the builder.

```sh
podman build -f packaging/rhel/Dockerfile.9.9 --target artifacts --output type=local,dest=./out/rhel9 .
```

The RHEL 9.9 build includes optional security support by default, using the
system OpenSSL 3.5 libraries (including Argon2id and the required post-quantum
TLS profile). It does not bundle or replace OpenSSL. Connections default to
plaintext; enable security explicitly using the [security configuration](../../docs/security/runtime-configuration.md).
For a build without security, add `--build-arg WAYDISPLAY_ENABLE_SECURITY=OFF`.
The security-enabled RPM requires a compatible OpenSSL 3.5 runtime (RHEL 9.7
or later, subject to provider and crypto-policy compatibility). The build and
clean-runtime checks exercise the required algorithms without changing the
system crypto policy. This is not a claim of FIPS compatibility.

For NVIDIA encoding, the bundled FFmpeg must include `h264_nvenc` or `hevc_nvenc` and the host driver must provide `libcuda.so.1` and `libnvidia-encode.so.1`. The build needs no CUDA toolkit. Check `waydisplay-server -v --video-encoder nvenc` with an active video session. For direct GPU input, the compositor must use the NVIDIA render node with working GBM, EGL and CUDA interoperability. Look for `NVENC DRM PRIME first packet` during video playback. Use `--video-encoder nvenc-upload` to test with CPU uploads. The system `ffmpeg` command may use different libraries from the RPM.

H.264 and HEVC encoding and decoding are enabled. AV1 decoding is enabled, but server AV1 encoding defaults to off because FFmpeg 7.1.5 can corrupt memory during encoder initialization. Use `--build-arg WAYDISPLAY_ENABLE_AV1_ENCODER=ON` only with a patched FFmpeg.

## If the runtime check cannot load a repository

The build writes the RPM before testing it in a fresh UBI container. The
`artifacts` target exports files only after the runtime checks pass.
The runtime stage installs the EPEL release RPM without loading repository
metadata. It then loads the repositories in `RHEL_RUNTIME_REPOS`. On failure
it clears the container's DNF cache and retries metadata loading once.

If the retry fails, check the named repository and available space on the
build host. To test the default RHEL BaseOS repository in isolation, run

```sh
podman run --rm registry.access.redhat.com/ubi9/ubi:9.9 \
    dnf -v --refresh --disablerepo='*' --enablerepo=rhel-9-for-x86_64-baseos-rpms \
    --setopt='*.skip_if_unavailable=False' makecache
```

After restoring repository access or storage, rerun the original build
with the layer cache enabled. Use `packaging/rhel/Dockerfile.9.9` for RHEL.
The `packaging/el9` directory contains the shared RPM scripts and spec.

## Install and connect

Before installing, ask the administrator if the host may allow unprivileged io_uring. The package installs a system-wide setting for `kernel.io_uring_disabled=0` and applies it during installation. An administrator can override it in `/etc/sysctl.d/`. Removing the package removes its configuration file. The running kernel value may still need to be restored by the administrator.

Install the main RPM on both computers. Use an output directory containing only one build.

```sh
sudo dnf install ./out/rhel9/RPMS/x86_64/waydisplay-[0-9]*.rpm
sysctl kernel.io_uring_disabled
```

Run `waydisplay-server` on the server. Then run `waydisplay-client 192.168.1.50`, replacing the address with your server’s IPv4 address. The server listens on TCP 5000 and sends tiles from UDP 5000. The viewer prefers UDP and can switch to TCP during setup. See [network setup](../../docs/deployment.md) for firewall rules and port overrides.

## Keyboard initialization on older EL9 builds

If xkbcommon reports a path under `/tmp/waydisplay-rpm/BUILD/` and the server
cannot create an XKB context, check that `rpm -q xkeyboard-config` succeeds
and `/usr/share/X11/xkb/rules/evdev` exists. Until you install the rebuilt
RPM, point just the server process at the system layouts. Keep your usual
security setting. For a server already configured for password login, run

```sh
XKB_CONFIG_ROOT=/usr/share/X11/xkb waydisplay-server --security lite
```

The updated RHEL and Rocky RPMs use the system layouts by default. Remove
any temporary override after upgrading. If GPU errors persist, add
`--compositor-renderer pixman --video-encoder off -v` to isolate graphics
driver issues while testing keyboard initialization.

## For package maintainers

Rocky and RHEL share the spec, build scripts and installed-package tests in `packaging/el9`. The builder accepts `RHEL_BASE`, `RHEL_CRB_REPO`, and `RHEL_RUNTIME_REPOS` overrides. The clean runtime check installs the completed RPM and checks library resolution, starts and stops the installed server on loopback with Pixman and no XKB overrides, runs codec fixtures and verifies package removal. Check `runtime-validation.txt` before testing display, sound and networking on a workstation.

The package loads its private compositor, SDL3 and FFmpeg libraries from `/opt/waydisplay/lib64`. It includes the EPEL `noopenh264` dependency placeholder and uses native FFmpeg H.264 decoding. Review bundled dependencies separately from host updates. Rebuild the RPM when a bundled library needs a security update.

Keep the corresponding source RPMs in `SRPMS/` and `VENDOR-SRPMS/` with releases as required by their licenses. Retain `BUILD-INPUTS.tsv`, package and notice manifests, build image digest and repository snapshot. From the output directory, verify `SHA256SUMS` with `sha256sum -c SHA256SUMS`.
