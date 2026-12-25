# Command-line options

Open a terminal to run these commands. See [Connect securely](../README.md#connect-securely) for the first connection.

## Addresses and ports

This example uses server TCP 5500, server UDP 5501 and client UDP 6500. Replace the example address with the server’s address. Save its verified fingerprint for `192.168.1.50:5500` before connecting in full mode.

```sh
waydisplay-server --listen-ipv4 192.168.1.50 --tcp-port 5500 --udp-port 5501 --security full
waydisplay-client 192.168.1.50 5500 6500 --security full
```

By default the server uses TCP and UDP 5000. The viewer tries local UDP 5000 regardless of the server port. If that default is busy the Linux viewer advertises a free local port. Supplying the third argument pins the local UDP port. The server advertises its own UDP port separately. See [firewall rules](deployment.md#ports-and-firewall-rules).

## Options on both programs

| Option | What it does |
| --- | --- |
| `--security lite` | Authenticate with a password on both endpoints. Requires the security module. No fingerprint or encryption. |
| `--security full` | Use authenticated encryption. Both programs need a security-enabled build. |
| `--security off` | Use plaintext. This is the default and is suitable only for trusted networks. |
| `-v` or `--verbose` | Show more details. The build sets which log levels are available. |
| `--help` | Show available options. |

## Server options

| Option | What it does |
| --- | --- |
| `--listen-ipv4 127.0.0.1` | Listen only on the same computer. The default, `0.0.0.0`, listens on every IPv4 interface. |
| `--tcp-port 5500` | Set the TCP listener and default UDP tile source. Use 0 for OS allocation. |
| `--udp-port 5501` | Override the server UDP tile source only. Use 0 to allocate a free port at startup. |
| `--launch-command 'konsole'` | Choose the app that opens on the server. Konsole is the default. |
| `--display-size 1280x720` | Set the initial size of the server’s virtual screen. |
| `--output-scale 1.25` | Make apps larger on the virtual screen. |
| `--compositor-renderer pixman` | Use software rendering. The default `auto` retries with Pixman if the GPU cannot create the initial headless output. Explicit `gles2` and `vulkan` requests fail on that error. |
| `--video-encoder software` | Encode video on the CPU. Use `nvenc` or `vaapi` to require that hardware backend, or `off` for tiles only. The default `auto` tries direct NVENC, direct VAAPI, NVENC upload, VAAPI upload and software in order for each codec. Use `nvenc-upload` to require CPU uploads for comparison. Explicit Pixman defaults to software. After a GPU output allocation failure, automatic encoding still tries hardware uploads before software. |

## Client options

| Option | What it does |
| --- | --- |
| `--display-size 1280x720` | Request a remote screen size. |
| `--tile-transport auto` | Prefer UDP, then fall back to TCP during negotiation. Choose `udp` to require UDP or `tcp` to skip UDP probes and the client UDP socket. Reconnect to renegotiate. |
| `--session-fps 30` | Set the session’s frame-rate ceiling. |
| `--link-cap-kib-per-sec 4096` | Limit the connection budget in KiB/s. |
| `--video-mode off` | Stream tiles only. `auto` switches when needed. `force` requests video after the initial tile frame when the connection supports it. |
| `--video-codec h264` | Request only H.264. Other choices are `h265`, `av1`, and `auto` (default, all available codecs). See [codec selection](protocol.md#automatic-video-codec-selection). |
| `--video-decoder software` | Decode video on the CPU. Other choices are `auto`, `vaapi`, and `off`. |
| `--no-audio` | Turn off remote sound. |
| `--no-vsync` | Present frames without waiting for the screen’s refresh. |
| `--password-fd N` | Read the lite or full password from an open file descriptor for automation. |

In automatic video mode, the default dirty-area thresholds are 30% to enter video and 15% to return to tiles. The policy also requires sustained activity and considers available bandwidth. [How streaming works](architecture.md#streaming)

In either viewer, **Ctrl+Alt+right-click** opens the menu for **Toggle taskbar**, **Switch window** and **Grab keyboard**. The Linux viewer also offers **Launch Default** and **Launch Application**. Commands run on the server as its Linux user and share the desktop's private D-Bus session by default. See [window switching and session isolation](../README.md#switch-windows-and-launch-applications).
