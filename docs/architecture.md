# WayDisplay architecture

WayDisplay runs a headless wlroots compositor on the server and an SDL viewer on the client. The server owns the remote applications. The client owns presentation and forwards input.

## Streaming

- **Tiles** carry changed regions. UDP uses reliable generation summaries and repair requests. If UDP is unavailable during setup, auto mode sends complete tiles on the existing framed TCP control channel. Input retains its own connection.
- **Video** carries encoded frames over a separate reliable channel. Auto mode uses content activity and the link budget. The dirty-area thresholds are 30% for entering video and 15% for leaving it, with separate timers. Capture can slow down within the session FPS ceiling.
- **Resize** keeps the last presented image visible while exact tiles rebuild the new geometry. An active video stream can resume after that recovery.
- **Audio** uses an independent Opus stream when the [negotiated link budget](protocol.md#link-budget-and-audio) permits it. The viewer derives the playback clock locally and uses media timestamps to compare audio and video presentation.
- **Control, input and selection** use separate TCP connections to one listener. The selection channel carries clipboard and primary selection data. TCP tiles share the control queue. A backlog of tiles can delay visible feedback even while the server continues to receive input.

When hardware and renderer support it, the server can hand compatible GPU buffers to the video encoder through DMA-BUF/DRM PRIME. CPU-backed capture remains available. Use [Testing](testing.md) to verify the active path on a particular machine.

## Performance priorities

Assume bandwidth is usually limited. Compare changes in this order.

1. **Network throughput.** Measure useful updates delivered under a fixed link budget and bytes per equivalent update. Count headers, feedback and repairs. A partial presentation may cover only a few tiles.
2. **Input latency.** Measure from input offer to the first presentation with the matching sequence. Report unmatched events and tail latency.
3. **Graphical correctness.** Verify exact tile recovery, resize, letterboxing and transitions between tiles and video.
4. **CPU, GPU and memory use.** Compare at equivalent delivered work.
5. **Security.** Compare the cost of the configured protection mode while preserving authentication, validation and replay protection.

For fresh updates and repairs, the encoder tries 128×64 first, then 64×64, 32×32 and 16×16. Each branch looks for a payload that fits one UDP datagram or one TCP tile frame and the current byte budget. Only children with selected cells are visited. The payload limit excludes the tile header. The byte budget includes the header, including any input sequence. A smaller path limit at send time can invalidate a queued result.

The server compares visible RGB values in damaged cells and ignores changes confined to XRGB padding. Forced refreshes still send every cell. In automatic mode, once a packet fits, sparse damage can trigger one extra comparison with the smallest aligned square covering every selected cell in that branch. The square wins only if it saves wire bytes. When fresh and repair work overlap in the region, keep the original coverage so a packet can satisfy both queues. A covered repair is retired only after the packet is submitted with a sufficient generation.

Automatic mode measures compression for the larger sizes even after a run of noisy tiles. At 16×16, when raw data fits, the existing entropy and history checks can skip Zstd. Otherwise the encoder tries compression and accepts even small savings when they eliminate fragmentation. The raw and compressed representations share the same tile geometry.

A raw 16×16 tile is 1,024 bytes. If the path allows less and compression cannot make it fit, the base tile still uses reassembly. At the usual 1,200–1,400 byte payload targets even a raw base tile fits. Subdivision can increase total packet count and bytes while keeping each tile independently decodable. The server's `tries_*` counters count candidate sizes inspected, and `payload_splits` counts subdivisions caused by the payload limit. Compare these with sent tile counts by size.

For UDP, the Linux SDL client tracks one summary deadline and one active repair deadline per base tile. The first summary gap starts a grace period for UDP packets that may still arrive. A later summary upgrades the target generation without restarting the clock. A partial-tile timeout can promote a gap immediately. Late arrivals during the initial grace period clear the corresponding hints without sending requests.

Once a request goes out, the client schedules another check using the negotiated retry interval. Consecutive unanswered requests double that interval up to 8 seconds. Newer summaries and fragment timeouts can raise the target but cannot restart or bypass its backoff. The server can return the latest generation and cover multiple base tiles in one wire tile. No new summary is required for a retry. A completely unseen tile still needs a summary or other loss evidence before the first request.

A decoded tile covering the active target suppresses duplicate requests while SDL has its pixels. The active repair stays open until a successful presentation commits that base tile at or above the target generation under the same ownership epoch. A failed or stale presentation cannot commit it. Content and grid resets invalidate the old repair state. The request batch carries the epoch observed when selecting the repairs.

The Linux client publishes each finished tile immediately. The receiver normally wakes SDL at the end of the current nonblocking UDP drain. It checks for a pending wake at packet boundaries during long drains, using a 500 µs budget measured from the first completion that requested a wake. An input-correlated tile requests a wake even if the direct queue already contains work. The receiver never sleeps to fill a batch.

When two or more direct uploads arrive together, the renderer can group them across drains until 1 ms after the first completion. This window overlaps the existing frame interval. Later arrivals cannot extend it. SDL keeps servicing events while waiting. Single uploads, pending local input, input-correlated tiles, local redraws, full uploads, dirty-grid fallback, video and completed repairs bypass this extra grouping. A repair can advance presentation ahead of the normal frame deadline. The renderer spaces priority presentations at least one requested frame interval apart so a loss burst cannot force a separate presentation per tile. Video timing and the complete-surface check after resize still apply. Timer resolution and thread scheduling can make the actual wait longer. The client never requires a complete frame during ordinary tile updates.

The SDL thread copies dense or bounded updates directly into locked texture storage and keeps driver calls outside the framebuffer mutex. It counts upload and presentation time toward the next frame deadline. An incomplete replacement surface keeps the previous texture visible and uses a short interruptible wait instead of polling continuously after that deadline.

## Transport and presentation diagnostics

See [Linux performance](linux-performance.md) for deadline scheduling, TCP queue sampling, UDP receive modes, memory advice and optional GPU presentation.

The server binds its TCP listener and UDP tile socket to the same IPv4 or IPv6 address, normally on port 5000. The optional MTU probe uses a separate temporary UDP socket. The Linux viewer resolves a busy default receive port before sending its hello and retains the negotiated destination across resizes. See [endpoint settings](deployment.md#ports-and-firewall-rules).

The [viewer overlay](command-line.md#viewer-menu-and-clipboard) reuses the one-second telemetry sample. When hidden, it skips text formatting and drawing. Configure with `-DWAYDISPLAY_STATS_OVERLAY=OFF` to omit the menu item, text buffer and rendering code. The scheduler still receives transport feedback.

Check `tile transport: selected=` at setup. Interval logs distinguish `client-udp/interval` from `client-tcp-tiles/interval`. The server reports `udp_tiles` or `tcp_tiles` in `tile-stream/interval`. A change of I/O backend does not change the negotiated transport.

Each asynchronous Linux transport tries io_uring independently. If setup or a required operation is unavailable, the affected transport uses nonblocking sockets. In the UDP sender, a successful flush can leave sent datagrams pending until completion callbacks run. A retryable socket error leaves the first unsent datagram queued. At the queue limit, the sender tries to reap before reporting saturation. See the [ownership tests](testing.md#automated-checks).

With `WAYDISPLAY_PERF_TRACE=1` and `-v`, the client's `perf-frame` line reports the oldest and newest tile completion, the claim time, and entry to and return from `SDL_RenderPresent`, all in monotonic nanoseconds. For the mean wait per completed wire tile across frames, divide the sum of `claim_age_sum_ns` by the sum of `completions`. For mean completion-to-presentation latency, first add `completions * (presented_ns - claimed_ns)` to each frame's age sum. Ignore zero tile timestamps on video frames. These times exclude physical scanout.

With STATS logging and `-v`, distinguish three observations.

- The server's `video-gpu/interval` records DRM PRIME capture, export and encoding. For NVENC, compare `nvenc_prime_ok` with `nvenc_upload_ok` to include CPU snapshots in the denominator. Its `zero_copy_pct` divides successful GPU encodes by GPU encode attempts. Frames that never reached an attempt are outside that denominator.
- The viewer's decoder can use VAAPI and still copy decoded frames into system memory. Check decoder selection separately from how SDL displays the result.
- The server's `client/interval` field `gpu_capable` counts client reports advertising DRM PRIME presentation support. Use `client-gpu-present/interval` for reported frame, failure and fallback counts. A missing interval supplies no evidence about that path.

## NVENC frame ownership

For GPU compositing, CUDA must match the renderer's DRM node by PCI bus ID. The encoder opens a separate GBM/EGL display, loads the driver API at runtime and creates an FFmpeg CUDA pool with NV12 surfaces. A single CUDA kernel reads each 2×2 XRGB or ARGB block through a texture and writes limited-range luma and averaged chroma into that pool. Clamped sampling repeats odd edges. The raw frame stays on the GPU. The encoded bitstream still goes to the CPU for transport.

The encoder waits for the producer's explicit fence or implicit DMA-BUF writer, imports the plane and modifier as an EGL image and registers it read-only with CUDA. It synchronizes before releasing the texture, registration, image and pinned source. Each frame gets its own import. The CUDA context, compiled kernel and output pool survive across frames. CPU snapshots are still possible during startup, capture backoff or while a previous buffer is pinned.

A failed direct import disables that path for the codec until session reset or an epoch change. The worker backs off GPU capture and restarts on the next snapshot with a keyframe. Forced NVENC can still use uploads. Automatic selection can also move to VAAPI or software. The capability handshake and wire format stay unchanged.

## Ownership

The compositor thread owns wlroots and the scene. The SDL thread owns the window, renderer, and textures. Workers handle networking, encoding and decoding. Generation and content-epoch checks stop stale work from crossing a session or resize. Queues are bounded. An asynchronous send retains the relevant buffer through completion. [Threading contract](threading.md)

## Source of truth

- Defaults and limits live in `include/waydisplay/wd_config.h`.
- Wire framing lives in `include/waydisplay/wd_protocol.h` and its codec helpers. [Protocol overview](protocol.md)
- [Security protocol and ownership](security/specification.md)
- [Build and tests](../BUILDING.md) and [benchmark guide](security/performance-live.md)
