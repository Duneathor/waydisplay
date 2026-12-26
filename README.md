# WayDisplay

WayDisplay runs Linux applications on a headless Wayland desktop and displays them in an SDL3 viewer on Linux or Windows. The viewer sends keyboard and pointer input back to the server. You can run both programs on one Linux computer.

The server uses wlroots to capture the desktop. It sends changed tiles over UDP with TCP fallback and can switch to H.264, HEVC or AV1 video for sustained motion. Audio is optional.

**Default connections are unauthenticated and unencrypted.** Use the default only on loopback or a trusted network. For authenticated encryption, [configure full security](#connect-securely) before connecting.

## Install

### Arch Linux

From the WayDisplay checkout, build and install the package on each Arch Linux computer.

```sh
cd packaging/arch
makepkg -si
```

The Arch package includes the security backend. Select the same security mode on both endpoints.

### Other platforms and builds

- [Windows x64 client](packaging/windows/README.md)
- [Ubuntu 24.04 / 26.04 packages](packaging/ubuntu/README.md)
- [Rocky Linux 9.9 client and server RPM](packaging/rocky/README.md)
- [RHEL 9.9 client and server RPM](packaging/rhel/README.md)
- [Build from source](BUILDING.md)

Manual builds require `-DWAYDISPLAY_ENABLE_SECURITY=ON` and OpenSSL 3.5 or newer for password login and encryption.

## Quick start: default connection

Both endpoints must use protocol **6**. On a trusted network, start the server on Linux.

```sh
waydisplay-server
```

On the Linux client, replace the example address with the server’s hostname or IP address.

```sh
waydisplay-client 192.168.1.50
```

See the [Linux command reference](docs/command-line.md) for keyboard layouts, clipboard support and audio settings. For Windows, use the [connection dialog](packaging/windows/README.md).

| Setting | Default |
| --- | --- |
| Server listen address | `0.0.0.0` (all IPv4 interfaces) |
| Server TCP listener and UDP tile source | `5000` for both protocols |
| Client local UDP port | `5000` when available |
| Tile transport | `auto` (prefer UDP, fall back to TCP during setup) |
| Security | `off` (plaintext) |
| Linux client video mode | `auto` (switches between tiles and video when supported) |
| Linux client preferred video codec | `auto` |
| Server video encoder / client decoder | `auto` |
| Initial server display | `800x600` |
| Client session FPS ceiling | `60` |
| Linux client audio | `auto` (skip audio below 1 MB/s) |
| Default launched application | `konsole` |

### Try it on one Linux computer

Use separate terminals for the server and viewer.

```sh
# Terminal 1: server
waydisplay-server --listen-ipv4 127.0.0.1
```

```sh
# Terminal 2: client
waydisplay-client 127.0.0.1
```

On one Linux computer the server usually owns UDP 5000. If the default is busy, the viewer automatically binds a free local UDP port and tells the server which one to use. The commands above work unchanged.

Use `--launch-command` to start another application in place of Konsole.

```sh
waydisplay-server --launch-command 'foot'
```

### Switch windows and launch applications

The server starts one private D-Bus session for the desktop. The initial app, programs started from its terminal and subsequent menu launches share that bus. This keeps single-instance apps such as gedit from opening on a different desktop. Reconnecting preserves the desktop and taskbar visibility. The server stops the private bus at shutdown.

- Click a taskbar button to focus the window. Click the active button to minimize it, then click again to restore it. Fullscreen applications cover the bar.
- Press **Alt+Tab** to switch to the most recently used window. Hold Alt and tap Tab again to continue through the list. **Alt+Shift+Tab** cycles backward. Minimized windows participate even when the taskbar is hidden.
- In the Linux or Windows viewer, use **Ctrl+Alt+right-click → Toggle taskbar** to hide or show the bar. **Switch window** works even if the local desktop reserves Alt+Tab. **Grab keyboard** asks SDL to forward system shortcuts while the viewer has focus. Use **Release keyboard** in the same menu to give the host its usual shortcuts back. Some hosts reserve shortcuts even when grabbed.
- Choose **Compose text** in the Linux viewer to enter UTF-8 text with your local input method. Press Enter to paste it. Use **Ctrl+Alt+right-click → Toggle stats** to show or hide link and presentation metrics.
- Choose **Launch application** in either viewer to run a command on the server. On Windows, leave the command empty to launch the default application. On Linux, choose **Launch default**.

The private bus separates application activation. Applications still run as your Linux user, share that user's files and may use other services such as PipeWire. If an application needs a service available only on your login bus, start the server with `WAYDISPLAY_SESSION_BUS=host waydisplay-server`. This also allows applications to reuse an existing host window. See [session troubleshooting](docs/deployment.md#applications-opening-on-another-desktop).

## Change ports

Both protocols use **5000** by default. The Linux server accepts TCP connections and sends UDP tiles from the same port number. Each viewer listens for UDP tiles on its own local port. The server tells the viewer which source port to expect.

| Setting | Linux | Windows viewer |
| --- | --- | --- |
| Server TCP listener | Server `--tcp-port 5500`, client `waydisplay-client 192.168.1.50 5500` | **TCP port** |
| Server UDP tile source | Follows the server TCP port. Override with server `--udp-port 5501`. | Learned automatically |
| Viewer UDP destination | Third client argument, e.g. `waydisplay-client 192.168.1.50 5500 6500` | **Local UDP port** |

Changing the server TCP port leaves the viewer's local UDP default at 5000. To pin all three ports, run these commands on the respective computers.

```sh
# Server
waydisplay-server --listen-ipv4 192.168.1.50 --tcp-port 5500 --udp-port 5501

# Linux viewer
waydisplay-client 192.168.1.50 5500 6500
```

An explicitly requested local UDP port stays fixed. The server also accepts `--udp-port 0` to let the OS select its UDP source port. See [deployment and firewall rules](docs/deployment.md) for the optional MTU probe and troubleshooting.

### Choose the tile transport

| Linux option | Windows selector | Behavior |
| --- | --- | --- |
| `--tile-transport auto` | Auto (prefer UDP) | Try UDP first and fall back to TCP during setup. |
| `--tile-transport udp` | UDP only | Require a working UDP path. |
| `--tile-transport tcp` | TCP only | Skip UDP setup and carry tiles on the TCP control channel. |

For a TCP-only connection such as an authorized SSH local forward, choose **TCP only** and enter `127.0.0.1` with the local forwarded TCP port. On Linux use `waydisplay-client 127.0.0.1 --tile-transport tcp` for port 5000. All TCP channels use the same server port. Keep the security mode matched to the server. Check the selected transport with `-v` on Linux or **Write log** on Windows. Reconnect to renegotiate after a network change.

## Change IP addresses

The server listens on all IPv4 interfaces by default. To restrict the listener, use an address assigned to the server. For a VPN connection, use the VPN address.

```sh
# Server
ip -4 -brief addr show scope global
waydisplay-server --listen-ipv4 192.168.1.50

# Client
waydisplay-client 192.168.1.50
```

Use `--listen-ipv6` for an IPv6 listener. The Linux viewer accepts DNS names and numeric addresses. See [address selection](docs/deployment.md#find-the-server-address) for dual-stack networks and fingerprint pinning.

## Bandwidth and audio

The viewer can cap the estimated session budget in KiB/s. For example, `waydisplay-client workstation --link 512` limits the budget to 512 KiB/s. At that rate the default `--audio auto` skips audio and reports the decision. Use `--audio on` to request it anyway or `--audio none` to disable it.

To inspect the connection, hold **Ctrl+Alt** and right-click inside the viewer, then choose **Toggle stats**. See [Audio on slow connections](docs/command-line.md#audio-on-slow-connections) for the exact cutoff and the effect of the cap.

## Change video codecs and streaming mode

The Linux client defaults to `--video-codec auto`. At connection time the server prefers a codec that both ends can accelerate. It considers the measured or estimated link budget, display size, frame rate and available CPUs for software fallback. Run the server with `-v` and look for `video negotiation` to see the decision. [Codec selection details](docs/protocol.md#automatic-video-codec-selection)

| Client option | Behavior |
| --- | --- |
| `--video-codec h265` | Request H.265/HEVC |
| `--video-codec h264` | Request H.264 |
| `--video-codec av1` | Request AV1 |
| `--video-codec auto` | Offer available H.264, H.265 and AV1 decoders (default) |

With `--video-mode auto`, the server switches between tiles and video based on activity and link conditions. Use `force` to request video after the initial tile frame. Use `off` to stay in tile mode.

```sh
waydisplay-client 192.168.1.50 --video-codec h264 --video-mode force
```

The server’s `--video-encoder auto` policy tries direct GPU input on the compositor device first (NVENC, then VAAPI), followed by CPU uploads in the same order and finally software. Pixman defaults to software. To require a specific backend, select `nvenc`, `vaapi` or `software`. If no codec matches, the session uses tiles.

NVENC needs an FFmpeg build with the requested NVIDIA encoder and working NVIDIA driver libraries on the server. The server tests a keyframe before advertising hardware support. With a compatible NVIDIA compositor, the server imports DMA-BUFs through EGL and uses CUDA to convert pixels directly into NVENC input frames. Check for `NVENC DRM PRIME first packet` with `-v` during video playback. Use `--video-encoder nvenc-upload` for a CPU upload comparison. See [hardware acceptance](docs/hardware-acceptance.md#check-nvidia-encoding) for a test. On the client, `--video-decoder software` requests CPU decoding. H.264, HEVC and AV1 availability depends on both builds and the hardware and drivers at runtime.

## Security (optional)

The default `off` mode allows anyone who can reach the server to interact with applications and files accessible to the server user. Restrict access to trusted peers. A private application bus and an encrypted connection do not isolate those applications from the account’s files.

| Mode | Authentication | Traffic protection |
| --- | --- | --- |
| `off` (default) | None | Plaintext |
| `lite` | Password | Plaintext |
| `full` | Verified server fingerprint and password | Authenticated encryption |

Both `lite` and `full` require security support on both computers. The Arch package includes it. For a manual build, run these commands from the checkout.

```sh
cmake --preset release -DWAYDISPLAY_ENABLE_SECURITY=ON -DWAYDISPLAY_REQUIRE_RUNTIME_TARGETS=ON
cmake --build --preset release --target waydisplay_server_wlroots waydisplay_client_sdl waydisplay_security_tool
```

The examples below use installed commands. If you built from source, the binaries are in `build-release/`.

### Password-only connection

Use `lite` only on a trusted network. Both peers need the security module. If you already use full mode, skip `set-password` and restart the server with `--security lite`. Both modes read the same password file at server startup.

For a new installation, set a strong, unique password as the server user and start the server.

```sh
waydisplay-security set-password
waydisplay-server --security lite
```

On the client, replace the example address with the server address.

```sh
waydisplay-client 192.168.1.50 --security lite
```

Enter the password at the hidden terminal prompt. No identity setup or fingerprint is needed. After changing the password, restart the server. The change applies to both modes.

**Lite leaves the session unencrypted.** Anyone on the network path can read or change traffic and capture login proofs for offline password guessing. See [security risks](SECURITY.md).

### Connect securely

**1. Set up the server identity and password.** Run these commands as the Linux user who runs the server. If an identity already exists, skip `init`.

```sh
waydisplay-security init
waydisplay-security set-password
waydisplay-security fingerprint
```

**2. Start the server with full security.** Use the address assigned to the server.

```sh
waydisplay-server --security full --listen-ipv4 192.168.1.50
```

**3. Trust the verified fingerprint on the client.** Obtain the fingerprint through a separate trusted channel, then replace `PASTE_FINGERPRINT_HERE` with its full value.

```sh
waydisplay-security trust 192.168.1.50:5000 PASTE_FINGERPRINT_HERE
```

**4. Connect from a terminal on the client.**

```sh
waydisplay-client 192.168.1.50 --security full
```

Enter the WayDisplay password at the hidden prompt. The client requires full security and stops if the server cannot provide it.

If you change the server TCP port, use the same port in the [client command](docs/command-line.md#addresses-and-ports) and fingerprint entry. Changing only the UDP port leaves the fingerprint entry valid.

To change the password, run `waydisplay-security set-password` on the server, restart it and reconnect. The fingerprint stays the same.

On the Linux client, run `waydisplay-security trust-list` to see trusted IP addresses and TCP ports. Use [trust management](docs/security/runtime-configuration.md#manage-trusted-endpoints) to inspect or remove an entry.

See [secure runtime setup and troubleshooting](docs/security/runtime-configuration.md) and the [security model](SECURITY.md).

## Troubleshooting and reference

Use `-v` on either program for diagnostics, and `--help` for its available command-line options. If the server cannot initialize its renderer, try `--compositor-renderer pixman`. If video does not work, try `--video-mode off` on the client to use tiles.

- [Command-line options](docs/command-line.md)
- [Network deployment and firewall troubleshooting](docs/deployment.md)
- [Build requirements and tests](BUILDING.md)
- [Architecture](docs/architecture.md) and [wire protocol](docs/protocol.md)
- [Testing and benchmarks](docs/testing.md)
- [Security documentation](SECURITY.md)
