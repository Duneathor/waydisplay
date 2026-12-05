# Password credentials

Patch 21 implements the local Argon2id credential store and administration
command. It does not enable network authentication or encrypted sessions.
Connection admission, rate limiting, worker scheduling, authentication messages
and reconnect are subsequent patches in the security plan.

## Provisioning

Build on Arch with `WAYDISPLAY_ENABLE_SECURITY=ON` (see [identity.md](identity.md)).
Run as the same local account as the server, not as root:

```sh
waydisplay-security init
waydisplay-security set-password
waydisplay-security fingerprint
```

`set-password` prompts twice on the controlling terminal with echo disabled.
It rejects empty, overlong, NUL-containing or mismatched input rather than
truncating it. Ordinary terminal line editing applies; the terminating newline
is not part of the password. Common interrupt and job-control signals abort the
prompt and restore the saved terminal settings. Uncatchable termination (e.g.
SIGKILL) cannot restore terminal settings; use `stty sane` if necessary.

For unattended provisioning, a trusted caller can pass an already-open,
non-terminal file descriptor:

```sh
waydisplay-security set-password --password-fd 3 3< /secure/path/password
```

The descriptor is read to EOF, with no newline removal or other normalization.
The caller must ensure that the descriptor is readable, finite and secure;
prefer an anonymous pipe from a trusted secret manager over a plaintext file.
This explicit mode does not require confirmation. Never pass password bytes in
argv, environment variables, shell command literals or logs. Do not create an
unprotected password file for this command. There is no password-display command.

The local account authorizes creation or replacement; the old password is not
required. A malformed or insecure existing file is not overwritten. Inspect and
securely remove an unusable verifier before explicitly provisioning a replacement.
Provisioning can occur independently of identity creation; a future secure
listener will require both. Password replacement changes the on-disk verifier,
not the credentials of an already authenticated network session. The future
server integration must define credential reload and session retirement policy;
until then do not assume the administration command performs a live reload.

## Format and policy

`$XDG_CONFIG_HOME/waydisplay/security/credentials.conf` (or the corresponding
`$HOME/.config` path) is a regular owner-only 0600 file. It uses the same
secure directory traversal and atomic fsync/rename storage helpers as identity
provisioning. The local directory advisory lock serializes cooperating writers.
A fresh cryptographically random 16-byte salt is generated on every set,
including when the password is unchanged. The verifier contains only the salt,
cost parameters and 32-byte digest, in the canonical PHC format specified in
[specification.md](specification.md). A final LF is written; the reader accepts
its absence, but rejects other trailing data, noncanonical Base64 or decimals,
wrong algorithm/version, embedded NULs and excessive cost parameters.

All configurable costs and ceilings are in `include/waydisplay/wd_config.h`.
The default Argon2id v1.3 profile is 64 MiB, three iterations and four lanes
(RFC 9106's second recommended profile). Each operation runs with one execution
thread and a fresh EVP_KDF_CTX; the lane count remains four and determines the
digest. This avoids process-global OpenSSL thread-pool changes and leaves
parallelism to the future bounded authentication worker pool. Lanes and
execution threads are distinct in OpenSSL's EVP_KDF Argon2 API.

Stored costs are bounded before invoking the KDF: at most 256 MiB, ten
iterations and sixteen lanes, with positive parameters and memory at least
eight times the lane count. These are ceilings, not provisioning defaults. The
parser intentionally accepts lower valid stored parameters per the normative
profile; the administration tool always writes current defaults. A stolen
verifier allows offline guesses: choose a strong password and protect backups.
The verifier must never be used as session key material.

## Integration contract

`src/security/wd_security_credentials.h` provides an immutable loaded verifier,
strict parsing/loading, blocking verification and atomic local provisioning.
Verification has three outcomes: MATCH, MISMATCH and ERROR. Only MATCH grants
access; malformed credentials, missing credentials and provider errors must
fail closed. The authentication state machine must not expose internal error
reasons to unauthenticated peers. Use an immutable credential snapshot for each
job, with a backend lifetime exceeding all in-flight jobs. Never call these
memory-hard operations from compositor, rendering or active network threads.
Admission, per-source/global token buckets, absolute deadlines and accounting
for abandoned jobs must be implemented before any remote invocation is exposed.
The maximum memory budget must account for the stored cost ceiling (up to
256 MiB per job, not just the 64 MiB provisioning default).

The verifier comparison is constant-time. Application-owned transient password,
PHC text, digest and confirmation buffers are cleared with OPENSSL_cleanse;
callers must clear their password buffers and retired verifier snapshots.
Provider-owned working memory is managed by OpenSSL. This does not promise
protection against local root access, swap, core dumps, filesystem remnants or
other same-account processes.

## Tests

`waydisplay.security_credentials` verifies a reference vector generated using
libargon2 independently of the OpenSSL backend, strict PHC encoding, resource
ceilings, byte-exact passwords, wrong passwords, salt regeneration, atomic
replacement, unsafe file modes, symlinks/hard links, malformed existing file
preservation and bounded descriptor input. The reference library is not a
runtime or build dependency. Network authentication and concurrency bounds
remain integration work.

References: [RFC 9106](https://www.rfc-editor.org/rfc/rfc9106),
[OpenSSL EVP_KDF-ARGON2](https://docs.openssl.org/3.5/man7/EVP_KDF-ARGON2/).
