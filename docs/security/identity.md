# Security identity provisioning (patch 20)

This is the local provisioning and certificate-verification component of the
optional security module. It does not enable encrypted WayDisplay sessions.
The network transport must still enforce the complete profile in
[specification.md](specification.md), including TLS CertificateVerify, Finished,
channel-specific cipher suite, hybrid group, no resumption, and authentication
before application traffic. Password provisioning is implemented separately; see [credentials.md](credentials.md).

## Build on Arch Linux

```sh
cmake --preset release -DWAYDISPLAY_ENABLE_SECURITY=ON
cmake --build --preset release --target waydisplay_security_tool
```

The executable is `waydisplay-security`. A security-disabled build does not
build or install this utility and does not discover OpenSSL. The utility uses
the same native OpenSSL capability checks as the security backend.

## Provision a server

Run as the account that will run the compositor, not as root or another user.

```sh
waydisplay-security init
waydisplay-security set-password
waydisplay-security fingerprint
```

`init` generates an ML-DSA-65 key and self-signed end-entity certificate using
OpenSSL's random generator. The certificate has a random serial, digitalSignature
key usage, serverAuth extended key usage, CA=false and a validity interval of
`WD_SECURITY_IDENTITY_VALIDITY_DAYS` (default 365 days). The subject CN is an
informational label; neither DNS nor a system CA is used to identify the peer.
`fingerprint` checks the stored key/certificate pair and prints only the canonical
`mldsa65-sha384:` fingerprint (SHA-384 over DER SubjectPublicKeyInfo, 96 lowercase
hexadecimal characters). No network discovery or trust-on-first-use occurs.

Transfer this fingerprint over an independently trusted channel. On the client:

```sh
waydisplay-security trust 192.0.2.1:5000 'mldsa65-sha384:<96 lowercase hex digits>'
waydisplay-security trust-show 192.0.2.1:5000
```

Substitute the real fingerprint and canonical IPv4 address and decimal TCP port.
Each endpoint has its own pin; aliases and alternate textual forms are not
accepted. A duplicate `trust` command fails without replacing the old pin.
`trust-show` reads the existing pin, without contacting the server. Missing or
malformed pin files are errors, not permission to accept an unknown peer.

## Storage and lifecycle

```text
$XDG_CONFIG_HOME/waydisplay/security/       (0700)
  identity/                               (0700)
    server-key.pem                        (0600, unencrypted PKCS#8)
    server-cert.pem                       (0600)
  credentials.conf                        (0600, Argon2id verifier)
  trust-192.0.2.1-5000.pin                 (0600)
```

If XDG_CONFIG_HOME is unset or empty, use `$HOME/.config`. Paths must be
absolute, without symlink traversal, empty internal components or `.`/`..`.
Ancestors must be owned by root or the effective user and not group/world
writable (trusted sticky directories such as `/tmp` are allowed). The security
and identity directories must be owned by the effective user with mode 0700.
Files must be regular, singly linked, owner-only mode 0600 and bounded in size.
Pin files contain exactly one canonical fingerprint followed by LF.

Provisioning writes new files using exclusive creation, fsync and atomic
rename. Initial creation publishes the key/certificate together as a directory;
existing identities are never overwritten. A crash before publication can leave
an owner-only `.tmp-*` directory; remove it only after confirming no provisioning
operation is running. Failure after a rename but before directory fsync can
leave the new object visible even though the command returned an error; inspect
local state rather than assuming the operation did not take effect.

The private key is protected by local filesystem permissions, not by an
interactive PEM passphrase. Do not copy it into the trust store, logs, or
unprotected backups. Local account compromise, storage compromise, and root
access are outside the remote transport threat model. The implementation clears
application-owned temporary private-key buffers; it does not claim to control
all copies internal to OpenSSL or filesystem storage.

Certificate renewal preserves the pinned key:

```sh
waydisplay-security renew
waydisplay-security fingerprint
```

Renewal validates the original key and certificate policy and can renew an
expired certificate; expiration is never ignored during peer verification or
normal identity loading. Renewal atomically replaces only the certificate. It
is a local administrative operation, not a live reload of an active TLS context.
Back up the identity securely. For key replacement, stop the server, move the
old identity directory to protected storage, explicitly run `init` again, and
independently distribute the new fingerprint. The client must explicitly replace
the expected existing pin:

```sh
waydisplay-security trust-replace 192.0.2.1:5000 OLD_PIN NEW_PIN
```

Both pins must have the canonical format. The old pin is compared before atomic
replacement. Concurrent replacement commands are serialized with an advisory
lock; no automatic migration or overwrite of a malformed trust file occurs.
This does not protect against another process with the same account privileges.

## Integration contract

`src/security/wd_security_identity.h` is private to the optional module and
exposes identity loading, fingerprint parsing/formatting, pin lookup and
certificate validation. The storage functions are shared with the credential implementation. Configurable file-size and certificate-lifetime
limits live in `include/waydisplay/wd_config.h`; this patch adds no wire fields.

The TLS client must enable `SSL_VERIFY_PEER` and install
`wd_security_verify_peer` using `SSL_CTX_set_cert_verify_callback` with an
immutable endpoint pin that outlives every dependent SSL object. The callback
requires exactly one received certificate, checks the pinned key in constant
time, self-signature, ML-DSA-65 algorithm, current validity, required usages,
CA=false and strict X.509 policy. It uses a private one-leaf trust store, not the
system CA store. It rejects unsupported critical extensions. No application
credentials may be sent until the full handshake and negotiated profile checks
succeed. The callback alone is not a complete TLS transport implementation.

## Tests

`waydisplay.security_identity` tests provisioning, pin round-trip and endpoint
scoping, non-overwrite, explicit replacement, same-key renewal, malformed pins,
unsafe file permissions and links, invalid certificate policies, and in-memory
TLS 1.3 handshakes with the approved ML-DSA-65 and hybrid key exchange. The test
rejects wrong pins and extra certificates before handshake completion. No
network listener or password is required. The future transport integration must
repeat these checks with actual connection admission and application framing.
