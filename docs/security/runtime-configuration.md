# Secure connections

Both computers need a build with secure mode enabled. The Arch package includes it. For other builds, see [Install from source](../../BUILDING.md).

## Password-only login

For [lite mode](../../README.md#password-only-connection), run `waydisplay-security set-password` as the server user. Skip identity initialization and trust setup. Restart the server with `--security lite` and run `waydisplay-client 192.168.1.50 --security lite` with your server address. The client prompts once per session. Auxiliary channels reuse the derived key. Automation can supply `--password-fd N`.

Lite shares the full-mode password file. Restart the server after changing it. Captured proofs allow offline guessing and traffic remains readable and modifiable. Use a trusted network. The identity and fingerprint steps below apply to full mode.

## Set up or change the password

In a terminal on the server, run `waydisplay-security init` once to create its identity. If it says the identity already exists, run `waydisplay-security fingerprint` to read it. Run the commands as the same Linux user who runs the server.

Run `waydisplay-security set-password` to set or change the WayDisplay password. Type it twice. The terminal hides your typing. To apply a change, stop the server with **Ctrl+C**, start it again, then reconnect. A password change keeps the same fingerprint.

## Connect from the client

Follow the [secure connection example](../../README.md#connect-securely). Copy the fingerprint from the server terminal or get it through a separate trusted channel. Save it with `waydisplay-security trust` for the exact resolved IP address and TCP port (for IPv6 use `[2001:db8::1]:5000`) you will use, then start both programs with `--security full`.

For a TCP listener other than 5000, set `--tcp-port` on the server, use that TCP port in the trust command and give it after the address in the Linux client command. Changing the server UDP source or viewer UDP destination requires no new pin. For a forwarded connection use the viewer's local TCP endpoint and the verified fingerprint of the remote WayDisplay server. [Port examples](../command-line.md#addresses-and-ports)

In the [Windows connection dialog](../../packaging/windows/README.md), select **Full (encrypted)** and paste the verified fingerprint. The portable viewer keeps it in memory for the current process. The Linux trust-store commands below apply to Linux clients.

## Fix common errors

| What you see | What to do |
| --- | --- |
| `Invalid fingerprint format` | Paste the complete output of `waydisplay-security fingerprint`, including `mldsa65-sha384:`. |
| A pin is missing | Check that the address and port match those in the client command. Then save the verified fingerprint for that pair. |
| Fingerprint changed | Stop and verify the identity on the server. If the identity was deliberately replaced, use `waydisplay-security trust-replace ADDRESS:PORT OLD_PIN NEW_PIN` with the two verified values. |
| Lite server did not confirm the password | Check the server runs as the same user with the same configuration directory used for `set-password`. Restart it after any password change. Check both endpoints use `--security lite`. |
| Password rejected | Enter the WayDisplay password. If you forgot it, set a new one on the server and restart. |
| Full mode unavailable | Check that both binaries were built with `WAYDISPLAY_ENABLE_SECURITY=ON`. |

Run `waydisplay-security check-server` on the server and `waydisplay-security check-client ADDRESS:PORT` on the client to check local files. These commands do not start a network session. `trust-show ADDRESS:PORT` prints the saved fingerprint. `renew` renews the local server certificate using the same identity key.

For automation, `set-password --password-fd N` and the client’s `--password-fd N` read exact password bytes from an open non-terminal file descriptor through end of file. Keep passwords out of command arguments and environment variables.

Identity, password verifier, and trust files are stored under `~/.config/waydisplay/security/`, or under `$XDG_CONFIG_HOME/waydisplay/security/` if set. Keep them owned by the account running WayDisplay.
