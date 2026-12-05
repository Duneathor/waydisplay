# Security model

## Current status

Production WayDisplay sessions do not currently authenticate peers or encrypt traffic. The connection token correlates channels within a session; it is not a password, identity proof, or cryptographic secret.

The server accepts remote input, clipboard data, media transport, and an
application-launch command. Ctrl+Alt+right-click on the client can launch the
server's default `--launch-command` (`konsole`) or run a supplied command via `/bin/sh -c`
under the server user account. The session ID and connection token reject
accidental cross-session messages, **not malicious clients**. Exposing it to
an untrusted network can give an untrusted peer control over the session.

## Supported deployment

Run WayDisplay only in one of these environments:

- localhost
- a trusted private network
- a trusted VPN that provides peer authentication and encryption

Do not forward the WayDisplay ports directly from the public internet.

## In-scope defensive behavior

Even on trusted networks, the implementation must retain:

- strict frame and payload bounds
- nonblocking incremental network reads
- partial-frame deadlines
- bounded queues and allocation sizes
- complete protocol validation before dispatch
- memory-safe cleanup and idempotent shutdown
- rejection of stale session, generation, and sequence data

These protect availability, latency, and memory safety in addition to security.

## Platform assumptions

Only little-endian Linux peers are supported. Big-endian systems are rejected at compile time. Protocol version `2` has no backward-compatibility commitment while the project remains undeployed.

## Optional security backend

The Arch package builds the OpenSSL security components and the
`waydisplay-security` management utility. With the backend built, select
`--security required` on both endpoints to use authenticated TLS channels and
encrypted UDP. A required-mode authentication or binding failure cannot select
plaintext. See the [security specification](docs/security/specification.md) and
[local provisioning](docs/security/runtime-configuration.md).

## Reporting issues

Until a dedicated private reporting channel exists, avoid publishing secrets, private network addresses, or exploit payloads in public issue text. Provide a minimal reproduction with sensitive data removed.
