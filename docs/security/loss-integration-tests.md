# Loss, reordering, rekey and reconnect loopback regression (patch 42)

`waydisplay.security_loss` drives the same OpenSSL, authenticated TCP control,
channel-binding, AEAD UDP tile, replay, rekey and session-registry components
as the other security tests. It uses real IPv4 TCP/UDP loopback sockets, an
Argon2id authentication pool, newly generated server identity and fresh TLS
handshakes. Compressed tile payloads are generated with Zstandard and decoded
again after successful authenticated delivery. No production runtime options,
cryptographic limits or wire structures change.

Run after configuring a build with `WAYDISPLAY_ENABLE_SECURITY=ON` and
`WAYDISPLAY_BUILD_TESTS=ON`:

```sh
ctest --test-dir build --output-on-failure -R '^waydisplay\.security_loss$'
```

The scenario is a separate invocation of the `waydisplay_test_security_control`
executable (`--loss`), so it cannot consume the existing control suite's
Argon2id admission budget. The normal `waydisplay.security_control` test
continues to execute its original cases.

| Impairment | Expected outcome |
| --- | --- |
| 96 encrypted UDP tile fragments sealed in one epoch | Strictly increasing nonce sequence; authentic compressed tile data |
| 16 consecutive datagrams withheld from the UDP socket | No receive/replay state consumed by the loss |
| Remaining datagrams delivered in reverse order | 80 successful authentic opens, including a forward replay-window jump |
| Duplicate datagram | Rejected with `-EALREADY` without additional delivery |
| Modified AEAD tag on a previously lost number | Rejected with `-EBADMSG`, plaintext withheld; an authentic packet with that number remains eligible |
| Late, previously lost ciphertext | Accepted when fresh and still in the replay window |
| Keyboard input during UDP impairment | Existing bound input TLS channel remains usable |
| Simultaneous sender PREPARE and receiver REQUEST | One negotiated forward epoch, no security control frames exposed to application dispatch |
| Authenticated new-epoch packet before ACTIVATE | Receiver promotes on AEAD success; ACTIVATE does not reset the replay window |
| Packet from preceding epoch during grace | Accepted while still fresh |
| Packet from preceding epoch after 1000 ms grace | Rejected with `-EACCES`; previously accepted packets cannot replay |
| Reused UDP socket tuple after a fully authenticated reconnect | Previous epoch-zero ciphertext fails AEAD; preceding epoch-one ciphertext is outside the new epoch namespace |
| First tile and keyboard frame of replacement session | Delivered after new handshake, path validation and binding; old handles remain retired |

The test advances the **supplied monotonic time** by the configured previous
key grace interval to check expiration; it does not sleep for a second. It
uses physically sent/received UDP datagrams for every delivered case and
models loss by not sending the intentionally dropped datagrams. These are
real cryptographic operations, not mocked ciphertext or synthetic replay
bitmaps. All packet scheduling and event-loop stepping is deterministic.

**Boundaries:** This test covers the isolated security components and
loopback sockets. It does **not** run the production compositor listener,
submit actual io_uring SQEs/CQEs, exercise a real impaired network, or validate
automatic reconnect and key-rotation scheduling in the runtime. It does not
assert video reassembly or frame presentation after a lost fragment; tile
recovery remains owned by the existing application policy. Secure-mode
activation and production transport migration remain separate work.
