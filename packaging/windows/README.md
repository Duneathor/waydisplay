# WayDisplay for Windows x64

Extract the whole package to one folder. Keep all four DLLs beside
`waydisplay-client.exe`. Double-click the executable to open the connection
dialog. The server runs on Linux.

1. Enter the IPv4 address of a protocol v6 server. **TCP port** and
   **Local UDP port** both default to **5000**. TCP names the server
   listener. UDP names the receive port on this computer. The viewer
   learns the server's UDP source port during setup.
2. Choose the security mode that matches the server.
3. Choose **Auto (prefer UDP)** for UDP with TCP fallback at connection
   time, **UDP only** to require a working UDP path or **TCP only** to skip
   UDP. The transport choice leaves the security setting unchanged.
4. Leave **Video mode** and **Video codec** on **Auto** for normal use.
   **Disabled** keeps the viewer on tiles. **Force video** requests video
   after the first tiles are presented. The server must support the chosen
   codec. If no common codec is available the session uses tiles.
5. Select fullscreen if desired, then **Connect**. Close the viewer with
   Alt+F4.

Resizing or maximizing the viewer changes the remote desktop resolution.
The viewer scales the image while you drag. Once the window size has been
stable for 150 ms, it requests the new pixel dimensions over the control
connection. Fullscreen uses the same behavior. For displays larger than
4096×2160, the viewer requests the largest resolution that fits within
both limits while preserving the aspect ratio.

| Mode | Settings and protection |
| --- | --- |
| Off | The default. No authentication or encryption. Use only on a trusted network or VPN. |
| Lite | Enter the server password. Mutual password proof leaves traffic unencrypted and subject to modification. Captured proofs permit offline guessing. |
| Full | Enter the password and paste the entire `mldsa65-sha384:` fingerprint from `waydisplay-security fingerprint` on the server. Obtain it through a trusted channel. This mode authenticates and encrypts TCP and UDP. |

Passwords and fingerprints are not saved to disk by the client. Full mode
verifies the server before sending credentials. Failed authentication never
selects a weaker mode. Check the server address, port, mode and fingerprint
before retrying. Provision passwords and identities on Linux.

For a plaintext connection on the default ports, run
`waydisplay-client.exe 192.168.1.50` with the server address. Use the dialog
for security settings. The client supports software XRGB tiles, Zstandard,
keyboard, mouse and scroll input. It uses Winsock and SDL3 CPU surfaces.
This build omits hardware acceleration, audio, clipboard
sync, remote launch controls, the server and the provisioning utility.

## Window switching

On an updated server, click a taskbar button to focus or restore a window. Click
the active button to minimize it. **Ctrl+Alt+right-click** opens the desktop menu.
Use **Toggle taskbar** to hide or show the bar and **Switch window** to change
focus. Choose **Grab keyboard** to pass Alt+Tab and Alt+Shift+Tab to WayDisplay
where Windows allows it. **Release keyboard** undoes this setting.

## Software video

The viewer decodes H.264, H.265 (HEVC) and AV1 on the CPU. FFmpeg uses
dav1d for AV1. The extra video connection uses the same TCP port and
security mode as the session. The tile transport selector only controls
tiles. No additional SSH forward or local codec installation is needed.

To test an NVIDIA server over an existing TCP tunnel on port 5000, choose
**TCP only**, **Force video** and **H.264** in the dialog. For a trusted,
unauthenticated test session the command-line equivalent is

```powershell
.\waydisplay-client.exe 127.0.0.1 --tile-transport tcp --video-mode force --video-codec h264
```

Address-mode options are `--tile-transport auto|udp|tcp`,
`--video-mode auto|off|force` and `--video-codec auto|h264|h265|av1`.
Use the dialog for Lite or Full security. A server-side encoder probe
only reports capabilities. Look for `Presented first software video frame`
in the viewer log to verify playback.

## Connection diagnostics

Check **Write log** before selecting **Connect** to append stdout and stderr
to `waydisplay-client.log` in the process working directory. For a shortcut,
this is its **Start in** folder. In PowerShell, running the executable without
arguments opens the dialog and uses the current folder. Choose a writable
location. The checkbox defaults to off and keeps its state for retries until
you quit. Each logged attempt starts with a UTC timestamp. The log includes
addresses and ports. Review it before sharing.

The log shows the selected tile transport and first presentation. After
resizing, compare `Requested display` with `Applied server display` to
confirm the server changed resolution.

With an
authorized SSH local forward to server TCP port 5000, enter `127.0.0.1` and
choose **TCP only** to skip the UDP probe delay. OpenSSH local forwarding
carries TCP. One forwarded TCP port covers all channels in TCP-only mode.
Auto waits for probe results before switching to TCP. Reconnect if the UDP
path stops working mid-session.

For UDP, allow incoming datagrams from the server to **Local UDP port**.
If that port is occupied, select another free port. The server normally
sends tiles from the same number as its TCP listener. A separate temporary
source port is used for path MTU checks. The log records the negotiated
transport and the UDP source port when UDP is selected.

## Build from the repository root

### MSVC with Windows containers

Use Docker in Windows-container mode on a host compatible with Windows
Server Core LTSC 2022. Allow enough disk space for Visual Studio Build Tools
and the Windows SDK. Run in PowerShell.

```powershell
.\packaging\windows\build.ps1
```

The script builds `packaging/windows/Dockerfile`, copies the package from
the artifacts stage to `out/windows-msvc` and runs the client help command
on the host. The container compiles the GUI. Run the viewer on a desktop.

### Cross-build with Linux containers

```sh
docker buildx build -f packaging/windows/Dockerfile.mingw --target artifacts --output type=local,dest=./out/windows .
```

Both builds use a separate CMake project to exclude Linux runtime and
server dependencies. They include the official SDL 3.4.2 x64 DLL and
statically link Zstandard 1.5.7 and OpenSSL 3.5.10. Both build FFmpeg
8.1.4 as shared libraries with dav1d 1.5.3. The MSVC build uses MSYS2
UCRT64 for the codec DLLs and the Visual Studio toolchain for the viewer.
The ZIP includes FFmpeg's LGPL 2.1 license, the dav1d license and the
corresponding source archives and build script in `sources/`. Run
`bash build-codecs.sh /path/to/output` from that directory with the
dependencies in `Dockerfile.mingw` to rebuild the replaceable DLLs. Rebuild for library
security updates. Retain the included licenses and corresponding source
when distributing. The Windows binaries are unsigned.
