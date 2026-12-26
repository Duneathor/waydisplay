# Linux command reference

```text
waydisplay-server [options]
waydisplay-client HOST [TCP_PORT [CLIENT_UDP_PORT]] [options]
```

Start the server first. The viewer accepts a hostname, an IPv4 address or an IPv6 address. Both endpoints must use the same protocol version and security mode. For a first connection, see [Quick start](../README.md#quick-start-default-connection) or [Connect securely](../README.md#connect-securely).

## Addresses and ports

This example sets three independent ports. Replace `192.168.1.50` with the server address and [save the verified fingerprint](security/runtime-configuration.md#connect-from-the-client) for its TCP endpoint before connecting.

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
| `-v` or `--verbose` | Show diagnostic messages up to the log level enabled at build time. |
| `--help` | Show available options. |

For `lite` and `full`, start the Linux viewer in a terminal. It prompts once per connection and hides the password as you type.

## Server options

| Option | What it does |
| --- | --- |
| `--listen-ipv4 127.0.0.1` | Listen only on the same computer. The default, `0.0.0.0`, listens on every IPv4 interface. |
| `--listen-ipv6 ::1` | Listen on IPv6 only. Use an assigned IPv6 address for remote access. See [address selection](deployment.md#find-the-server-address). |
| `--tcp-port 5500` | Set the TCP listener and default UDP tile source. Use 0 for OS allocation. |
| `--udp-port 5501` | Override the server UDP tile source only. Use 0 to allocate a free port at startup. |
| `--launch-command 'konsole'` | Choose the app that opens on the server. Konsole is the default. |
| `--display-size 1280x720` | Set the initial size of the server’s virtual screen. |
| `--output-scale 1.25` | Make apps larger on the virtual screen. |
| `--compositor-renderer pixman` | Render on the CPU. Other choices are `auto` (default), `gles2` and `vulkan`. |
| `--video-encoder software` | Encode on the CPU. Other choices are `auto` (default), `nvenc`, `nvenc-upload`, `vaapi` and `off` (tiles only). |

### Renderer and encoder selection

If the GPU cannot create the initial headless output, `auto` retries with Pixman. Explicit `gles2` and `vulkan` requests fail in that case.

For each codec, the automatic encoder tries direct NVENC, direct VAAPI, NVENC upload, VAAPI upload and software, in that order. Selecting Pixman explicitly defaults to software encoding. After an automatic renderer fallback, the encoder can still try hardware uploads. Use `nvenc-upload` to [compare uploads with direct GPU input](hardware-acceptance.md#check-nvidia-encoding).

### Keyboard layout

The server uses the XKB configuration from its environment. If `XKB_DEFAULT_LAYOUT` is unset, the layout defaults to `us`. For a standard US keyboard, you can usually omit all three options.

| Option | Purpose |
| --- | --- |
| `--keyboard-layout us,de` | Select US and German keymaps. The first layout is active initially. |
| `--keyboard-variant 'intl,'` | Choose US International for the first layout. The empty second entry keeps the standard German variant. |
| `--keyboard-options grp:alt_shift_toggle` | Switch layouts with **Alt+Shift**. Other XKB options can remap modifier keys. |

For US International alone, run `waydisplay-server --keyboard-layout us --keyboard-variant intl`. To switch between standard US and German layouts, run `waydisplay-server --keyboard-layout us,de --keyboard-options grp:alt_shift_toggle`.

## Client options

| Option | What it does |
| --- | --- |
| `--display-size 1280x720` | Request a remote screen size. |
| `--tile-transport auto` | Prefer UDP, then fall back to TCP during negotiation. Choose `udp` to require UDP or `tcp` to skip UDP probes and the client UDP socket. Reconnect to renegotiate. |
| `--session-fps 30` | Set the session’s frame-rate ceiling. |
| `--link 4096` | Cap the estimated link budget at 4,096 KiB/s. The argument must be a positive integer. |
| `--video-mode off` | Stream tiles only. `auto` switches when needed. `force` requests video after the initial tile frame when the connection supports it. |
| `--video-codec h264` | Request only H.264. Other choices are `h265`, `av1`, and `auto` (default, all available codecs). See [codec selection](protocol.md#automatic-video-codec-selection). |
| `--video-decoder software` | Decode video on the CPU. Other choices are `auto`, `vaapi`, and `off`. |
| `--audio auto` | Request audio when the estimated budget reaches 1 MB/s (default). |
| `--audio on` | Request audio even below 1 MB/s. |
| `--audio none` | Disable audio negotiation and playback. |
| `--no-vsync` | Present frames without waiting for the screen’s refresh. |

In automatic video mode, the default thresholds for changed screen area are 30% to enter video and 15% to return to tiles. The [streaming policy](architecture.md#streaming) also considers sustained activity and bandwidth.

### Audio on slow connections

The server decides whether to enable audio during setup, after applying `--link`. With `--audio auto`, an estimate below **1,000,000 bytes/s** disables an otherwise eligible audio stream. Both peers report the decision. Reconnect to reevaluate audio after the link improves.

```sh
waydisplay-client workstation --link 512
waydisplay-client workstation --link 512 --audio on
```

The first command skips audio to conserve bandwidth. The second requests audio at the same cap. Audio still requires Opus, working audio devices and enough bandwidth for the minimum bitrate. The cap guides stream scheduling. It does not limit all network traffic. See [TCP rate estimation](protocol.md#link-budget-and-audio).

## Viewer menu and clipboard

Hold **Ctrl+Alt** and right-click inside the viewer to open the menu. Use **Toggle taskbar**, **Switch window** and **Grab keyboard** to manage the remote desktop. Both viewers support [launching applications](../README.md#switch-windows-and-launch-applications). The Linux viewer also supports text composition and live statistics.

- **Compose text** uses the local input method. Press **Enter** to replace the remote clipboard with up to 255 UTF-8 bytes and send **Ctrl+V**, or **Escape** to cancel. The target application must accept **Ctrl+V**. The prompt font can display only a limited set of characters. Physical keys still use the server’s XKB map.
- **Toggle stats** shows or hides transport, screen dimensions, initial probe RTT, frame rate, tile, video and audio throughput, repairs and input-to-presentation latency. Latency requires matched input and presentation samples. The overlay starts hidden and requires a build with [statistics enabled](architecture.md#transport-and-presentation-diagnostics).

The Linux clipboard transfers UTF-8 text and PNG images in either direction. PNG takes precedence when both formats are available. The encoded image must fit in 1 MiB. WayDisplay checks PNG framing and forwards the original bytes without rescaling. The primary selection supports text only. Copying a file in a file manager does not send its contents to the other computer. Use `scp` or another file transfer tool over a separate connection.
