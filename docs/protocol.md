# WayDisplay protocol

WayDisplay currently uses protocol version 2. The protocol may change without backward compatibility while the project remains undeployed.

## Platform contract

Both peers must run on little-endian Linux hosts. Big-endian and non-Linux systems are intentionally unsupported; configuration fails on such targets. Protocol v2 sends packed, fixed-width C structures directly. Client hello
`requested_session_fps` sets session cadence; `link_cap_kib_per_second` caps
the estimated safe whole-link rate (not only UDP). GCC-compatible one-byte packing, little-endian field order, and the compile-time asserted structure sizes are the current wire ABI. Compatibility with other compilers, architectures, or future protocol revisions is not promised. Variable media and selection tails remain opaque byte sequences. H.264/H.265 video packets carry Annex-B elementary-stream access units; AV1 packets carry raw OBUs. Codec bits are H.265=1, H.264=2, AV1=4; AV1 requires both endpoints to advertise the AV1 codec bit. The server may repair a malformed VA-API HEVC leading escaped start code before sending HEVC (never AV1), but only when that repair is unambiguous; additional header-like escaped sequences cause the packet to be rejected unchanged. The client verifies codec-specific recovery keyframes before accepting them.

The expected deployment is localhost, a trusted network, or a VPN. Protocol version 2 does not provide authentication or encryption.

## Presentation acknowledgements

`WD_MSG_CLIENT_STATS` carries the latest tile and video content epochs actually presented by SDL. These are monotonic acknowledgements, not event counters. A client configuration reset clears both acknowledgements, and delayed presentations may never move either value backwards. Bootstrap and recovery policy compares them with the required server ownership epoch before changing transport ownership. The same feedback includes video decode-queue drops plus the current audio playback state (`disabled`, `buffering`, `playing`, or `starved`), the current startup-hold age, and a timeout counter. These fields let the server distinguish a bounded A/V startup wait from a decode or presentation failure.


## Handshake and auxiliary-channel invariants

The control connection begins with exactly one `WD_MSG_CLIENT_HELLO`. The frame may be split across any number of TCP reads; implementations therefore use the incremental reader and enforce both an idle timeout and an absolute frame-lifetime timeout.


After `SERVER_CONFIG`, the client starts input, selection and any negotiated
media TCP connects together, using one nonblocking poll set and absolute
connect-and-hello deadline. Input and selection are mandatory; media failures
remain independent. The server uses a bounded pending pool and starts streaming
as soon as mandatory channels are bound, admitting late media as before.
The timeout is derived from `link_rtt_ms` (zero selects the compiled default):
client `clamp(1000 ms + 8 * RTT, 3000 ms, 8000 ms)`, server adds `500 ms + 2 * RTT`
for configuration delivery and admission. RTT is clamped to the existing link
profile range. All tunable values reside in `wd_config.h`; there is no wire ABI
change. A partial hello does not extend any absolute deadline. Initial control
connection admission retains its separate pre-negotiation timeout. These are
connection-establishment limits, not media buffering or retransmit delays.


## Planned resize ownership

`SERVER_CONFIG` changes geometry but does not make a blank client texture a
valid presentation. The server advances the content epoch and emits one tile
recovery snapshot bound to the newest framebuffer generation. The client keeps
the previous surface visible, acknowledges the configuration, and reports the
new tile epoch only after a complete fresh frame has been uploaded and
presented. Repeated resize configurations supersede older pending recovery
frames. After the exact acknowledgement, the server may resume the video mode
that was selected before the planned resize without re-running automatic
content thresholds. No wire field is added for this intent; it is server-side
session state guarded by the existing configuration and presentation epochs.

Input, selection, video, and audio sockets are bound to the control session by their channel-hello payload. A channel is accepted only when its session ID and connection token match the active control connection, the channel is not currently bound, and any negotiated codec/transport fields match. If an established selection socket fails, its binding is released and a replacement selection socket may reattach with the same active session ID and connection token; stale or foreign credentials remain invalid. Established traffic remains channel-specific; for example, primary-selection messages are never valid on the control socket.


## Protocol descriptor completeness

The dispatch descriptor table is the canonical route and size policy for every message type. Tests enumerate the complete contiguous protocol-v2 message range, verify fixed/empty/opaque/repeated size boundaries, prove that each descriptor has at least one legal channel/phase/direction route, and confirm that per-channel payload caps cover every legal message. Coverage-guided fuzz inputs are isolated: mutable reassembly state is recreated for each input so failures reproduce independently of corpus execution order. Each structured input first drives at least one valid, out-of-order multi-fragment tile to completion before mutated/duplicate/state-transition traffic is applied, preventing a corpus that only exercises rejection paths.


Client video packet validation is shared between the production receive loop and unit tests. Non-control frames must match the active session identity and configured visible geometry, and coded dimensions cannot be smaller than visible dimensions. Resize/end-of-stream controls may announce transition geometry with an empty payload; ordinary empty frames are invalid.

## Immediate video feedback

Clients that advertise `WD_CLIENT_CAP_VIDEO_FEEDBACK` and receive
`WD_SERVER_CAP_VIDEO_FEEDBACK` may send `WD_MSG_VIDEO_FEEDBACK` on the
established control channel. The fixed payload identifies the current content
epoch, decoder phase, receive/decode/presentation progress, compressed decode
queue and decoded presentation queue depths, continuous stall/hold ages, and
typed recovery flags. Feedback is monotonic by sequence and stale session or
content-epoch reports are ignored. It supplements, rather than replaces, the
periodic aggregate client statistics.

`NEEDS_KEYFRAME` and `DECODE_OVERLOAD` request in-place video recovery.
`DECODE_FAILURE` and `PUBLISH_FAILURE` are hard failures and permit immediate
tile recovery. `PRESENTATION_STALL` and `AUDIO_SYNC_HOLD` are diagnostic state
signals; they do not by themselves change ownership. When several flags are
combined, hard failure takes precedence over overload. The server acknowledges
recovery indirectly by queuing and transmitting a new keyframe; successful
presentation of that exact frame completes recovery.

## Application launch requests

`WD_MSG_LAUNCH_COMMAND` is a fixed-size, established-session client-to-server control message. It contains the current session ID, connection token, and a NUL-terminated command of at most 255 bytes. An empty command asks the server to rerun its configured `--launch-command` (default `konsole`). Control messages with the wrong session ID or connection token, missing termination, or control characters are rejected. The command executes on the server under `/bin/sh -c`, in the compositor's app-launch environment. The token separates accidental overlapping sessions; it is not authentication. Do not expose the listener to untrusted clients.

## Optional security envelope (planned)

See [security protocol v1](security/specification.md) and its [vectors](security/vectors.md).
The security envelope is independent of application protocol v2. Patch 17
does not change the existing wire ABI or enable encryption.
