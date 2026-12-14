# Developer reference

WayDisplay runs a headless wlroots compositor on the server and an SDL viewer on the client. The server owns the remote applications. The client owns presentation and forwards input.

## Streaming

- **Tiles** carry changed regions over UDP. Reliable summaries let the client identify missing generations and request repair.
- **Video** carries encoded frames over a separate reliable channel. Auto mode uses content activity and the link budget. The dirty-area thresholds are 30% for entering video and 15% for leaving it, with separate timers. Capture can slow down within the session FPS ceiling.
- **Resize** keeps the last presented image visible while exact tiles rebuild the new geometry. An active video stream can resume after that recovery.
- **Audio** uses an independent Opus stream. The viewer derives the playback clock locally and uses media timestamps to compare audio and video presentation.
- **Control, input, and clipboard** use separate reliable channels so media backpressure does not block user actions.

When hardware and renderer support it, the server can hand compatible GPU buffers to the video encoder through DMA-BUF/DRM PRIME. CPU-backed capture remains available. Use [Testing](testing.md) to verify the active path on a particular machine.

## Transport and presentation diagnostics

Each asynchronous transport tries io_uring independently. If setup or a required operation is unavailable, the affected transport uses nonblocking sockets. In the UDP sender, a successful flush can leave sent datagrams pending until completion callbacks run. A retryable socket error leaves the first unsent datagram queued. At the queue limit, the sender tries to reap before reporting saturation. See the [ownership tests](testing.md#automated-checks).

With STATS logging and `-v`, distinguish three observations.

- The server's `video-gpu/interval` records GPU capture, export and encoding. Its `zero_copy_pct` divides successful GPU encodes by GPU encode attempts. Frames that never reached an attempt are outside that denominator.
- The viewer's decoder can use VAAPI and still copy decoded frames into system memory. Check decoder selection separately from how SDL displays the result.
- The server's `client/interval` field `gpu_capable` counts client reports advertising DRM PRIME presentation support. Use `client-gpu-present/interval` for reported frame, failure and fallback counts. A missing interval supplies no evidence about that path.

## Ownership

The compositor thread owns wlroots and the scene. The SDL thread owns the window, renderer, and textures. Workers handle networking, encoding and decoding. Generation and content-epoch checks stop stale work from crossing a session or resize. Queues are bounded. An asynchronous send retains the relevant buffer through completion. [Threading contract](threading.md)

## Source of truth

- Defaults and limits live in `include/waydisplay/wd_config.h`.
- Wire framing lives in `include/waydisplay/wd_protocol.h` and its codec helpers. [Protocol overview](protocol.md)
- [Security protocol and ownership](security/specification.md)
- [Build and tests](../BUILDING.md) and [benchmark guide](security/performance-live.md)
