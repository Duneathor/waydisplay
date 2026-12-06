# WayDisplay security

Use [required mode](docs/security/runtime-configuration.md) on both endpoints to authenticate and encrypt a session. The client checks the server’s saved fingerprint before sending the password. Required mode protects control, input, clipboard, negotiated video and audio, and UDP tiles and probes. Authentication failures end the attempt.

Plaintext is the default. Use it only on the same machine or within a trusted private network or authenticated VPN. Avoid forwarding WayDisplay ports from the public internet.

A connected client can control the remote session, read and write clipboard data, and launch commands as the server’s Linux user. Give the password only to people you trust with that access. Run the server as a normal user. WayDisplay does not isolate remote apps from that account’s files.

For implementation details, see the [security protocol](docs/security/specification.md). When reporting a security issue, omit passwords, private keys, verifier files, and personal network details from public reports.
