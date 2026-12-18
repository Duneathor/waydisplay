# WayDisplay

WayDisplay runs Linux applications on a **server** and displays them in an SDL3 viewer on a Linux or Windows **client**. The client sends keyboard and mouse input back to the server. On Linux you can also run both programs on the same computer.

WayDisplay uses a wlroots-based headless compositor, TCP for control, and UDP for display traffic. It supports tile streaming and optional H.264, H.265/HEVC, or AV1 video, with audio when the required dependencies are available.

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

Start the server:

```sh
waydisplay-server
```

On the client, connect to the **server's IPv4 address** (the address below is an example):

```sh
waydisplay-client 192.168.1.50
```

This uses the defaults:

| Setting | Default |
| --- | --- |
| Server listen address | `0.0.0.0` (all IPv4 interfaces) |
| Server TCP port | `5000` |
| Client local UDP port | `6000` |
| Security | `off` (plaintext) |
| Client video mode | `auto` (switches between tiles and video when supported) |
| Client preferred video codec | `h265` (HEVC) |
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

To launch a different default application on the server, use `--launch-command`, for example:

```sh
waydisplay-server --launch-command 'foot'
```

Within the viewer, **Ctrl+Alt+right-click** opens the menu to launch the default or another application on the server.

## Change ports

The server's TCP control port is `5000` by default. For example, to use TCP port **5500**:

**Server:**

```sh
waydisplay-server --tcp-port 5500
```

**Client:**

```sh
waydisplay-client 192.168.1.50 5500
```

The client also listens on a local UDP port (`6000` by default). To change it to **6500**, provide the TCP port first, then the client UDP port:

```sh
waydisplay-client 192.168.1.50 5500 6500
```

The third positional argument is the **client's local UDP port**, not the server's UDP port. The server chooses its own UDP port at startup and reports it in its ready message. If you use a firewall, allow the client to reach the server's TCP port and allow the necessary UDP traffic between the hosts.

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

The client chooses which encoded video codecs it accepts using `--video-codec`. The default is `h265`; encoded video is used when the selected streaming mode and available encoder/decoder permit it.

| Client option | Behavior |
| --- | --- |
| `--video-codec h265` | Request H.265/HEVC (default) |
| `--video-codec h264` | Request H.264 |
| `--video-codec av1` | Request AV1 |
| `--video-codec auto` | Accept H.264 or H.265; **does not include AV1** |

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

The server controls the encoder **backend**, not the codec selection, using `--video-encoder`:

```sh
waydisplay-server --video-encoder software
waydisplay-server --video-encoder vaapi
waydisplay-server --video-encoder off
```

These are alternative server commands, not commands to run together. `auto` is the default backend; `software` requests CPU encoding, `vaapi` requests supported hardware encoding, and `off` disables encoded video. On the client, `--video-decoder software` requests CPU decoding. H.264/H.265/AV1 availability depends on the codecs and backends present in both builds and at runtime.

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

**Security boundary:** With `--security off`, traffic is not authenticated or encrypted, even when the binary contains the optional security module. Do not expose plaintext sessions directly to the public internet. Connected clients can interact with applications and files accessible to the server's Linux user; encrypted transport does not isolate those applications.

See [secure runtime setup and troubleshooting](docs/security/runtime-configuration.md) and the [security model](SECURITY.md).

## Troubleshooting and reference

Use `-v` on either program for diagnostics, and `--help` for its available command-line options. If the server cannot initialize its renderer, try `--compositor-renderer pixman`. If video does not work, try `--video-mode off` on the client to use tiles.

- [Command-line options](docs/command-line.md)
- [Network deployment and firewall troubleshooting](docs/deployment.md)
- [Build requirements and tests](BUILDING.md)
- [Architecture](docs/architecture.md)
- [Security documentation](SECURITY.md)
