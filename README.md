# WayDisplay

WayDisplay runs Linux applications on a **server** and displays them in an SDL3 viewer on a Linux or Windows **client**. The client sends keyboard and mouse input back to the server. On Linux you can also run both programs on the same computer.

WayDisplay uses a wlroots-based headless compositor, TCP for control, and UDP with TCP fallback for tiles. It supports tile streaming and optional H.264, H.265/HEVC, or AV1 video, with audio when the required dependencies are available.

**Security is optional.** A normal connection does not require keys, passwords, certificates, or the `waydisplay-security` tool. The default transport is **unencrypted and unauthenticated**; use it only on localhost, a trusted private network, or over an authenticated VPN. For authenticated encryption, see [Security (optional)](#security-optional).

## Install

### Arch Linux

Run from the WayDisplay source checkout:

```sh
cd packaging/arch
makepkg -si
```

Install on both computers. The Arch package includes the optional security backend, but connections still use plaintext unless you explicitly select `--security full`.

Other installation methods:

- [Windows x64 client](packaging/windows/README.md)
- [Ubuntu 24.04 / 26.04 packages](packaging/ubuntu/README.md)
- [Rocky Linux 9.9 client and server RPM](packaging/rocky/README.md)
- [RHEL 9.9 client and server RPM](packaging/rhel/README.md)
- [Build from source](BUILDING.md)

For a manual CMake build, `WAYDISPLAY_ENABLE_SECURITY` defaults to `OFF`. Set it to `ON` only if you want the security backend (which requires OpenSSL 3.5 or newer).

## Quick start: default connection

Use protocol **v5** on both ends. The commands below target Linux. See the [v5 Linux guide](docs/linux-v5.md) for link adaptation, file transfers, keyboard input and statistics.

Start the server:

```sh
waydisplay-server
```

On the client, connect to the **server's hostname or IP address** (the address below is an example):

```sh
waydisplay-client 192.168.1.50
```

This uses the defaults:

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
| Default launched application | `konsole` |

To run everything on **one computer**, use two terminals:

```sh
# Terminal 1: server
waydisplay-server --listen-ipv4 127.0.0.1
```

```sh
# Terminal 2: client
waydisplay-client 127.0.0.1
```

On one Linux computer the server usually owns UDP 5000. If the default is busy, the viewer automatically binds a free local UDP port and tells the server which one to use. The commands above work unchanged.

To launch a different default application on the server, use `--launch-command`, for example:

```sh
waydisplay-server --launch-command 'foot'
```

### Switch windows and launch applications

The server starts one private D-Bus session for the desktop. The initial app, programs started from its terminal and subsequent menu launches share that bus. This keeps single-instance apps such as gedit from opening on a different desktop. Reconnecting preserves the desktop and taskbar visibility. The server stops the private bus at shutdown.

- Click a taskbar button to focus the window. Click the active button to minimize it, then click again to restore it. Fullscreen applications cover the bar.
- Press **Alt+Tab** to switch to the most recently used window. Hold Alt and tap Tab again to continue through the list. **Alt+Shift+Tab** cycles backward. Minimized windows participate even when the taskbar is hidden.
- In the Linux or Windows viewer, use **Ctrl+Alt+right-click → Toggle taskbar** to hide or show the bar. **Switch window** works even if the local desktop reserves Alt+Tab. **Grab keyboard** asks SDL to forward system shortcuts while the viewer has focus. Use **Release keyboard** in the same menu to give the host its usual shortcuts back. Some hosts reserve shortcuts even when grabbed.
- Choose **Compose text** in the Linux viewer to enter UTF-8 text with your local input method. Press Enter to paste it. **Toggle stats** shows link and presentation metrics. The viewer also accepts `--stats` at startup.
- The Linux menu also offers **Launch default** and **Launch application**. In either viewer, commands entered in the remote Konsole run on the server.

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

The server normally listens on every IPv4 interface (`0.0.0.0`). You can restrict it to a specific address:

**Server:**

```sh
waydisplay-server --listen-ipv4 192.168.1.50
```

**Client:**

```sh
waydisplay-client 192.168.1.50
```

Use an IPv4 address actually assigned to the server. To find one, run this on the server:

```sh
ip -4 -brief addr show scope global
```

Use the server's VPN address when connecting through a VPN. `127.0.0.1` permits connections from the same machine only; `0.0.0.0` is a **server bind address**, not an address to enter in the client command.

You can combine address and port settings:

```sh
# Server
waydisplay-server --listen-ipv4 192.168.1.50 --tcp-port 5500
```

```sh
# Client
waydisplay-client 192.168.1.50 5500
```

## Change video codecs and streaming mode

The Linux client defaults to `--video-codec auto`. At connection time the server prefers a codec that both ends can accelerate. It considers the measured or estimated link budget, display size, frame rate and available CPUs for software fallback. Run the server with `-v` and look for `video negotiation` to see the decision. [Codec selection details](docs/protocol.md#automatic-video-codec-selection)

| Client option | Behavior |
| --- | --- |
| `--video-codec h265` | Request H.265/HEVC |
| `--video-codec h264` | Request H.264 |
| `--video-codec av1` | Request AV1 |
| `--video-codec auto` | Offer available H.264, H.265 and AV1 decoders (default) |

**H.264 example:**

```sh
waydisplay-client 192.168.1.50 --video-codec h264
```

**AV1 example:**

```sh
waydisplay-client 192.168.1.50 --video-codec av1
```

**Request encoded video instead of waiting for automatic switching:**

```sh
waydisplay-client 192.168.1.50 --video-codec h264 --video-mode force
```

`--video-mode auto` (default) switches between tiles and encoded video based on activity and link conditions. `--video-mode force` requests video after the initial tile frame, provided the connection supports it. For **tiles only**, use:

```sh
waydisplay-client 192.168.1.50 --video-mode off
```

Use `--video-encoder` on the server to select the encoder backend.

```sh
waydisplay-server --video-encoder software
waydisplay-server --video-encoder nvenc
waydisplay-server --video-encoder vaapi
waydisplay-server --video-encoder off
```

Choose one server command. For each negotiated codec, `auto` tries direct GPU input on the compositor's device first (NVENC, then VAAPI), followed by CPU uploads (NVENC, then VAAPI) and finally software. The Pixman compositor defaults to software. You can force either hardware encoder with Pixman. Explicit `nvenc` and `vaapi` restrict video to that backend. If no video codec matches, the session uses tiles. Use `off` for tiles only.

NVENC needs an FFmpeg build with the requested NVIDIA encoder and working NVIDIA driver libraries on the server. The server tests a keyframe before advertising hardware support. With a compatible NVIDIA compositor, the server imports DMA-BUFs through EGL and uses CUDA to convert pixels directly into NVENC input frames. Check for `NVENC DRM PRIME first packet` with `-v` during video playback. Use `--video-encoder nvenc-upload` for a CPU upload comparison. See [hardware acceptance](docs/hardware-acceptance.md#check-nvidia-encoding) for a test. On the client, `--video-decoder software` requests CPU decoding. H.264, HEVC and AV1 availability depends on both builds and the hardware and drivers at runtime.

## Security (optional)

The security module is **not required** for normal WayDisplay operation. Enabling the build option makes the security tools and authenticated transport available, but does not automatically turn them on for a connection.

| Build / run configuration | Result |
| --- | --- |
| `WAYDISPLAY_ENABLE_SECURITY=OFF` (default manual build) | Plaintext transport only; no OpenSSL security backend |
| `WAYDISPLAY_ENABLE_SECURITY=ON`, no `--security` option | Plaintext transport (runtime default) |
| Security-enabled build with `--security lite` on **both** peers | Password login, plaintext traffic, no fingerprint |
| Security-enabled build with `--security full` on **both** peers | Authenticated, encrypted transport |

To enable the module in a manual build, configure both peers with:

```sh
cmake --preset release -DWAYDISPLAY_ENABLE_SECURITY=ON -DWAYDISPLAY_REQUIRE_RUNTIME_TARGETS=ON
cmake --build --preset release --target waydisplay_server_wlroots waydisplay_client_sdl waydisplay_security_tool
```

Use the installed commands shown below, or the corresponding binaries in `build-release/` if you have not installed them. The Arch package already builds the security module.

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

The encrypted mode is now called `full`. The old spelling `--security required` still selects the same encrypted policy.

**1. Set up the server identity and password.** On the server, run these as the same Linux user who runs `waydisplay-server`:

```sh
waydisplay-security init
waydisplay-security set-password
waydisplay-security fingerprint
```

Save the printed fingerprint. If an identity already exists, reuse it rather than generating a new one.

**2. Start the server with full security:**

```sh
waydisplay-server --security full --listen-ipv4 192.168.1.50
```

**3. Trust the verified fingerprint on the client.** Obtain the fingerprint through a separate trusted channel, then replace `PASTE_FINGERPRINT_HERE` with its full value:

```sh
waydisplay-security trust 192.168.1.50:5000 PASTE_FINGERPRINT_HERE
```

**4. Connect with full security:**

```sh
waydisplay-client 192.168.1.50 --security full
```

Enter the WayDisplay password when prompted. Both endpoints must explicitly select `full`; a security-disabled build cannot use it and will not silently downgrade to plaintext.

If you change the server TCP port, use that same port in the server command, client command, and fingerprint trust entry. For example:

```sh
# Server
waydisplay-server --listen-ipv4 192.168.1.50 --tcp-port 5500 --security full
```

```sh
# Client (after verifying the server's fingerprint)
waydisplay-security trust 192.168.1.50:5500 PASTE_FINGERPRINT_HERE
waydisplay-client 192.168.1.50 5500 --security full
```

To change the WayDisplay password, run `waydisplay-security set-password` on the server, restart the server, and reconnect. The server fingerprint stays the same.

With `--security off`, traffic is unauthenticated and unencrypted, even when the binary contains the optional security module. Do not expose plaintext sessions directly to the public internet. Connected clients can interact with applications and files accessible to the server's Linux user. Encrypted transport does not isolate those applications.

See [secure runtime setup and troubleshooting](docs/security/runtime-configuration.md) and the [security model](SECURITY.md).

## Troubleshooting and reference

Use `-v` on either program for diagnostics, and `--help` for its available command-line options. If the server cannot initialize its renderer, try `--compositor-renderer pixman`. If video does not work, try `--video-mode off` on the client to use tiles.

- [Command-line options](docs/command-line.md)
- [Network deployment and firewall troubleshooting](docs/deployment.md)
- [Build requirements and tests](BUILDING.md)
- [Architecture](docs/architecture.md)
- [Security documentation](SECURITY.md)
