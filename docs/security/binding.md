# Session key schedule and auxiliary binding

The normative encodings and labels are in [specification.md](specification.md)
and `include/waydisplay/wd_protocol.h`. This component implements them without
changing the wire protocol, algorithms or policy defaults. It is not yet wired
to production sockets.

## Control owner

After `wd_security_auth_step` reaches AUTH_OK (and before entering NEGOTIATING),
create exactly one `wd_security_keys` object using the authenticated control
object and the backend. The auth object gates extraction; the TLS engine
permits only one root export per control connection. Server and client derive
the same 48-byte root and binding key. Never extract root from a password,
verifier, traffic key or a pre-authentication connection. The private TLS
exporter helper is reserved for the auth implementation, not a wire handler.
The root and binding key remain private to the session object. The server
admission owner must still check the sid against the current session registry
and serialize full session replacement.

The key schedule uses OpenSSL HKDF expand-only with SHA-384 and the exact
specification labels, without a second extract operation. HMAC-SHA-384 proofs
use the full digest. Control and auxiliary TLS exporters use their respective
connection and the specified context, even for the SHA-256 media TLS suites.
Only explicitly negotiated auxiliary classes are permitted. The permission
state starts empty; the production owner enables each class from authenticated
negotiation results. Revocation invalidates both current and pending bindings;
re-enabling does not resurrect them or reset their instance high-water marks.

## Auxiliary transport owner

Each verified auxiliary TLS connection is claimed once. The client allocates
an increasing nonzero instance per class and sends BIND_REQUEST. Abandoned
instances are not reused. The server validates the exact frame, sid, ALPN class,
instance and exporter-bound HMAC. The proof is compared in constant time.
The client validates BIND_OK against its exact tuple; neither endpoint reads
beyond the binding frame. Bindings reuse the bounded TLS buffers and the
existing absolute `WD_SECURITY_BIND_TIMEOUT_MS`.

The step contract is `0` for immediate progress, `-EAGAIN` for pending I/O,
`2` for a verified candidate awaiting admission commit, and `1` for a completed
binding. Other negative results require closing the candidate connection.
Do not dispatch application data on a candidate. On result 2 the transport
owner must verify this is still the current session, commit the binding and
replace the corresponding channel handle in a single serialized admission
operation. The commit rechecks permission, TLS liveness, deadline and instance
high-water mark. Older verified candidates cannot displace newer committed
ones. A server commit prepares BIND_OK; continue stepping to queue the reply
before permitting application dispatch. A client commit follows receipt of
BIND_OK. The owner must check `wd_security_binding_current` before dispatch and
retire the superseded descriptor and pending I/O. Failed or cancelled committed
instances are never rolled back. No extra authentication round trip is added
beyond the specified request/acknowledgement.

These objects do not own sockets. The same exclusive execution owner manages
keys and admission commits; each TLS object has one execution owner. On
control EOF, authentication close or replacement, invalidate keys immediately
and retire auxiliary transports. Keep backend, control TLS and auth objects
alive until every referencing binding has retired, then destroy binding
objects, keys, auth and control TLS in that order. Cleansing the key object does
not cleanse independently retained UDP materials; their owner must retire and
cleanse them separately.

## UDP key derivation boundary

`wd_security_keys_udp` derives 32-byte AES keys and 12-byte nonce bases from the
root, sid, domain, direction and epoch, exactly as specified. Main and MTU
domains are disjoint. Nonce encoding XORs the LE64 packet number into the last
eight bytes of the base. Repeated derivation of a tuple deliberately returns
the same material; this is not permission to reinstall a retired epoch or reset
its packet counter. Future UDP packet and epoch owners must enforce key usage,
packet-number ceilings, retirement, replay windows and nonce uniqueness. The
nonce encoder is also used for the specification's nonzero sequence vector,
which is intentionally outside production usage bounds.

KDF operations occur only at session setup, auxiliary binding or epoch
installation, never on the per-packet encryption path. No additional threads,
media queues, padding or wire fields are introduced here. TLS KeyUpdate does
not change the exporter root. Fresh control authentication establishes new
material; symmetric rotations do not heal a compromised root.

## Tests and remaining integration

`waydisplay.security_binding` verifies the deterministic HKDF, HMAC and nonce
vectors from [vectors.md](vectors.md). Real fragmented hybrid TLS handshakes
and password authentication exercise all four auxiliary channel classes,
independent session keys, proof replay on a fresh TLS connection, sid/class
substitution, malformed frames, wrong acknowledgement, unnegotiated channels,
commit ordering, deadlines, and control-session invalidation. The test does not
claim that production sockets are already authorized or that the UDP AEAD and
rekey implementation is complete. Those, the live session registry, socket
retirement, full reconnect and impaired-network integration remain later work.
