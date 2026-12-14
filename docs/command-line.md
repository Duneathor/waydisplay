# Command-line options

Open a terminal to run these commands. See [Connect securely](../README.md#connect-securely) for the first connection.

## Addresses and ports

This example uses TCP port 5500 and client UDP port 6500. Replace the example address with the server’s address. Save its verified fingerprint for `192.168.1.50:5500` before connecting in full mode.

```sh
waydisplay-server --listen-ipv4 192.168.1.50 --tcp-port 5500 --security full
waydisplay-client 192.168.1.50 5500 6500 --security full
```

The server uses TCP port 5000 by default. The client uses UDP port 6000 by default. When setting the client UDP port, give the server TCP port first.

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
| `--tcp-port 5500` | Set the server’s TCP port. |
| `--launch-command 'konsole'` | Choose the app that opens on the server. Konsole is the default. |
| `--display-size 1280x720` | Set the initial size of the server’s virtual screen. |
| `--output-scale 1.25` | Make apps larger on the virtual screen. |
| `--compositor-renderer pixman` | Use software rendering. Other choices are `auto`, `gles2`, and `vulkan`. |
| `--video-encoder software` | Encode video on the CPU. Other choices are `auto`, `vaapi` for supported hardware, and `off` for tiles only. |

## Client options

| Option | What it does |
| --- | --- |
| `--display-size 1280x720` | Request a remote screen size. |
| `--session-fps 30` | Set the session’s frame-rate ceiling. |
| `--link-cap-kib-per-sec 4096` | Limit the connection budget in KiB/s. |
| `--video-mode off` | Stream tiles only. `auto` switches when needed. `force` requests video after the initial tile frame when the connection supports it. |
| `--video-codec h264` | Request H.264. Other choices are `h265` (default), `av1`, and `auto` (H.264 or H.265). |
| `--video-decoder software` | Decode video on the CPU. Other choices are `auto`, `vaapi`, and `off`. |
| `--no-audio` | Turn off remote sound. |
| `--no-vsync` | Present frames without waiting for the screen’s refresh. |
| `--password-fd N` | Read the lite or full password from an open file descriptor for automation. |

In automatic video mode, the default dirty-area thresholds are 30% to enter video and 15% to return to tiles. The policy also requires sustained activity and considers available bandwidth. [How streaming works](architecture.md#streaming)

Inside a connected viewer, press **Ctrl+Alt+right-click** for **Launch Default** or **Launch Application**. Commands run on the server as its Linux user.
