# Bound video transport (patch 30)

Video uses an independent TLS 1.3 connection with the existing video ALPN
and `TLS_CHACHA20_POLY1305_SHA256`. The TLS engine requires the hybrid
X25519MLKEM768 group and pinned ML-DSA-65 server identity. Its channel binding
is derived from the password-authenticated control session, not the legacy
connection token. The production listener and client are not switched to
secure mode by this patch.

## Admission and framing

Use the existing `wd_security_auxiliary` socket owner. Before servicing a
video candidate, the registry must set the single video codec selected by
authenticated SERVER_CONFIG through `wd_security_auxiliary_set_video_codec`.
For server candidates with unknown ALPN, the registry can set the negotiated
codec at construction when video is permitted by the active session. Unset
codec rejects a video ALPN; setting a codec does not grant permission to bind.
The binding layer still checks the permitted class, session and instance.
The codec cannot be changed after setting it; a different negotiated codec
requires a new channel. No additional wire field or configuration parameter
is needed.

After BIND_OK, the client sends the existing `WD_MSG_VIDEO_CHANNEL_HELLO`.
The server consumes it internally and checks the exact session correlation
tuple, negotiated codec and TCP transport. Application traffic requires the
current committed binding and ACTIVE parent. As with input/selection, the
registry must retire the superseded owner and recheck authorization before
dispatch. Video failure must not invalidate healthy input or control;
production fallback must use protected tiles, never plaintext.

Only server-to-client `WD_MSG_VIDEO_FRAME` messages are allowed after the
hello. Both send admission and receive delivery check the descriptor, size,
legacy tuple, single negotiated codec, valid frame flags, frame identity,
content epoch and bounded visible/coded dimensions. EOS/resize are ordinary
ordered zero-data application frames, not TLS shutdown. The existing client
video validation, content ordering, codec bitstream/keyframe validation and
presentation policies still own the current display geometry, epoch freshness
and decoder semantics. Transport acceptance is not a promise of successful
decode or presentation.

## Owned encoded packets and cancellation

The server's existing video producer sends an inline frame header followed by
an AVPacket-backed `wd_buffer` slice. Use
`wd_security_auxiliary_queue_video(owner, &header, packet, offset, now)` to
retain that ownership without allocating or copying an encoded access unit.
The fixed protocol/TCP prefix is copied into the owner. The prefix and data
are submitted to TLS as separate writes (one small additional TLS record for
an ordinary nonempty frame). This is an explicit trade-off to avoid copying
large encoded packets; record packing and throughput should be measured in
production. The caller may release its own reference on successful admission;
the owner releases its reference when TLS has accepted the complete frame or
the channel is retired. The packet bytes must remain immutable while retained.
For EOS/resize, pass NULL and offset zero. The generic serialized-frame API
also works for video and shares the same single outbound slot.

A busy slot returns EAGAIN. Existing encoder scheduling, recovery/keyframe
rearming and dropping obsolete work before encryption remain producer policy.
`wd_security_auxiliary_cancel_video` returns 1 only if a queued frame is
unstarted and no SSL write retry is outstanding; the caller must rearm
keyframe recovery when a dropped encoded access unit can be a reference.
It returns -EBUSY for partial/committed frame bytes or an outstanding TLS
write retry, including pending ciphertext after plaintext has been consumed.
Finish that frame in order or retire the entire channel; never discard a
ciphertext suffix, reset its sequence number, or insert EOS in the middle of
an application frame. A result of 0 means no locally queued work, not that
previously sent bytes have been delivered. Bytes already accepted by the TCP
kernel are not retractable. The existing content epoch semantics must reject
obsolete presentation and the recovery path must request a fresh keyframe as
appropriate. No extra media frame queue, buffering delay, worker, or padding
is introduced. The TLS BIO/staging capacities and frame deadlines are reused
from `wd_config.h`; existing TCP head-of-line blocking is unchanged.

## Tests and integration boundary

The component network test establishes bound video and input channels over
real TCP and TLS, exercises the ACTIVE gate, codec and range validation,
retained encoder packet ownership (including a nonzero slice offset), early
cancellation, partial-frame cancellation refusal, stalled video receiver with
independent keyboard progress, exact payload delivery, ordered resize/EOS,
replacement and parent loss. A raw authenticated server injects an incorrect
codec to verify receiver-side validation independently of the send API.
Synthetic payloads verify transport bytes, not codec decode correctness.

The shared socket owner still uses nonblocking recv/send. Production io_uring
ciphertext completion retirement, queue/scheduler integration, session
registry ownership and keyframe rearming on real producer cancellation remain
necessary. The local slot being empty does not mean the transport is idle;
check pending ciphertext and integrate the existing kernel/backpressure
policy. No secure runtime mode is exposed. Audio reuses the same owner (see `audio-transport.md`); UDP remains later work.
