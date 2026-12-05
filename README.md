# WayDisplay

WayDisplay is an experimental low-latency remote display system for Linux. The server runs a headless wlroots compositor and streams tiles, video, audio, clipboard data, and input events to an SDL client.

Planned output resizes use an exact tile recovery frame while retaining the last visible client surface, then resume whichever video mode was previously selected. Server capture pacing may adapt below the client-requested FPS ceiling without changing the compositor session cadence.

The project is not deployed and the protocol is intentionally unstable. Protocol compatibility may be broken whenever doing so improves latency, throughput, or maintainability.

## Trust model

WayDisplay currently provides **no authentication or encryption**. Run it only on localhost, a trusted private network, or through a VPN. Do not expose the server port directly to an untrusted network.

Both peers must be little-endian Linux systems. Big-endian hosts and non-Linux targets are intentionally unsupported. liburing is a required dependency for every build, and the wlroots server is pinned to the `wlroots-0.20` pkg-config ABI. The io_uring implementation is restricted to operations available in Linux 5.14; newer kernels are supported but newer-only operations are not used.

## Build

A native optimized build can be configured and compiled with:

```sh
cmake --preset native
cmake --build --preset native
```

The resulting executables are:

```text
waydisplay-server
waydisplay-client
```

See [BUILDING.md](BUILDING.md) for dependencies, profiles, feature switches, tests, and installation.
See [video quality and cadence](docs/video-quality.md) for controlled A/B comparisons and measured frame rates.

On Arch Linux, use the local `packaging/arch/PKGBUILD` to install dependencies,
build both runtime binaries, run tests, and install the package directly from
your current checkout (including uncommitted changes):

```sh
cd packaging/arch
makepkg -si
```

The package also installs `waydisplay-security` and builds the OpenSSL security
components. Use `--security required` on both endpoints for authenticated
transport. Provision the server identity and password and verify the server pin
on the client before connecting. See
[security model](SECURITY.md) and
[local provisioning](docs/security/runtime-configuration.md).

The local-checkout recipe is not suitable for publishing to the AUR without
replacing its empty source list with reproducible, pinned sources. See
[BUILDING.md](BUILDING.md) for build-directory configuration.

## Run

Start the server first:

```sh
./build-native/waydisplay-server
```

`konsole` is the default app and must be installed on the server; use `--launch-command`
to choose another command.

Then connect using the server address; TCP port 5000 and local UDP port 6000 are defaults:

```sh
./build-native/waydisplay-client 127.0.0.1
```

For a remote host, use that server's reachable IPv4 address instead of
`127.0.0.1`; the default server listens on `0.0.0.0`, so use it only on a
trusted network. Override the listener using `--listen-ipv4` when needed.
Routine diagnostics are quiet by default. The server always prints its
ready/stopped status and both commands report errors. Add `-v` or `--verbose`
on each endpoint to see routine diagnostics; `--help` shows all options.
The client prefers
H.265; `--video-codec h264` selects H.264 and `--video-codec av1`
selects AV1 explicitly where both peers support it. Both `--video-encoder`
(server) and `--video-decoder` (client) accept `off|auto|software|vaapi`,
defaulting to `auto`.

**Ctrl+Alt+right-click** in the client opens a launcher menu. **LAUNCH DEFAULT**
reopens the configured server app; **LAUNCH APPLICATION** prompts for a server-side
command. Only use this with a trusted server/client pair.

Use `--help` for all arguments and see [Command line](docs/command-line.md)
for modes and [HEVC troubleshooting](docs/video-hevc-troubleshooting.md) for
diagnostic guidance and STATS/DEBUG telemetry.

## Design priorities

The project makes tradeoffs in this order:

1. Latency
2. Throughput
3. Graphical correctness
4. Audio correctness
5. Security

Memory safety, bounded queues, parser limits, and nonblocking network progress remain mandatory because failures in those areas directly damage latency and availability.

## Documentation

- [Architecture](docs/architecture.md)
- [Naming and telemetry conventions](docs/naming.md)
- [Protocol](docs/protocol.md)
- [Threading contract](docs/threading.md)
- [Security model](SECURITY.md)
- [Ubuntu server / RHEL client deployment](docs/deployment.md)
- [Command line](docs/command-line.md)
- [HEVC troubleshooting and DEBUG trace](docs/video-hevc-troubleshooting.md)
- [Build, tests, and safe Arch packaging](BUILDING.md)
- [Open work](TODO.md)
