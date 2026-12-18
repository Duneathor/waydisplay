# WayDisplay for Windows x64

Extract the whole package to one folder. Keep `SDL3.dll` beside
`waydisplay-client.exe`. Double-click the executable to open the connection
dialog. The server runs on Linux.

1. Enter the server IPv4 address. The defaults are TCP 5000 on the server
   and UDP 6000 on the Windows computer. Allow inbound UDP from the server
   on the selected port in Windows Firewall if necessary.
2. Choose the security mode that matches the server.
3. Select fullscreen if desired, then **Connect**. Close the viewer with
   Alt+F4. Resizing the window scales the server image locally.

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
