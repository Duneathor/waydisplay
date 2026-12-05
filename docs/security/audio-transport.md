# Bound audio transport (patch 31)

Audio uses an independent TLS 1.3 connection with the audio ALPN and
`TLS_CHACHA20_POLY1305_SHA256`. It requires the same hybrid X25519MLKEM768
handshake, pinned ML-DSA-65 identity and authenticated control-session binding
as video. The legacy session ID and connection token are correlation fields,
not authorization credentials. No production listener mode changes here.

## Admission and audio clock

Before servicing a pending audio owner, both endpoints must call
`wd_security_auxiliary_set_audio_config` with the authenticated SERVER_CONFIG.
Server candidates may have unknown ALPN at this point. The setter checks the
current session tuple, negotiated audio capability, Opus codec, TCP transport,
nonzero media clock, sample rate, channel count and frame duration. These
negotiated fields remain immutable for the life of the owner; a change requires
another bound channel. The binding registry must separately authorize audio.
An unset codec cannot authorize audio. After binding, the existing
`WD_MSG_AUDIO_CHANNEL_HELLO` is validated and consumed internally. The parent
must be ACTIVE before application traffic is admitted or published.

Only server-to-client AUDIO_CONFIG and AUDIO_PACKET frames are accepted.
Both outbound and inbound validation check the protocol descriptor and the
existing audio payload validators. AUDIO_CONFIG must agree with the negotiated
clock, session and audio format. A packet must match an accepted config's audio
epoch; a new connection starts without an epoch even when the same control
session remains active. A config takes effect on the sending owner only after
TLS consumes the complete frame, and on the receiving owner only after the
complete frame passes validation. Packet length, flags, sample duration and
PTS addition bounds are checked. Sequence and PTS values are preserved exactly;
gaps and discontinuities remain the responsibility of the existing audio
packetizer, decoder and clock-recovery policies. The transport does not decode
Opus or attempt to resynchronize clocks. EOS is an ordered application message,
not TLS shutdown. An accepted config still needs successful application-level
playback configuration; the registry must handle playback failure.

## Ownership and latency

The existing audio producer constructs a small contiguous header and Opus
payload before handing it to the TCP queue. The secure owner reuses the
immutable serialized `wd_buffer` via `wd_security_auxiliary_queue`; unlike the
video scatter path, it does not deliberately split the header and small audio
payload into separate TLS writes. An existing producer-owned buffer can be
retained without another plaintext copy or allocation at admission. There is
one outbound slot, no additional queue or worker, and no playback buffering or
padding. The receiver uses the existing incremental frame reader. Current
BIO and ciphertext staging bounds and deadlines come from `wd_config.h`.

`wd_security_auxiliary_cancel_audio` may cancel only an unstarted data packet
(returns 1). Configuration and EOS cannot be cancelled through this API.
Partial TLS consumption, an outstanding write retry or already generated
ciphertext with no queued frame returns EBUSY; finish in order or close the
channel. Zero means no locally queued work, not confirmation of delivery.
A newly queued but unstarted data packet may be removed without disturbing
ciphertext belonging to earlier frames. The producer must preserve sequence
gaps and rearm its existing discontinuity/encoder-reset policy on cancellation.
Already submitted TCP bytes cannot be retracted. Do not reset packetizer PTS
or TLS state in order to discard a frame.

Audio backpressure remains independent of input, control, selection and video.
The existing producer queue limits, stale packet policy and audio playback
clock remain authoritative. An audio connection failure need not revoke the
control session; a replacement requires a new binding and AUDIO_CONFIG but
no new password. The registry must retire displaced owners and clear old
playback work before publishing replacement audio. Control loss revokes all
child authorization and retires locally retained work.

## Tests and remaining integration

The shared component test uses actual hybrid TLS and loopback TCP connections
for audio, video and input. It checks the ACTIVE gate, invalid negotiated
parameters, configuration ordering, media clock/epoch, duration and PTS bounds,
wrong direction and channel, retained buffer lifetime, discontinuity and EOS
ordering, early and partial cancellation, backpressure with independent input
progress, replacement, and parent loss. Raw authenticated TLS injection tests
receiver-side epoch rejection without relying on the local sender validator.
Payloads are synthetic: these tests do not measure audio decoding, playback
latency or A/V synchronization. The socket pump remains nonblocking recv/send;
production io_uring integration, real producer ownership/queue adaptation,
playback reset, TLS key-usage enforcement and UDP protection remain outstanding.
No secure runtime mode is exposed.
