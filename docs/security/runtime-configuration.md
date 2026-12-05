# Runtime policy, provisioning and production integration

## Build and runtime status

The generic CMake default is `WAYDISPLAY_ENABLE_SECURITY=OFF`. Arch enables the
backend with OpenSSL >=3.5 in both package build trees. Ubuntu and RHEL recipes
are unchanged. The management utility and security documentation are installed
through the normal CMake install rules. No secrets are generated or copied by
package installation.

| Runtime policy | Backend absent | Backend built |
| --- | --- | --- |
| omitted (configured default off) | Plaintext | Plaintext |
| `--security off` | Plaintext | Plaintext |
| `--security required` | Explicit startup error | Authenticated TLS and UDP |
| `--security auto`, repeated policy, missing value | CLI error | CLI error |

`WD_SECURITY_DEFAULT_REQUIRED` sets the runtime default. Its shipped value is
off. In required mode, the server loads its provisioned identity and verifier
before starting the listener. The client loads the pin for the exact endpoint
before obtaining its password and dialing. Any failure ends the attempt. Both
endpoints must select the same policy.

The server readiness line and the client connection notice identify plaintext
as unauthenticated and unencrypted even with quiet diagnostics. Only use it
on localhost, a trusted private network, or an authenticated encrypted VPN.

## Provisioning (local only)

Run as the actual user who will eventually own the server or client. Do not
run the management utility under a different UID to provision another account.
The existing protected storage root is `$XDG_CONFIG_HOME/waydisplay/security`
(or `$HOME/.config/waydisplay/security` when XDG_CONFIG_HOME is unset).

On the server:

```sh
waydisplay-security init
waydisplay-security set-password
waydisplay-security fingerprint
waydisplay-security check-server
```

The password prompt disables echo; automated provisioning may use an already
open non-terminal descriptor with `set-password --password-fd N`. The descriptor
contains the exact password bytes up to EOF, not a line-terminated record.
Do not put actual passwords into command lines or environment variables.
The server stores an Argon2id verifier, not the password.

Transfer the fingerprint over an independent authenticated channel. On the
client, substitute the actual IPv4 address, TCP port and trusted fingerprint:

```sh
waydisplay-security trust 192.0.2.1:5000 FINGERPRINT
waydisplay-security trust-show 192.0.2.1:5000
waydisplay-security check-client 192.0.2.1:5000
```

`check-server` validates the existing local private key, certificate, verifier,
provider algorithms and server TLS context. `check-client` validates a stored
pin for the exact endpoint, provider algorithms and control TLS configuration.
Both checks are read-only: they neither generate missing files nor repair unsafe
permissions. They do not open sockets or prove reachability, peer identity,
password correctness, authenticated admission or production encryption. Run both peers with
`--security required` to start an authenticated session.

Use `renew` to renew the server certificate with its existing key and pin;
use `trust-replace IPV4:PORT OLD_PIN NEW_PIN` only after independently verifying
a deliberate identity replacement. Never learn a trust pin from an unverified
connection. Local identity, trust and verifier files must retain the ownership
and permission requirements implemented by the storage module.

## Runtime architecture

`wd_security_runtime` owns the cryptographic backend, server identity and TLS
profile, authentication workers or client endpoint pin. Runtime resources
outlive the session registry and its connection owners. Provisioning changes
require runtime reconstruction.

`wd_secure_admission` accepts bounded nonblocking TCP candidates and routes
them by the negotiated TLS ALPN. The session registry commits authenticated
controls and auxiliaries that have verified binding to the control generation
captured at accept. `wd_secure_connect` owns client
connection attempts, validates the configured endpoint before password acquisition,
and transfers credentials through protected memory. The TLS control owner verifies
the server pin before transmitting authentication. Cancellation of a candidate
must not retire a committed session.

`wd_secure_control_dispatch` resolves the current generation for every operation.
Synchronous callbacks borrow message storage and must not reenter the registry.
Deferred application work carries the generation. Negotiation stages hello,
link probes and configuration; probe responses must match the outstanding request.
`wd_secure_server_loop_turn` combines admission, control, deadlines and wakeups.
`wd_secure_connect_turn` services client connection attempts and cancellation.

The production TCP sender queues support descriptor-free, generation-bound TLS
submission using `wd_secure_control_dispatch_sink`. Backpressure retains queued
work; TLS acceptance is not a kernel completion. Reap registry owners outside
producer locks. Destroy the queue on generation replacement. The established
application handlers and configuration construction are shared with plaintext.

## Starting an authenticated session

After provisioning:

```sh
waydisplay-server --security required --listen-ipv4 192.0.2.1
waydisplay-client 192.0.2.1 --security required
```

The client prompts on its controlling terminal with echo disabled. Automation
can supply `--password-fd N` using an open non-terminal descriptor containing
the exact password bytes through EOF. The client closes that descriptor after
the connection attempt. The client verifies the pinned server
identity before sending the password inside TLS.

Control, keyboard and pointer input, selection, video, and audio use
authenticated TLS owners. Tile traffic uses the authenticated UDP path and
negotiated keys. The UDP path, MTU and throughput probes complete before
application configuration, with a conservative payload size if the optional
MTU path fails. Both runtime owners keep application traffic behind local
activation and configuration barriers. Loss of control, input or the main
UDP path ends the session. Selection can bind again to the same live session.
