# Threading contract

WayDisplay favors bounded latency over completing stale work. Thread ownership and lock scope are therefore part of the runtime contract, not implementation details.

## Server

The server uses the Wayland event-loop thread, one network/event thread, one stream-frame worker, bounded tile-compression workers, the video encoder worker, and optional audio workers. Scene damage and wlroots objects are owned exclusively by the Wayland event-loop thread. After readback, the compositor copies the small damage bitmap into the stream-frame mailbox and returns to dispatch; the stream worker owns the stable framebuffer and shadow until that job completes. New scene damage accumulates independently for the next frame. Other threads request a full refresh through the compositor request mailbox and wake the event loop; they never mutate scene-damage fields directly.

`wd_net_state.lock` is the primary cross-thread state lock. The network thread owns connection descriptors, protocol phase, transport queues, and stream-policy mutation. The compositor thread may take the lock only for short input, resize, completion, and policy transfers. It never waits for tile compression or transport submission. The stream-frame worker owns framebuffer comparison and queue servicing, queues a bounded number of compression-worker waves, releases the network lock while waiting, and validates each job generation as completions arrive in finish order. Code holding the network lock must not perform blocking socket I/O, call into PipeWire, or invoke wlroots operations that may dispatch callbacks.

Pre-session control negotiation also uses the incremental reader. Its waits are sliced so the network run-state can cancel shutdown promptly, and both per-frame progress/lifetime limits and an overall negotiation deadline bound slow or stalled peers before established-session descriptor ownership begins.

When more than one server lock is required, acquire them in this order:

1. `wd_net_state.lock`
2. `wd_net_state.video_encoder_lock`
3. worker-private mutexes

Condition-variable waits are the only operations permitted to release and reacquire the primary lock implicitly. Worker completion must publish results under the primary lock and must reject obsolete session, content-epoch, or generation work before submission.

## Client

The SDL/render thread owns SDL objects and presentation. One receive worker polls the control, video, audio, selection, and UDP io_uring completion descriptors. TCP channels use incremental nonblocking readers, and the receive worker performs framing and cheap dispatch only. Dedicated video and optional audio decode workers consume bounded media queues so codec work cannot stall control, selection, or tile reception. A saturated video queue is discarded and decoding resumes from the next keyframe; a saturated audio queue drops new packets rather than extending latency. Transmit queues use io_uring without permanent sender threads. Ring creation fails unless the Linux 5.14-era operations required by that queue are available. Control and input transport failures remain session-fatal; selection receive or async-send failure retires only the selection socket/sender, and the receive worker reattaches that channel to the existing control session. Pending receive state from the retired selection socket is discarded before resynchronization. The session lifecycle owner shuts descriptors down before joining the receive worker and then stops the media workers before destroying codec state.

Single-mutex operations should keep their critical section local. Operations requiring multiple client state mutexes must use `std::scoped_lock`, which performs deadlock-avoiding acquisition, rather than a sequence of nested `std::lock_guard` objects.

The conceptual state order is:

1. session transport mutexes
2. remote-content/configuration state
3. framebuffer and dirty-region state
4. generation and retransmit state
5. video-frame and presentation telemetry state

No thread may call SDL while holding a producer-state mutex. The receive worker
may signal `ClientRenderWake`, but only the render thread consumes and presents
frames. Audio synchronization may discard late video **only while another
decoded frame is already queued**; the sole available decoded frame must be
eligible for presentation even if audio is ahead.

Configuring an audio epoch does not by itself gate video. The first successfully
queued PCM arms at most one `WD_CLIENT_AUDIO_VIDEO_STARTUP_HOLD_MAX_MS` wait, and
later packets cannot restart its timer. Timeout releases that buffering period
permanently. Output-backlog rebasing also releases clock ownership while
preserving the wire sequence/PTS cursor; a confirmed drained underflow resets
the startup state so later PCM may begin a new bounded wait.

## Resize texture lifetime

Only the SDL/render thread creates, activates, or destroys textures. During a
server-configuration resize it keeps the last successfully presented texture
as a fallback and creates the new tile/video textures as pending surfaces.
Receive and decode workers may populate producer state and wake the renderer,
but they cannot activate or free either surface. The render thread commits the
new surface only after fresh content for the current epoch and geometry has
been uploaded and presented successfully, then destroys the fallback. Repeated
configuration changes may replace pending textures but never the visible
fallback.

On the server, planned tile recovery is a framebuffer-generation barrier owned
under `wd_net_state.lock`. Later compositor damage is coalesced while that
barrier drains. A newer resize invalidates the barrier and requests a new
compositor-owned full refresh; asynchronous completions from the older
generation are rejected before they can release recovery or resume video.

## Queue policy

All cross-thread queues are bounded. The compressed video decode-input queue and
the decoded presentation queue have different failure semantics: overflowing
the compressed queue invalidates interframe dependencies and requests a fresh
keyframe, while presentation pressure drops/replaces decoded frames without
resetting the codec. Their telemetry, capacities, and recovery actions must not
be conflated.

Producers must discard obsolete generations and epochs before expensive
processing and again before publication. Immediate video feedback is generated
only after releasing decoder/queue mutexes; the asynchronous control send may
therefore acquire configuration and content-identity locks without reversing
the media lock order. Telemetry is always lower priority than control, input,
retransmit, and media traffic and may be sampled approximately or dropped.


A reconnect is a generation boundary. The network thread clears session-scoped feedback and input-correlation state while holding the network mutex, advances the connection/content identities, then requests a compositor-owned full refresh. Asynchronous frame and tile completions carry those identities and may not update the new session when they complete late.


## Session-boundary concurrency tests

The test suite must exercise shutdown while every client channel is blocked in a socket read, immediate reconnect with descriptor reuse, late completion identities from a previous connection, and concurrent stream-ownership transitions. Completion callbacks may update connection state only when connection, configuration, content, and framebuffer generations all match the current session.


## Media transition coverage

Dependency-light component tests exercise resize, scrub/recovery, mixed-mode, and ownership policy without claiming to execute the complete client/server runtime chain. Runtime seams separately cover bounded handshake reads, the production/default async-TCP teardown path, SDL direct-tile upload/readback, threaded SPSC audio publication, and SDL/Opus playback when those optional dependencies are available. Codec tests reconfigure real encoder/decoder paths across grow, odd-dimension, and shrink transitions; hardware VA-API/GBM coverage remains conditional on an equipped host. Each new content epoch must begin with a keyframe and old-resolution packets must be rejected.

## Asynchronous summary completion ownership

Generation-summary sends capture the four-field stream epoch identity when
queued. Their callbacks always retire sender-level outstanding counts, even
if a connection was replaced, but may refund control budget, clear dirty tiles,
or update input-to-summary telemetry only when the captured identity still
exactly matches the current connection, configuration, content, and framebuffer.
A matching tile-generation number or summary sequence alone is not sufficient
when descriptor numbers or counters can be reused after reconnect.

## Remote keyboard transition boundary

The client discards SDL auto-repeat events. The server classifies the received
remote press/release against its tracked pressed-key set *before* updating XKB
or delivering to the seat. Duplicate presses and unmatched releases must not
produce extra Wayland key events; a full pressed-key set rejects new presses.
This keyboard boundary does not implement relative pointer or fractional scaling;
Xwayland is handled separately by the compositor.
