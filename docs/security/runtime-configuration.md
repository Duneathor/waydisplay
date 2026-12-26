# Secure connections

Both computers need a build with secure mode enabled. The Arch package includes it. For other builds, see [Install from source](../../BUILDING.md).

## Password-only login

For [lite mode](../../README.md#password-only-connection), run `waydisplay-security set-password` as the server user. Skip identity initialization and trust setup. Restart the server with `--security lite` and run `waydisplay-client 192.168.1.50 --security lite` with your server address. The Linux viewer prompts once per session in the terminal. Auxiliary channels reuse the derived key.

Lite shares the full-mode password file. Restart the server after changing it. Captured proofs allow offline guessing and traffic remains readable and modifiable. Use a trusted network. The identity and fingerprint steps below apply to full mode.

## Set up or change the password

In a terminal on the server, run `waydisplay-security init` once to create its identity. If it says the identity already exists, run `waydisplay-security fingerprint` to read it. Run the commands as the same Linux user who runs the server.

Run `waydisplay-security set-password` to set or change the WayDisplay password. Type it twice. The terminal hides your typing. To apply a change, stop the server with **Ctrl+C**, start it again, then reconnect. A password change keeps the same fingerprint.

## Connect from the client

Follow the [secure connection example](../../README.md#connect-securely). Copy the fingerprint from the server terminal or get it through a separate trusted channel. Save it with `waydisplay-security trust` for the resolved IP address and TCP port. Start both programs with `--security full`.

For an IPv6 address, enclose the address in brackets and quote the endpoint in the shell. Replace the example fingerprint with the verified value.

```sh
waydisplay-security trust '[2001:db8::1]:5000' PASTE_FINGERPRINT_HERE
waydisplay-client 2001:db8::1 --security full
```

For a TCP listener other than 5000, set `--tcp-port` on the server, use that TCP port in the trust command and give it after the address in the Linux client command. Changing the server UDP source or viewer UDP destination requires no new pin. For a forwarded connection use the viewer's local TCP endpoint and the verified fingerprint of the remote WayDisplay server. [Port examples](../command-line.md#addresses-and-ports)

In the [Windows connection dialog](../../packaging/windows/README.md), select **Full (encrypted)** and paste the verified fingerprint. The portable viewer keeps it in memory for the current process. The Linux trust-store commands below apply to Linux clients.

## Manage trusted endpoints

Run these commands as the Linux user who runs the viewer. Each saved fingerprint belongs to one numeric IP address and TCP port. The list is local to that user and requires no network connection.

```sh
waydisplay-security trust-list
waydisplay-security trust-show 192.168.1.50:5000
waydisplay-security trust-show '[2001:db8::1]:5000'
```

`trust-list` prints one endpoint per line and prints nothing when the store is empty. Use the exact address and port from that list. `trust-show` prints the corresponding fingerprint.

To stop trusting an endpoint, remove its entry.

```sh
waydisplay-security trust-remove 192.168.1.50:5000
```

Removing an entry leaves other ports, the server identity and active sessions unchanged. The next full connection to that endpoint requires a verified fingerprint. For a planned key change, verify the new fingerprint independently and use `trust-replace`.

## Fix common errors

| What you see | What to do |
| --- | --- |
| `Invalid fingerprint format` | Paste the complete output of `waydisplay-security fingerprint`, including `mldsa65-sha384:`. |
| A pin is missing | Check that the address and port match those in the client command. Then save the verified fingerprint for that pair. |
| Fingerprint changed | Stop and verify the identity on the server. If the identity was deliberately replaced, use `waydisplay-security trust-replace ADDRESS:PORT OLD_PIN NEW_PIN` with the two verified values. |
| Lite server did not confirm the password | Check the server runs as the same user with the same configuration directory used for `set-password`. Restart it after any password change. Check both endpoints use `--security lite`. |
| Password rejected | Enter the WayDisplay password. If you forgot it, set a new one on the server and restart. |
| Full mode unavailable | Check that both binaries were built with `WAYDISPLAY_ENABLE_SECURITY=ON`. |

Run `waydisplay-security check-server` on the server and `waydisplay-security check-client ADDRESS:PORT` on the client to check local files. These commands do not start a network session. `renew` renews the local server certificate using the same identity key.

## Password entry and storage

The Linux viewer and `waydisplay-security set-password` read passwords from a foreground terminal with echo disabled. The viewer prompts once per connection. The provisioning tool prompts twice to confirm the new password. Keep passwords out of command arguments and environment variables.

Identity, password verifier, and trust files are stored under `~/.config/waydisplay/security/`, or under `$XDG_CONFIG_HOME/waydisplay/security/` if set. Keep them owned by the account running WayDisplay.
