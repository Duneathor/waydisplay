# Install the RHEL 9.9 client

This x86-64 RPM contains the plaintext client. It supports tile streaming, Opus playback and software video decoding. Use it with a trusted private network or VPN. The desktop needs functional Vulkan graphics and X11 or Xwayland.

## Build the RPM

Open a terminal in the WayDisplay folder on a subscribed RHEL build host with Podman. The build requires full RHEL 9 CodeReady Builder access, EPEL 9 and RPM Fusion Free on the builder. The target workstation uses RHEL repositories and the bundled client libraries.

```sh
podman build -f packaging/rhel/Dockerfile.9.9 --target artifacts --output type=local,dest=./out/rhel9 .
```

The RHEL 9.9 build includes optional security support by default, using the
system OpenSSL 3.5 libraries (including Argon2id and the required post-quantum
TLS profile). It does not bundle or replace OpenSSL. The client defaults to
plaintext; enable security explicitly using the [security configuration](../../docs/security/runtime-configuration.md).
For a build without security, add `--build-arg WAYDISPLAY_ENABLE_SECURITY=OFF`.
The security-enabled RPM requires a compatible OpenSSL 3.5 runtime (RHEL 9.7
or later, subject to provider and crypto-policy compatibility). The build and
clean-runtime checks exercise the required algorithms without changing the
system crypto policy. This is not a claim of FIPS compatibility.

## Install and connect

Before installing, ask the administrator if the host may allow unprivileged io_uring. The package installs a system-wide setting for `kernel.io_uring_disabled=0` and applies it during installation. An administrator can override it in `/etc/sysctl.d/`. Removing the package removes its configuration file. The running kernel value may still need to be restored by the administrator.

List the RPM files and copy the full filename of the main client RPM into the install command.

```sh
ls out/rhel9/RPMS/x86_64/
sudo dnf install ./out/rhel9/RPMS/x86_64/PASTE_CLIENT_RPM_FILENAME_HERE
sysctl kernel.io_uring_disabled
```

Start the server first. Then run `waydisplay-client 192.168.1.50`, replacing the address with your server’s IPv4 address. [Network setup](../../docs/deployment.md)

## For package maintainers

The builder accepts `RHEL_BASE`, `RHEL_CRB_REPO`, and `RHEL_RUNTIME_REPOS` overrides. The clean runtime check installs the completed RPM and verifies loader resolution, codec fixtures and removal. Check `runtime-validation.txt` before testing display, sound and networking on a workstation.

The package loads its private SDL3 and FFmpeg libraries from `/opt/waydisplay/lib64`. It includes the EPEL `noopenh264` dependency placeholder and uses native FFmpeg H.264 decoding. Review bundled dependencies separately from host updates. Rebuild the RPM when a bundled library needs a security update.

Keep the corresponding source RPMs in `SRPMS/` and `VENDOR-SRPMS/` with releases as required by their licenses. Retain `BUILD-INPUTS.tsv`, package and notice manifests, build image digest and repository snapshot. From the output directory, verify `SHA256SUMS` with `sha256sum -c SHA256SUMS`.
