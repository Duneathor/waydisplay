# Developer reference

WayDisplay runs a headless wlroots compositor on the server and an SDL viewer on the client. The server owns the remote applications. The client owns presentation and forwards input.

## Streaming

- **Tiles** carry changed regions over UDP. Reliable summaries let the client identify missing generations and request repair.
- **Video** carries encoded frames over a separate reliable channel. Auto mode uses content activity and the link budget. The dirty-area thresholds are 30% for entering video and 15% for leaving it, with separate timers. Capture can slow down within the session FPS ceiling.
- **Resize** keeps the last presented image visible while exact tiles rebuild the new geometry. An active video stream can resume after that recovery.
- **Audio** uses an independent Opus stream. The viewer derives the playback clock locally and uses media timestamps to compare audio and video presentation.
- **Control, input, and clipboard** use separate reliable channels so media backpressure does not block user actions.

When hardware and renderer support it, the server can hand compatible GPU buffers to the video encoder through DMA-BUF/DRM PRIME. CPU-backed capture remains available. Use [Testing](testing.md) to verify the active path on a particular machine.

## Ownership

The compositor thread owns wlroots and the scene. The SDL thread owns the window, renderer, and textures. Workers handle networking, encoding and decoding. Generation and content-epoch checks stop stale work from crossing a session or resize. Queues are bounded. An asynchronous send retains the relevant buffer through completion. [Threading contract](threading.md)

## Source of truth

- Defaults and limits live in `include/waydisplay/wd_config.h`.
- Wire framing lives in `include/waydisplay/wd_protocol.h` and its codec helpers. [Protocol overview](protocol.md)
- [Security protocol and ownership](security/specification.md)
- [Build and tests](../BUILDING.md) and [benchmark guide](security/performance-live.md)
