# WayDisplay for Windows x64

Extract the whole package to one folder. Keep `SDL3.dll` beside
`waydisplay-client.exe`. Double-click the executable to open the connection
dialog. The server runs on Linux.

1. Enter the IPv4 address of a protocol v4 server. **TCP port** and
   **Local UDP port** both default to **5000**. TCP names the server
   listener. UDP names the receive port on this computer. The viewer
   learns the server's UDP source port during setup.
2. Choose the security mode that matches the server.
3. Choose **Auto (prefer UDP)** for UDP with TCP fallback at connection
   time, **UDP only** to require a working UDP path or **TCP only** to skip
   UDP. The transport choice leaves the security setting unchanged.
4. Select fullscreen if desired, then **Connect**. Close the viewer with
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
This minimal build omits video codecs, hardware acceleration, audio, clipboard
sync, remote launch controls, the server and the provisioning utility.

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
statically link Zstandard 1.5.7 and OpenSSL 3.5.10. Rebuild for library
security updates. Retain the included licenses and corresponding source
when distributing. The Windows binaries are unsigned.
