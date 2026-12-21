# WayDisplay security

Use [full mode](docs/security/runtime-configuration.md) on both endpoints to authenticate and encrypt a session. The client checks the server’s saved fingerprint before sending the password. Full mode protects control, input, clipboard, negotiated video and audio, tiles over either transport, and UDP probes. Authentication failures end the attempt.

The tile transport setting controls delivery independently of the security mode. Automatic fallback keeps full-mode tiles inside the authenticated control channel. Selecting TCP alone adds no encryption. Restrict [firewall rules](docs/deployment.md#ports-and-firewall-rules) to trusted peers and use the actual TCP endpoint when verifying the server fingerprint.

[Lite mode](README.md#password-only-connection) checks a shared password when each TCP connection opens. It has no pinned server identity. A network observer can test password guesses offline from captured proofs. Anyone with the server verifier can impersonate either endpoint in lite mode. Protect that file like a password. Lite and full use the same password, so enabling lite exposes that password to offline guessing even if you also use full mode.

Lite provides no session confidentiality or integrity. An active intermediary can relay login, then read, inject or change commands, clipboard contents, input and media. UDP packets carry no password proof. Use lite only on a trusted path with a strong unique password.

Plaintext is the default. Use it only on the same machine or within a trusted private network or authenticated VPN. Avoid forwarding WayDisplay ports from the public internet.

A connected client can control the remote session, read and write clipboard data, and launch commands as the server’s Linux user. Give the password only to people you trust with that access. Run the server as a normal user. WayDisplay does not isolate remote apps from that account’s files.

For implementation details, see the [security protocol](docs/security/specification.md). When reporting a security issue, omit passwords, private keys, verifier files, and personal network details from public reports.
