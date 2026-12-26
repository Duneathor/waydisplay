# Protocol overview

Both peers must use compatible builds. The application protocol is version 5. Full mode adds a separately versioned security layer. See `include/waydisplay/wd_protocol.h` and the protocol codec for exact field layouts and validation.

1. The control connection selects display geometry, tile parameters, link limits, and media capabilities.
2. The client binds input and selection channels and any negotiated video and audio channels.
3. UDP carries tile fragments with generation summaries and repair requests over control. In TCP mode the reliable control connection carries complete tiles and the server omits summaries.
4. A resize advances the content epoch. The client rejects older content, keeps its last image, and reports presentation after the new content reaches SDL.

The server can receive session-bound launch requests. Those commands run in its compositor environment as the server user. In full mode all traffic is authenticated. In plaintext mode session identifiers keep application messages associated with their session.

See [security protocol v1](security/specification.md) for cryptographic framing, channel binding, UDP validation and rekeying.

## Tile transport negotiation

Upgrade both ends together. Protocol v5 retains a final one-byte `tile_transport` field to the packed client hello (offset 46, size 47) and server configuration (offset 101, size 102). Values are UDP (0), auto (1, offer only) and TCP (2). The selection must match the offer and stays fixed across resizes.

Port numbers belong to the endpoints. The server normally binds TCP and UDP 5000. The client advertises its bound local UDP port in `client_udp_port`. The server returns its main UDP source in `server_udp_port`. Neither peer can infer the other's UDP port from the TCP connection. Independent overrides and a temporary MTU probe socket are supported. Changing the defaults leaves the v5 wire layout unchanged.

Auto uses the main UDP throughput result. An unsuccessful MTU probe alone does not trigger fallback. If the default Linux viewer port is busy, the viewer tries a free local port. If it cannot set up UDP, auto offers TCP directly. If the main probe receives no packets or the authenticated main path times out, auto selects TCP and a UDP-only session fails. TCP-only sessions skip the UDP probes. The legacy port fields stay populated. The normal link cap applies to the initial TCP estimate of 1 MiB/s. A TCP-only offer skips UDP throughput measurement.

`WD_MSG_TCP_TILE` (32) is an established server-to-client control frame. Its body contains the existing tile header, optional input sequence and exactly one complete tile payload (up to 49152 bytes). The packet index is zero, count is one and both lengths must agree. The payload target field carries the TCP limit. The server budgets roughly 100 ms of pending tile traffic with a one-tile minimum and a 512 KiB maximum and retries unsent work through the dirty queue. Input uses a separate TCP connection. A lost TCP segment can delay subsequent tiles and control frames until retransmission. No transport switch occurs mid-session.

## Protocol v5

The Linux client advertises `WD_CLIENT_CAP_COMPACT` and optionally `WD_CLIENT_CAP_FORCE_AUDIO`. The server reports `WD_SERVER_CAP_AUDIO_LIMITED` when it declines audio because of link speed. The negotiated threshold, rate estimator and examples are in the [Linux guide](linux-v5.md).

A generation summary or repair request holds 1–2,048 entries after the unchanged identity, epoch and count fields. A body exactly 10 times the count in bytes contains raw packed entries. A shorter body contains one Zstd frame. Its decoded size must be exactly 10 times the count. It begins with the 16-bit tile ID differences modulo 65,536, starting from zero, then all 64-bit generations in the same order. Integer fields use the existing little-endian layout. Each batch stands alone. A full sweep that exceeds the control budget or batch limit travels as consecutive delta messages. The server only clears completed entries whose generation still matches. See the [compression measurements](generation-compression.md).

`WD_MSG_FILE` (33) travels in either direction on the established selection channel. It carries session ID, connection token, operation, total bytes, offset and rolling checksum. Only DATA carries a body, up to 32 KiB. The client starts by sending an OFFER or a QUERY for the server's OFFER. The receiver issues one READ per block, including its existing prefix checksum. The sender checks the requested prefix against the source, then replies with DATA bearing the updated checksum. DONE follows successful publication. CANCEL stops the exchange. The rolling checksum detects accidental mismatches. Use full security for authenticated transport.

## Automatic video codec selection

The security protocol stays at v1. When video is enabled and a common codec is available, both plaintext and authenticated connections select one codec using the initial link budget. The choice lasts for the session. The existing stream controller adapts cadence and bitrate during playback without changing the negotiated codec.

| Offset | Field | Meaning |
| --- | --- | --- |
| 44 | `video_hw_codecs` | One byte containing the hardware-decodable subset of `video_codecs`. H.265 is bit 0, H.264 bit 1 and AV1 bit 2. |
| 45 | `video_decode_cpus` | One byte estimating available logical CPUs, rounded down to 1, 2, 4 or 8. Zero means unknown or unused. |

The client sets both fields to zero for tiles-only sessions and omits the CPU estimate when all offered codecs have hardware support. CPU estimates come from FFmpeg's `av_cpu_count()` and serve only as scheduling hints. They do not change thread counts. A CPU quota or a busy host can still limit throughput.

The hardware check targets 8-bit 4:2:0, with H.264 High, HEVC Main and AV1 Profile 0. The client checks FFmpeg's VAAPI device configuration and the device's decode entrypoint. For each codec, the server tries NVENC first and requires FFmpeg to produce an immediate keyframe. For VAAPI it checks encode entrypoints when built with libva and performs an FFmpeg test encode. Both backends use the same hardware capability bit for a given codec. A successful probe cannot guarantee a particular resolution will work. Explicit codec and backend restrictions apply before ranking. A single common codec wins automatically. Without a match, the session uses tiles.

The server limits its measured or estimated safe rate by the client's link cap, then uses the video allocation and requested or default bitrate ceiling. It divides that bit budget by width × height × requested frames per second. The following heuristics are configurable in `include/waydisplay/wd_config.h`.

* A shared hardware path always wins. Below 0.08 bits per pixel, prefer AV1 when available. At or above 0.20, prefer H.264. Otherwise prefer HEVC, followed by H.264 and AV1.
* With software on either end, prefer H.264 or HEVC over software AV1. When both are possible, require at least 4 logical CPUs for software HEVC encoding and 2 for software HEVC decoding. Above the pixel rate of 1080p30 those thresholds become 8 and 4. Apply each threshold only on the side running that codec in software. Unknown capacity favors H.264.
* When HEVC has sufficient CPU capacity, prefer hardware encoding, then hardware decoding. Break remaining ties in favor of H.264 at or above 0.20 bits per pixel and HEVC below it.
