# RHEL 9.9 client RPM (x86_64)

Run from the repository root, using the current local checkout as build context:

```sh
podman build -f packaging/rhel/Dockerfile.9.9 --target artifacts --output type=local,dest=./out/rhel9 .
```

Docker BuildKit supports the same workflow with `docker buildx build` instead
of `podman build`. The builder uses Red Hat UBI 9.9 with the full subscribed
RHEL 9 CodeReady Builder repository (`codeready-builder-for-rhel-9-x86_64-rpms`),
EPEL 9 for dependencies and RPM Fusion Free for FFmpeg. The public UBI
CodeReady Builder subset does not provide `opus-devel`, so the full RHEL
repository and appropriate subscription credentials are required by default.
On a subscribed RHEL host, Podman can expose host subscription credentials
to the build container. Third-party repositories must be approved for the
build host only. `RHEL_BASE` and `RHEL_CRB_REPO` can be set to an approved
matching EL9 build image or digest and equivalent development repository. No host RPM
build tools are required. Binary RPMs, WayDisplay source RPMs and matching
third-party source RPMs are exported separately (`RPMS/`, `SRPMS/` and
`VENDOR-SRPMS/`). Retain and distribute the corresponding source artifacts
with the binary package as required by the included licenses.

```sh
sudo dnf install ./out/rhel9/RPMS/x86_64/waydisplay-client-0.1.0-8.el9.x86_64.rpm
waydisplay-client SERVER_IP -v
```

The package builds only the client, with tile streaming, Opus playback and
software video decoding. FFmpeg is installed from RPM Fusion Free in the
builder, never compiled. The build copies libavcodec, libavutil, libswscale
and their RPM Fusion/EPEL ELF dependencies into `/opt/waydisplay/lib64`.
Red Hat/EL9 base libraries remain system dependencies, and their generated
RPM requirements are retained. The package contains the client binary under
`/opt/waydisplay/bin` with a `/usr/bin/waydisplay-client` symlink. The client
uses a private transitive ELF RPATH. No global loader configuration or
system FFmpeg replacement is performed. EPEL and RPM Fusion are not required
on the target for these bundled libraries. The `ffmpeg` and `ffprobe` CLI
programs, development headers and unrelated FFmpeg libraries are not bundled.
The build exports exact corresponding source RPMs and records package
versions and license metadata; missing source artifacts fail the build.
The collector uses RPM license-file metadata and includes supplementary
legal notices from RPM documentation metadata. The installed `notices.tsv`
records the original path and SHA-256 digest for each copied notice. Packages
with no individually tagged notices remain listed in `packages.tsv`; shared
license packages and corresponding source RPMs may contain further notices.
Missing supplementary documentation notices are reported (some container
installations omit documentation); missing tagged license files fail the build.
The manifest is not a substitute for a redistribution license review.

The builder explicitly uses EPEL `noopenh264`, an ABI-compatible placeholder
for `libopenh264.so.7`, and disables the Cisco OpenH264 binary and source
repositories. This satisfies FFmpeg's library dependency without using or
redistributing Cisco's codec binary. Native FFmpeg H.264 decoding is
independent of OpenH264 and must still pass the decoder fixtures. The
placeholder and its matching EPEL source RPM are included in the usual
private-library and source export workflow. Do not select the `libopenh264`
codec wrapper.

H.264 and H.265 software decoding are required and their keyframe and delayed
frame fixtures must pass during the RPM build. AV1 decoding is also compiled
and tested when available. Runtime capability negotiation remains enabled.
Use `--video-mode off` for tile-only streaming. VAAPI, wlroots and all server
encoders remain disabled. Ubuntu's FFmpeg 6.1 can encode H.264 and H.265;
there is no requirement for matching FFmpeg versions between peers.

