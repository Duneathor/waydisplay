# Authentication and binding adversarial regressions

Patch 41 extends the existing security test executables, using genuine
OpenSSL TLS records, exporters and Argon2id verification. It does not change
wire formats, production limits or credential policy. Run the tests with a
security-enabled build:

```sh
ctest --test-dir build --output-on-failure -L security
```

| Test | Adversarial cases and required outcomes |
| --- | --- |
| `waydisplay.security_tls` | Truncate a genuine hybrid ClientHello at several record/header/body offsets; drip bytes without renewing the absolute deadline. Mutate record type, record length, handshake type and handshake length. Failed handshakes cannot expose plaintext or claim authentication. The shared server profile remains usable. |
| `waydisplay.security_auth` | All nonempty proper prefixes of a valid request time out; malformed header fields and malformed/truncated server results never authorize the recipient. Failed operations erase SID and root output. Invalid requests do not reserve workers. Fill every job slot, verify generic AUTH_FAIL over TLS, then release capacity and authenticate successfully. Repeated cancellation/slot reuse cannot alias stale tickets or exceed worker capacity. |
| `waydisplay.security_binding` | Mutate each byte of a genuine BIND_REQUEST on the original TLS connection, preserving its exporter. A failed replacement cannot displace the current binding. Revoking and re-enabling the class between verification/commit or commit/acknowledgement cannot revive an old candidate. Fresh bindings still work. Existing tests cover cross-session, cross-channel and cross-connection replay. |
| `waydisplay.security_control` | Inject forbidden launch, resize and hello frames inside verified but unauthenticated TLS, and duplicate AUTH_REQUEST/CLIENT_HELLO after admission. No unauthorized frame is returned to application dispatch and no extra password job is submitted. Wrong identity pins never reach the password pool. Fill the pending registry with real silent and partial TCP handshakes while the active session delivers input and encrypted tiles. Expire all pending slots and reject a newly authenticated candidate whose admission deadline elapsed without retiring the active session. |

The tests use small, independently generated Argon2id fixture parameters for
repeatable runtime, not reduced admission limits. Absolute deadline tests
advance the supplied monotonic clock instead of sleeping for the configured
handshake or authentication timeout. The concurrent worker tests do not
require a particular completion/cancellation interleaving.

These are component and loopback tests, not an attack simulation of the
production compositor listener. Per-source pending socket admission, real
io_uring completion ownership, production launch/resize/clipboard side-effect
isolation, overload behavior under network impairment and sustained resource
usage remain to be verified after runtime migration. No secure runtime policy
is enabled by these tests.

Patch 42 adds the independent [`waydisplay.security_loss`](loss-integration-tests.md)
loopback scenario for UDP burst loss, reverse ordering, concurrent rekey
initiation, previous-epoch grace and fresh-session reconnect isolation.
