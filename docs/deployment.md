# Connect two computers

Run the server on Linux and the viewer on Linux or [Windows](../packaging/windows/README.md). Use [full security](../README.md#connect-securely) for authenticated encryption. Choose the same security mode on both endpoints. Protocol v6 supports UDP and TCP tiles in all three modes.

## Find the server address

On the server, run `ip -4 -brief addr show scope global`. For an entry such as `192.168.1.50/24`, enter `192.168.1.50` in the viewer. For a VPN, use the server’s VPN address. The default listener covers all IPv4 interfaces. Use `--listen-ipv4 ADDRESS` to restrict it to one interface address.

The Linux viewer resolves a hostname once per connection and uses the same address for all channels. It prefers IPv4 when a name has both IPv4 and IPv6 records. If the server listens only on IPv6, enter its IPv6 address directly.

To test IPv6 locally, run these commands in separate terminals.

```sh
waydisplay-server --listen-ipv6 ::1
waydisplay-client ::1
```

For remote access, replace `::1` with an assigned IPv6 address. The wildcard `::` exposes all IPv6 interfaces. The server listens on one address family at a time. Scoped link-local addresses are unsupported.

Full mode pins the resolved address and TCP port. If DNS starts resolving to a different address, verify the fingerprint independently before [saving a pin](security/runtime-configuration.md#connect-from-the-client) for the new endpoint.

## Ports and firewall rules

Allow only the intended peers. TCP and UDP use separate firewall rules even when their port numbers match.

| Traffic | Source | Destination |
| --- | --- | --- |
| Control, input, selection and optional media channels | Client TCP connections | Server TCP 5000 |
| UDP throughput probe and tiles | Server UDP 5000 | Viewer UDP 5000 by default |
| Optional path MTU probe | Temporary server UDP port | Same viewer UDP port |
| Full-mode UDP path validation | Server challenge and viewer reply | Each offered UDP endpoint and its return path |

The server announces its main UDP source port in the configuration. A rule restricting the server source to UDP 5000 can block the separate MTU probe. The main path can still work with a conservative payload size. The MTU probe never needs a second fixed viewer port.

- **Server.** `--tcp-port 5500` moves the TCP listener and main UDP sender to 5500. To choose a separate source, use `--udp-port 5501`. A value of zero requests an OS-assigned port for that socket. Check `tcp=` and `udp_sender=` in the `server ready` line. The server binds both sockets at startup, even for TCP-only viewers.
- **Linux viewer.** The two optional numbers after the address are the server TCP port and the viewer's local UDP port. If the local default is busy, Linux chooses a free port before the handshake. This commonly happens on a single machine. To require a predictable destination for firewall rules, choose a free port explicitly, for example `waydisplay-client 192.168.1.50 5000 6500 --tile-transport udp`.
- **Windows viewer.** Enter the listener port in **TCP port** and the viewer's own receive port in **Local UDP port**. If UDP 5000 is occupied, choose another free local port or use **TCP only**.

## TCP-only connections

Auto prefers UDP and selects TCP if UDP setup fails. A TCP-only connection needs just the server TCP listener through the firewall. For an authorized SSH local forward use the forwarded TCP port and `127.0.0.1` in the viewer. Select **TCP only** or `--tile-transport tcp` to skip probes. A local TCP forward cannot forward UDP, even on the same port number. With full security, verify the actual WayDisplay server fingerprint for the address and TCP port used by the viewer.

## If the connection fails

1. Wait for `server ready`. A TCP or UDP bind failure means that socket could not start. Check local listeners with `ss -lntu` and choose an available port. Run the server under a normal Linux login with a user runtime directory.
2. Check the server address, TCP port, protocol version and security mode. Authentication errors end the connection. See [security troubleshooting](security/runtime-configuration.md).
3. Enable `-v` or **Write log**. Check for `selected=udp` or `selected=tcp`. If UDP stops working after setup, reconnect to renegotiate. Try TCP only to isolate UDP delivery problems.
4. If the viewer is blank, check that the launched app is installed. Konsole is the default. Try another app with `--launch-command`, software capture with `--compositor-renderer pixman`, or tiles only with `--video-mode off` on Linux.
5. A message ending in `using nonblocking sockets` describes the I/O backend. It can appear with either transport. Only [ring-specific benchmarks](security/benchmarks.md) require a working io_uring backend.

See the [command-line examples](command-line.md#addresses-and-ports) for independent overrides.

## Keyboard warnings at startup

Use `waydisplay-server -v` to inspect Xwayland keyboard and window diagnostics. X11 can represent only keycodes up to 255. The default log omits nonfatal `xkbcomp` reports about clipping higher keycodes and duplicate Hyper or ScrollLock modifiers. It still shows unexpected keyboard diagnostics and failures to create an XKB context. See [keyboard options](command-line.md#keyboard-layout) to change the layout.

An X11 client can destroy a window while the window manager still has requests in flight. In verbose mode these can appear as `xcb error` with `code Window` (BadWindow) and the same window ID on several lines. The default log filters these messages for common window management operations. If a window fails to appear or stops responding, reproduce with `-v` and save the surrounding log lines, including the window ID.

## Applications opening on another desktop

By default the server launches `/usr/bin/dbus-daemon` for its applications with the virtual display environment. Start applications from the remote terminal or the Linux viewer's launch menu. If a program returns immediately, try `gedit --standalone` for gedit or check whether the application uses its own single-instance mechanism. A separate SSH shell does not automatically join the WayDisplay session.

Use `waydisplay-server -v` to see `private application D-Bus ready` and diagnostics from the private daemon and services it activates, including desktop portals. By default the server hides their stderr. WayDisplay still reports bus startup failures, and directly launched applications keep their usual output.

If the private bus fails to start, the server cannot launch the application. Install the distribution's dbus-daemon package or explicitly choose `WAYDISPLAY_SESSION_BUS=host` before starting WayDisplay to inherit the login bus. Desktop portals, keyrings and other login services may behave differently on the private bus. The server's own audio and display setup retains its original environment.
