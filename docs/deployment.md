# Ubuntu headless server and RHEL 9 client deployment

## Trust boundary

WayDisplay accepts remote keyboard, pointer, clipboard and application launch
requests under the server user's identity. It has no peer authentication or
transport encryption. Session tokens correlate transport channels; they are
not credentials. Deploy only on a trusted private network or authenticated,
encrypted VPN. Do not expose the server to the internet or untrusted peers.
See [the security model](../SECURITY.md).

Run the server as a dedicated unprivileged user with access only to the
applications and data it needs. Restrict inbound TCP to the approved client
addresses or VPN subnet. Bind to the specific trusted interface using
`--listen-ipv4` rather than relying on the default `0.0.0.0`. The server
listens on TCP 5000 by default and opens a UDP sender on a dynamically assigned
port; the client listens on UDP 6000 by default. Allow server-to-client UDP
on that client port only from the approved server. Use the actual addresses
and ports selected in startup diagnostics when configuring host firewalls.
A TCP-only tunnel does not carry the UDP tile stream.

## Server: Ubuntu 24.04 without hardware 3D

Build/install the matching Ubuntu package using
[the Ubuntu packaging instructions](../packaging/ubuntu/README.md). Run within
a normal user session with `XDG_RUNTIME_DIR` available. For example, replace
`SERVER_PRIVATE_IP` with the address assigned to the trusted interface:

```sh
waydisplay-server --listen-ipv4 SERVER_PRIVATE_IP --compositor-renderer pixman
```

Explicit Pixman avoids EGL and Vulkan discovery for compositing. Automatic
video encoder policy selects software with Pixman; explicit VAAPI remains a
separate choice. Auto compositor selection may print failed hardware probes
before successfully initializing Pixman. The server is ready when it reports
`server ready`, not when the first GPU probe completes. The ready line shows
listener endpoints, output resolution, actual compositor renderer and encoder
policy. Codec negotiation occurs when the client connects. It does not assert
that the launched GUI or lazy Xwayland has finished starting.

For detailed investigation append `-v`. With Pixman, Xwayland requests its
software rendering path, but runtime verification is separate. Use the
[Xwayland validation fixture](xwayland-validation.md) to check popup focus,
geometry, resize recovery and the DRI3 policy. Do not assume a Java-specific
workaround is necessary for every rendering problem.

## Client: RHEL 9.9

Build and install the main RPM using the
[RHEL packaging instructions](../packaging/rhel/README.md). The RPM includes
private SDL3 and FFmpeg libraries, but relies on the host for the Vulkan ICD,
X11/Xwayland, system audio libraries and kernel support. No EPEL or RPM Fusion
repositories should be necessary on the workstation for bundled libraries.

The RPM intentionally installs a system-wide io_uring policy. Obtain host
administrator approval before installation. Verify the effective value:

```sh
sysctl kernel.io_uring_disabled
ldd /opt/waydisplay/bin/waydisplay-client
```

`kernel.io_uring_disabled=0` permits unprivileged users to create rings.
Administrators can impose a stricter host policy using a later-sorting
`/etc/sysctl.d` file; such a policy may prevent WayDisplay from running.
Do not run the client as root to bypass the restriction. Removing the RPM
removes its vendor configuration but does not reset the live kernel value.
See the RHEL packaging instructions for bundled library update and source
redistribution requirements.

## Acceptance checks

First test the tile stream without video negotiation, then force each
software codec (use the server's actual private address):

```sh
waydisplay-client SERVER_PRIVATE_IP -v --video-mode off
waydisplay-client SERVER_PRIVATE_IP -v --video-mode force --video-codec h264 --video-decoder software
waydisplay-client SERVER_PRIVATE_IP -v --video-mode force --video-codec h265 --video-decoder software
```

Verify colors and fonts, native Wayland and Xwayland menu clicks after focus
changes, Ctrl+Alt+right-click resize recovery, clipboard, mouse and keyboard
input, and Opus audio playback. Observe negotiation and actual stream mode
changes in the logs. The clean-runtime RPM stage validates package integrity,
loader resolution and decoder fixtures, not these interactive behaviors.
Forcing video still requires successful initial tile bootstrap and recovery.
Use `--video-mode auto` for normal operation after validation.

Stop the server with Ctrl+C (SIGINT) or SIGTERM. A `server stopping` message
means the event loop has exited or startup was interrupted and cleanup is
underway; `server stopped` means normal shutdown and destruction completed.