SDL3 is
built from its versioned source archive and installed privately under
`/opt/waydisplay/lib64`. The SDL build uses X11 (including Xwayland on a
Wayland desktop), Vulkan and ALSA/PulseAudio. Native Wayland SDL support is
disabled to avoid newer Wayland protocol/header dependencies. A functional
Vulkan ICD is still required; this package does not change the client renderer.

## io_uring policy

The RPM installs `/usr/lib/sysctl.d/60-waydisplay-io-uring.conf` with
`kernel.io_uring_disabled = 0`. Its post-install script applies that key
immediately using systemd-sysctl, honoring the normal sysctl.d precedence.
The configuration is applied again on boot. No udev rules or device node
permissions are involved. This is a system-wide relaxation of RHEL's default
io_uring restriction: all local users can create rings. Install only on hosts
where this policy is acceptable. Administrators can override the vendor policy
in a later-sorting `/etc/sysctl.d/*.conf` file. Check after installation:

```sh
sysctl kernel.io_uring_disabled
```

If the kernel or install environment prevents the setting from being applied,
the RPM reports a warning. Removing the RPM removes its configuration file,
but does not reset the live kernel value or force a different host policy.

## Clean-runtime acceptance

The `artifacts` target depends on a separate `runtime-check` stage using a
fresh copy of `RHEL_BASE`. It installs only the finished client RPM with weak
dependencies disabled and only the full RHEL BaseOS and AppStream repositories
(default `RHEL_RUNTIME_REPOS`). No EPEL, RPM Fusion, CRB or builder libraries
are installed there. For another approved EL9 runtime, override the
comma-separated `RHEL_RUNTIME_REPOS` list. A custom base must not contain
preinstalled EPEL/RPM Fusion packages. The stage checks RPM file integrity,
private ELF resolution, the client help command, native H.264/HEVC decoder
fixtures, the SDL pixel fixture and package removal. Its output is exported
as `runtime-validation.txt`. A failed check prevents artifact export.

This is a headless smoke test, not a real desktop/Vulkan presentation test,
network connection, audio playback or host kernel-policy validation. Before
release, install on a clean RHEL workstation; verify Vulkan rendering, an
actual H.264 and H.265 connection, audio, `sysctl kernel.io_uring_disabled`,
and upgrading from the previous RPM. Containers cannot validate the target
host's sysctl permissions. Do not run the builder privileged to make them pass.

## Dependency maintenance and provenance

The SDL archive is checked against the upstream SHA-256 in the spec, including
cached downloads and source RPM rebuilds. `BUILD-INPUTS.tsv` records installed
builder RPM names, epochs, versions, releases and architectures. The private
library input checksums and bundled package epochs are included in the RPM
and source snapshot. `SHA256SUMS` covers the exported binary and source RPMs
(including vendor source RPMs). Verify with `sha256sum -c SHA256SUMS` from the
artifact directory. Keep all of these with the exact build image digest and
repository snapshot used for a release. They identify build inputs; they do not
make mutable EL9 repositories or RPM builds bit-for-bit reproducible.

Use `--build-arg RHEL_BASE=registry.access.redhat.com/ubi9/ubi@sha256:<approved-digest>`
for a pinned release base. To pick up current dependency updates, explicitly
pull the image and bypass cached build-dependency layers, for example:

```sh
podman build --pull=always --no-cache -f packaging/rhel/Dockerfile.9.9 \
  --target artifacts --output type=local,dest=./out/rhel9 .
```

Use a clean output directory for each release. Review `BUILD-INPUTS.tsv` and
the bundled package list against vendor security advisories. Update the SDL
version and upstream checksum together when upgrading SDL. Rebuild and
increment the RPM Release whenever bundled SDL/FFmpeg/codec libraries change,
then distribute the updated RPM and corresponding sources. Host package
updates do not update bundled copies. Keep the prior approved artifacts for
rollback. Source RPMs include the SDL3 archive and exact FFmpeg runtime
snapshot; archive approved repository snapshots separately if exact rebuilds
are required.
