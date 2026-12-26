# Protocol overview

The server and client must both use application protocol **6**. Update both endpoints together. Version 6 rejects earlier versions during connection setup. The application protocol, package release and security protocol have independent version numbers. See the [wire definitions](../include/waydisplay/wd_protocol.h) and [protocol codec](../src/common/wd_protocol_codec.c) for exact field layouts and validation.

1. The control connection selects display geometry, tile parameters, link limits, and media capabilities.
2. The client binds input and selection channels and any negotiated video and audio channels.
3. UDP carries tile fragments with generation summaries and repair requests over control. In TCP mode the reliable control connection carries complete tiles and the server omits summaries.
4. A resize advances the content epoch. The client rejects older content, keeps its last image, and reports presentation after the new content reaches SDL.

The server can receive session-bound launch requests. Those commands run in its compositor environment as the server user. In full mode all traffic is authenticated. In plaintext mode session identifiers keep application messages associated with their session.

See [security protocol v1](security/specification.md) for cryptographic framing, channel binding, UDP validation and rekeying.

## Tile transport negotiation

The one-byte `tile_transport` field ends both the packed client hello (offset 46, size 47) and the server configuration (offset 101, size 102). Values are UDP (0), auto (1, offer only) and TCP (2). The selection must match the offer and stays fixed across resizes.

Port numbers belong to the endpoints. The server normally binds TCP and UDP 5000. The client advertises its bound local UDP port in `client_udp_port`. The server returns its main UDP source in `server_udp_port`. Neither peer can infer the other's UDP port from the TCP connection. Independent overrides and a temporary MTU probe socket are supported. Changing the defaults leaves the v6 wire layout unchanged.

Auto uses the main UDP throughput result. An unsuccessful MTU probe alone does not trigger fallback. If the default Linux viewer port is busy, the viewer tries a free local port. If it cannot set up UDP, auto offers TCP directly. If the main probe receives no packets or the authenticated main path times out, auto selects TCP and a UDP-only session fails. TCP-only sessions skip the UDP probes. The legacy port fields stay populated.

`WD_MSG_TCP_TILE` (32) is an established server-to-client control frame. Its body contains the existing tile header, optional input sequence and exactly one complete tile payload (up to 49152 bytes). The packet index is zero, count is one and both lengths must agree. The payload target field carries the TCP limit. The server budgets roughly 100 ms of pending tile traffic with a one-tile minimum and a 512 KiB maximum and retries unsent work through the dirty queue. Input uses a separate TCP connection. A lost TCP segment can delay subsequent tiles and control frames until retransmission. No transport switch occurs mid-session.

## Link budget and audio

TCP-only sessions start with an estimate of 1 MiB/s. UDP sessions use the throughput probe. The server applies the viewer’s optional `--link` cap in KiB/s before negotiating media.

Below 1,000,000 bytes/s, the server declines automatic audio and reports `WD_SERVER_CAP_AUDIO_LIMITED`. At exactly that rate audio remains eligible. The viewer sets `WD_CLIENT_CAP_FORCE_AUDIO` for `--audio on` and omits the audio offer for `--audio none`. See [Audio on slow connections](command-line.md#audio-on-slow-connections).

In TCP tile mode, a visible viewer reports delivery about once per second. When delivery reaches 60% of the budget, the server increases its estimate by one eighth. With a backlog and delivery below half the budget, the new estimate weights the previous value at 75% and the observed rate adjusted for the media share at 25%. An idle desktop alone does not lower the estimate. The cap still applies. Changes affect scheduling and the pending tile budget. Transport and audio negotiation remain fixed until reconnect.

## Generation summaries and repairs

The viewer advertises compact encoding with `WD_CLIENT_CAP_COMPACT`. Each summary or repair request contains an identity, an epoch, a count and a body of 1 to 2,048 entries. The count determines the uncompressed size at 10 bytes per entry.

| Body size | Representation |
| --- | --- |
| Exactly `10 × count` bytes | Packed pairs of 16-bit tile IDs and 64-bit generations. |
| Less than `10 × count` bytes | One Zstd frame that must decode to exactly `10 × count` bytes. |

The compressed form stores all tile ID differences first, followed by all generations in the same order. Differences start from zero and wrap modulo 65,536. Integers use little-endian byte order. Each batch decodes independently.

A full sweep that exceeds the control budget or batch limit travels as consecutive delta messages. The server clears a completed entry only if its generation still matches. See the [compression measurements](generation-compression.md).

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
