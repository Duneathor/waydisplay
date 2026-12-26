#pragma once

#include "waydisplay/wd_time.h"

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Configuration ownership
 * -----------------------
 * This header is the single build-time policy surface for both endpoints.
 * Only launch-, connection-, and hardware-specific choices remain available
 * on the command line; see docs/command-line.md for that contract.
 *
 * Knobs use explicit unit suffixes whenever practical: _NS, _US, _MS,
 * _SECONDS, _BYTES, _KIB, _ENTRIES, _PACKETS, _SAMPLES, _HZ, _PERCENT, and
 * _PX.  Values without a unit are ratios, counts, enum-compatible modes, or
 * derived constants.  Change policy here, rebuild, and run the tests rather
 * than adding environment-variable or legacy command-line aliases.
 */

/* Server startup defaults.
 * CLI-overridable: application, listen address, output scale,
 * renderer, and video encoder backend.  Configuration-only: Xwayland and
 * xdg-dialog feature policy.  Scale is stored in thousandths so bounds remain
 * exact in compile-time assertions. */
#define WD_SERVER_DEFAULT_APP_COMMAND           "konsole"
#define WD_SERVER_DEFAULT_LISTEN_IPV4           "0.0.0.0"
#define WD_SERVER_DEFAULT_OUTPUT_SCALE_MILLI    1000u
#define WD_SERVER_MIN_OUTPUT_SCALE_MILLI        250u
#define WD_SERVER_MAX_OUTPUT_SCALE_MILLI        8000u
#define WD_SERVER_DEFAULT_OUTPUT_SCALE          (WD_SERVER_DEFAULT_OUTPUT_SCALE_MILLI / 1000.0)
#define WD_SERVER_MIN_OUTPUT_SCALE              (WD_SERVER_MIN_OUTPUT_SCALE_MILLI / 1000.0)
#define WD_SERVER_MAX_OUTPUT_SCALE              (WD_SERVER_MAX_OUTPUT_SCALE_MILLI / 1000.0)
#define WD_SERVER_IDLE_REFRESH_HZ               60u
#define WD_SERVER_MIN_REFRESH_HZ                1u
#define WD_SERVER_MAX_REFRESH_HZ                1000u
#define WD_SERVER_DEFAULT_RENDERER              "auto"
#define WD_SERVER_DEFAULT_VIDEO_ENCODER_BACKEND "auto"
#define WD_SERVER_DEFAULT_ENABLE_XWAYLAND       1
#define WD_SERVER_DEFAULT_ENABLE_XDG_DIALOG     1

/* Virtual output and tile geometry.
 * WD_DISPLAY_* is the default server output; WD_MAX_RENDER_* is the accepted
 * client/server envelope.  WD_TILE_* is the configuration-only base transport
 * grid.  Compression benchmark mode values are 0=auto, 1=off, 2=attempt, and
 * 3=force; production builds should normally use auto. */
#define WD_DISPLAY_WIDTH  800u
#define WD_DISPLAY_HEIGHT 600u

/* The protocol uses 16-bit base-tile IDs and counts. Keep the advertised
 * render surface within a documented 4K-class envelope that is safely
 * representable by the fixed 16x16 base grid. */
#define WD_MAX_RENDER_WIDTH  4096u
#define WD_MAX_RENDER_HEIGHT 2160u

/* Encoded surfaces may be padded beyond the visible output for codec block
 * alignment, but remain within a small, explicit protocol envelope. */
#define WD_VIDEO_CODED_ALIGNMENT_MAX 64u
#define WD_MAX_VIDEO_CODED_WIDTH                                                                                                           \
    ((((WD_MAX_RENDER_WIDTH) + WD_VIDEO_CODED_ALIGNMENT_MAX - 1u) / WD_VIDEO_CODED_ALIGNMENT_MAX) * WD_VIDEO_CODED_ALIGNMENT_MAX)
#define WD_MAX_VIDEO_CODED_HEIGHT                                                                                                          \
    ((((WD_MAX_RENDER_HEIGHT) + WD_VIDEO_CODED_ALIGNMENT_MAX - 1u) / WD_VIDEO_CODED_ALIGNMENT_MAX) * WD_VIDEO_CODED_ALIGNMENT_MAX)

#define WD_TILE_WIDTH                                     16u
#define WD_TILE_HEIGHT                                    16u
#define WD_SERVER_TILE_COMPRESSION_BENCHMARK_MODE_DEFAULT 0u
#define WD_ZSTD_LEVEL                                     1 /* Zstd level for tile payloads; higher uses more CPU. */

#define WD_BASE_TILE_WIDTH         16u
#define WD_BASE_TILE_HEIGHT        16u
#define WD_MAX_RENDER_BASE_TILES_X (((WD_MAX_RENDER_WIDTH) + WD_BASE_TILE_WIDTH - 1u) / WD_BASE_TILE_WIDTH)
#define WD_MAX_RENDER_BASE_TILES_Y (((WD_MAX_RENDER_HEIGHT) + WD_BASE_TILE_HEIGHT - 1u) / WD_BASE_TILE_HEIGHT)
#define WD_MAX_RENDER_BASE_TILES   (WD_MAX_RENDER_BASE_TILES_X * WD_MAX_RENDER_BASE_TILES_Y)

#define WD_TILES_X     (((WD_DISPLAY_WIDTH) + (WD_TILE_WIDTH) - 1u) / (WD_TILE_WIDTH))
#define WD_TILES_Y     (((WD_DISPLAY_HEIGHT) + (WD_TILE_HEIGHT) - 1u) / (WD_TILE_HEIGHT))
#define WD_TOTAL_TILES (WD_TILES_X * WD_TILES_Y)

#define WD_BYTES_PER_PIXEL 4u

/* Core network defaults and hard limits.
 * Server UDP follows TCP unless overridden.  Timeouts bound handshake/send operations;
 * payload and socket-buffer sizes cap memory and datagram behavior.  Probe
 * target/duration control how much traffic is spent estimating link capacity. */
#define WD_DEFAULT_TCP_PORT                      5000u
#define WD_CLIENT_DEFAULT_UDP_PORT               WD_DEFAULT_TCP_PORT
#define WD_TCP_HANDSHAKE_TIMEOUT_MS              3000L
#define WD_TCP_NEGOTIATION_TIMEOUT_MS            15000L
#define WD_TCP_NEGOTIATION_POLL_SLICE_MS         100u
#define WD_TCP_CONNECTED_SEND_TIMEOUT_MS         3000L
#define WD_TCP_KEEPALIVE_IDLE_SEC                15
#define WD_TCP_KEEPALIVE_INTERVAL_SEC            5
#define WD_TCP_KEEPALIVE_PROBES                  3
#define WD_TCP_USER_TIMEOUT_MS                   15000
#define WD_TCP_NEGOTIATION_FRAME_MAX_LIFETIME_NS ((uint64_t)WD_TCP_HANDSHAKE_TIMEOUT_MS * WD_NSEC_PER_MSEC)
#define WD_TCP_FRAME_IDLE_TIMEOUT_NS             (3000ull * WD_NSEC_PER_MSEC)
#define WD_TCP_FRAME_MAX_LIFETIME_NS             (30000ull * WD_NSEC_PER_MSEC)
#define WD_TCP_MAX_PAYLOAD_SIZE                  (2u * 1024u * 1024u)
#define WD_UDP_PAYLOAD_TARGET                    1400u
#define WD_UDP_SOCKET_BUFFER_BYTES               (16 * 1024 * 1024)
#define WD_MIN_PROBED_UDP_PAYLOAD                512u
#define WD_THROUGHPUT_PROBE_DURATION_MS          1250u

/* Async I/O ownership, memory, and queue sizing.
 * Ring-entry counts control concurrency.  Pending-byte/packet limits bound
 * retained memory.  Drain limits and sleeps bound shutdown latency.  Raising
 * these values may improve burst tolerance at the cost of memory and longer
 * teardown; lowering them increases backpressure and overflow risk. */
#define WD_ASYNC_MIN_RING_ENTRIES                          8u
#define WD_ASYNC_SENDER_DRAIN_LIMIT                        250u
#define WD_ASYNC_SENDER_DRAIN_SLEEP_US                     2000u
#define WD_SERVER_ASYNC_TCP_DEFAULT_PENDING_BYTES          (4ull * 1024ull * 1024ull)
#define WD_SERVER_ASYNC_UDP_PENDING_MULTIPLIER             4u
#define WD_SERVER_ASYNC_UDP_PENDING_MIN_PACKETS            256u
#define WD_SERVER_ASYNC_UDP_PENDING_MAX_PACKETS            4096u
#define WD_CLIENT_ASYNC_TCP_DEFAULT_PENDING_BYTES          (4ull * 1024ull * 1024ull)
#define WD_CLIENT_ASYNC_UDP_DEFAULT_RING_ENTRIES           512u
#define WD_CLIENT_ASYNC_UDP_DEFAULT_PACKET_BYTES           65536u
#define WD_CLIENT_ASYNC_UDP_DEFAULT_DRAIN_BATCH            4096u
#define WD_CLIENT_ASYNC_UDP_COMPLETION_RESERVE             512u
#define WD_CLIENT_TILE_REASSEMBLY_MAX_ACTIVE_ENTRIES       512u
#define WD_CLIENT_TILE_REASSEMBLY_MAX_ACTIVE_PAYLOAD_BYTES (16ull * 1024ull * 1024ull)
#define WD_CLIENT_TILE_REASSEMBLY_MAX_RECYCLED_ENTRIES     64u
#define WD_CLIENT_TILE_REASSEMBLY_MAX_RECYCLED_BUFFERS     8u
#define WD_CLIENT_TILE_REASSEMBLY_INITIAL_RESERVE_ENTRIES  256u

/* Per-channel rings and memory ceilings.  Control favors message count,
 * video favors retained bytes, and UDP favors packet concurrency. */
#define WD_SERVER_CONTROL_TX_RING_ENTRIES         128u
#define WD_SERVER_CONTROL_TX_PENDING_BYTES        (4ull * 1024ull * 1024ull)
#define WD_SERVER_VIDEO_TX_RING_ENTRIES           128u
#define WD_SERVER_VIDEO_TX_PENDING_BYTES          (8ull * 1024ull * 1024ull)
#define WD_SERVER_UDP_TX_RING_ENTRIES             4096u
#define WD_CLIENT_TCP_TX_RING_ENTRIES             128u
#define WD_CLIENT_TCP_TX_PENDING_BYTES            (1024ull * 1024ull)
#define WD_CLIENT_SELECTION_TX_PENDING_BYTES      (4ull * 1024ull * 1024ull)
#define WD_CLIENT_UDP_RX_RING_ENTRIES             512u
#define WD_CLIENT_UDP_RECV_SLACK_BYTES            512u
#define WD_CLIENT_INPUT_TIMESTAMP_HISTORY_ENTRIES 256u
#define WD_NET_LISTEN_BACKLOG                     16
#define WD_NET_PENDING_CONNECTIONS                16u
#define WD_NET_PENDING_PER_SOURCE                 4u
#define WD_NET_ADMISSION_ACCEPT_BUDGET            16u
#define WD_NET_ADMISSION_ACCEPT_RETRY_NS          (100ull * WD_NSEC_PER_MSEC)

/* Session establishment, probe, gap, and repair deadlines. */
#define WD_NET_AUX_CONNECT_BASE_NS            (1000ull * WD_NSEC_PER_MSEC)
#define WD_NET_AUX_CONNECT_MIN_NS             (3000ull * WD_NSEC_PER_MSEC)
#define WD_NET_AUX_CONNECT_MAX_NS             (8000ull * WD_NSEC_PER_MSEC)
#define WD_NET_AUX_CONNECT_RTT_MULTIPLIER     8u
#define WD_NET_AUX_ACCEPT_MARGIN_NS           (500ull * WD_NSEC_PER_MSEC)
#define WD_NET_AUX_ACCEPT_RTT_MULTIPLIER      2u
#define WD_NET_MTU_PROBE_CLIENT_DEADLINE_NS   (500ull * WD_NSEC_PER_MSEC)
#define WD_NET_THROUGHPUT_DEADLINE_PADDING_MS 500u
#define WD_NET_PROBE_STARTUP_DELAY_MS         10u
#define WD_NET_PROBE_RETRY_SLEEP_MS           1u
#define WD_NET_LINK_PROBE_COUNT               8u
#define WD_NET_CLIENT_GAP_GRACE_NS            (50ull * WD_NSEC_PER_MSEC)
#define WD_NET_CLIENT_REPAIR_RETRY_MIN_NS     (10ull * WD_NSEC_PER_MSEC)
#define WD_SERVER_CONNECTION_RANDOM_ATTEMPTS  8u

/* Optional security policy (security protocol v1; see docs/security/specification.md).
 * These are local build-time defaults and ceilings, not wire identifiers.
 * Security mode and identity/trust selection are connection-specific; do not
 * expose these tuning knobs through CLI or environment aliases. The security
 * module is not enabled by defining these values. */
#define WD_SECURITY_IDENTITY_VALIDITY_DAYS      365u
#define WD_SECURITY_IDENTITY_MAX_FILE_BYTES     (64u * 1024u)
#define WD_SECURITY_DEFAULT_REQUIRED            0u
#define WD_SECURITY_PASSWORD_MAX_BYTES          1024u
#define WD_SECURITY_ARGON2_MEMORY_KIB           65536u
#define WD_SECURITY_ARGON2_ITERATIONS           3u
#define WD_SECURITY_ARGON2_PARALLELISM          4u
#define WD_SECURITY_ARGON2_MAX_MEMORY_KIB       262144u
#define WD_SECURITY_ARGON2_MAX_ITERATIONS       10u
#define WD_SECURITY_ARGON2_MAX_LANES            16u
#define WD_SECURITY_CREDENTIAL_MAX_FILE_BYTES   256u
#define WD_SECURITY_AUTH_WORKERS                2u
#define WD_SECURITY_AUTH_PENDING_ENTRIES        4u
#define WD_SECURITY_PENDING_CONNECTIONS         WD_NET_PENDING_CONNECTIONS
#define WD_SECURITY_PENDING_PER_SOURCE          WD_NET_PENDING_PER_SOURCE
#define WD_SECURITY_AUTH_SOURCE_BURST           4u
#define WD_SECURITY_AUTH_GLOBAL_BURST           16u
#define WD_SECURITY_AUTH_SOURCE_REFILL_MS       5000u
#define WD_SECURITY_AUTH_GLOBAL_REFILL_MS       1000u
#define WD_SECURITY_AUTH_RATE_TABLE_ENTRIES     1024u
#define WD_SECURITY_RUNTIME_PROBE_BATCH         32u
#define WD_SECURITY_RUNTIME_POLL_MS             5u
#define WD_SECURITY_CONNECT_TIMEOUT_MS          10000u
#define WD_SECURITY_HANDSHAKE_TIMEOUT_MS        10000u
#define WD_SECURITY_AUTH_TIMEOUT_MS             15000u
#define WD_SECURITY_BIND_TIMEOUT_MS             10000u
#define WD_SECURITY_NEGOTIATION_TIMEOUT_MS      30000u
#define WD_SECURITY_TCP_IO_CHUNK_BYTES          (32u * 1024u)
#define WD_SECURITY_TLS_PENDING_BYTES           (256u * 1024u)
#define WD_SECURITY_PATH_TIMEOUT_MS             5000u
#define WD_SECURITY_PATH_RETRY_MS               1000u
#define WD_SECURITY_PATH_MAX_ATTEMPTS           3u
#define WD_SECURITY_REPLAY_MIN_PACKETS          1024u
#define WD_SECURITY_REPLAY_DEFAULT_PACKETS      65536u
#define WD_SECURITY_REPLAY_MAX_PACKETS          1048576u
#define WD_SECURITY_REPLAY_REORDER_MS           250u
#define WD_SECURITY_REPLAY_MARGIN               2u
#define WD_SECURITY_UDP_REKEY_SOFT_PACKETS      (1ull << 21)
#define WD_SECURITY_UDP_REKEY_HARD_PACKETS      (1ull << 22)
#define WD_SECURITY_UDP_REKEY_SOFT_BYTES        (1ull << 33)
#define WD_SECURITY_UDP_REKEY_HARD_BYTES        (1ull << 34)
#define WD_SECURITY_UDP_REKEY_SOFT_BLOCKS       (1ull << 29)
#define WD_SECURITY_UDP_REKEY_HARD_BLOCKS       (1ull << 30)
#define WD_SECURITY_UDP_REKEY_MAX_FAILED_OPENS  (1ull << 18)
#define WD_SECURITY_UDP_REKEY_SOFT_AGE_SECONDS  3300u
#define WD_SECURITY_UDP_REKEY_HARD_AGE_SECONDS  3600u
#define WD_SECURITY_UDP_REKEY_TIMEOUT_MS        10000u
#define WD_SECURITY_UDP_PREVIOUS_EPOCH_GRACE_MS 1000u
#define WD_SECURITY_TLS_REKEY_SOFT_RECORDS      (1ull << 22)
#define WD_SECURITY_TLS_REKEY_HARD_RECORDS      (1ull << 23)
#define WD_SECURITY_TLS_REKEY_TIMEOUT_MS        10000u
/* Reserve a conservative upper bound on record headers one SSL call can
 * process from the fixed BIO pair plus OpenSSL record staging (read-ahead off).
 * Count even impossible five-byte records for the bound, not just valid TLS. */
#define WD_SECURITY_TLS_REKEY_RECORD_RESERVE (WD_SECURITY_TLS_PENDING_BYTES / 5u + 16384u)

/* Offline production performance harness defaults; not runtime deadlines. */
#define WD_PERF_WARMUP_SECONDS             5u
#define WD_PERF_MEASURE_SECONDS            30u
#define WD_PERF_REPEATS                    5u
#define WD_PERF_MEDIA_SECONDS              300u
#define WD_PERF_MEDIA_DRAIN_SECONDS        5u
#define WD_PERF_VIDEO_FRAME_BYTES          (128u * 1024u)
#define WD_PERF_AUDIO_PACKET_BYTES         256u
#define WD_PERF_SOAK_SECONDS               1800u
#define WD_PERF_MAX_SECONDS                3600u
#define WD_PERF_MAX_REPEATS                100u
#define WD_PERF_SAMPLE_INTERVAL            128u
#define WD_PERF_LATENCY_BUCKETS            4096u
#define WD_PERF_LATENCY_BUCKET_NS          1000u
#define WD_PERF_UDP_PAYLOAD_BYTES          1168u
#define WD_PERF_TRANSPORT_RING             256u
#define WD_PERF_TRANSPORT_BATCH            64u
#define WD_PERF_TRANSPORT_SOCKET_BYTES     (1024u * 1024u)
#define WD_PERF_TRANSPORT_BATCH_TIMEOUT_MS 1000u
#define WD_PERF_TRANSPORT_RX_GRACE_MS      10u
#define WD_PERF_WORKLOAD_SEED              0x57445045u

/* Offline security benchmark defaults only; never used for runtime policy. */
#define WD_SECURITY_BENCH_DEFAULT_WORKERS   1u
#define WD_SECURITY_BENCH_MAX_WORKERS       8u
#define WD_SECURITY_BENCH_DEFAULT_PACKETS   32768u
#define WD_SECURITY_BENCH_MAX_PACKETS       250000u
#define WD_SECURITY_BENCH_WARMUP_PACKETS    1024u
#define WD_SECURITY_BENCH_DEFAULT_REPEATS   3u
#define WD_SECURITY_BENCH_MAX_REPEATS       10u
#define WD_SECURITY_BENCH_SAMPLE_INTERVAL   128u
#define WD_SECURITY_BENCH_WORKING_SET_BYTES (4u * 1024u * 1024u)

/* IPv4 path-MTU discovery policy.
 * *_BYTES values are link MTU candidates; *_PAYLOAD_* values are conservative
 * application payloads after transport overhead.  The list is ordered from
 * optimistic to conservative and is used automatically, not exposed by CLI. */
#define WD_NET_MTU_PROBE_JUMBO_BYTES    9000u
#define WD_NET_MTU_PROBE_LARGE_BYTES    8192u
#define WD_NET_MTU_PROBE_MEDIUM_BYTES   4096u
#define WD_NET_MTU_PROBE_ETHERNET_BYTES 1500u
#define WD_NET_MTU_PROBE_PPPOE_BYTES    1492u
#define WD_NET_MTU_PROBE_TUNNEL_BYTES   1460u
#define WD_NET_MTU_PROBE_PAYLOAD_HIGH   1400u
#define WD_NET_MTU_PROBE_PAYLOAD_MEDIUM 1360u
#define WD_NET_MTU_PROBE_PAYLOAD_LOW    1300u
#define WD_NET_MTU_PROBE_PAYLOAD_FLOOR  1200u

/* Logging, telemetry, and feedback cadence.
 * Sample intervals update internal rates; log intervals control operator
 * output; client feedback and summary promotion determine how quickly the
 * server sees runtime pressure.  Shorter intervals react faster but increase
 * wakeups and control traffic. */
#define WD_STATS_SAMPLE_INTERVAL_NS           WD_NSEC_PER_SEC
/* Shorten only log aggregation. Health checks and feedback keep their regular cadence. */
#ifdef WD_REGRESSION_TELEMETRY
#define WD_STATS_LOG_INTERVAL_NS              (2ull * WD_STATS_SAMPLE_INTERVAL_NS)
#else
#define WD_STATS_LOG_INTERVAL_NS              (60ull * WD_STATS_SAMPLE_INTERVAL_NS)
#endif
#define WD_LOG_RATE_LIMIT_INTERVAL_NS         WD_STATS_SAMPLE_INTERVAL_NS
#define WD_SERVER_STATS_HEALTH_INTERVAL_NS    WD_STATS_SAMPLE_INTERVAL_NS
#define WD_CLIENT_STATS_FEEDBACK_INTERVAL_NS  WD_STATS_SAMPLE_INTERVAL_NS
#define WD_CLIENT_SUMMARY_PROMOTE_INTERVAL_NS (10ull * 1000ull * 1000ull)

/* Tile-generation summary cadence.
 * Full summaries are large and therefore rare; delta summaries carry normal
 * changes.  The clean interval is slower than the active interval to reduce
 * idle control traffic. */
#define WD_GENERATION_SUMMARY_FULL_SANITY_INTERVAL_NS 60000000000ull
#define WD_GENERATION_SUMMARY_DELTA_INTERVAL_NS       50000000ull
#define WD_GENERATION_SUMMARY_CLEAN_DELTA_INTERVAL_NS 200000000ull

/* Adaptive link-profile bounds and repair pressure.
 * RTT, summary, retransmit, and reassembly values are clamped between MIN and
 * MAX with DEFAULT used before measurement.  Pressure percentages decide when
 * gaps/loss justify repair work.  Larger timing values tolerate jitter but
 * delay recovery; smaller values recover faster but can cause duplicate work. */
#define WD_LINK_RTT_MIN_NS     3000000ull
#define WD_LINK_RTT_DEFAULT_NS 100000000ull
#define WD_LINK_RTT_MAX_NS     800000000ull

#define WD_LINK_SUMMARY_GRACE_MIN_NS     150000000ull
#define WD_LINK_SUMMARY_GRACE_DEFAULT_NS 150000000ull
#define WD_LINK_SUMMARY_GRACE_MAX_NS     1200000000ull

#define WD_LINK_RETRANSMIT_REQUEST_INTERVAL_MIN_NS     250000000ull
#define WD_LINK_RETRANSMIT_REQUEST_INTERVAL_DEFAULT_NS 250000000ull
#define WD_LINK_RETRANSMIT_REQUEST_INTERVAL_MAX_NS     1200000000ull

#define WD_LINK_RETRANSMIT_INFLIGHT_MIN_NS     250000000ull
#define WD_LINK_RETRANSMIT_INFLIGHT_DEFAULT_NS 250000000ull
#define WD_LINK_RETRANSMIT_INFLIGHT_MAX_NS     1200000000ull

#define WD_LINK_TILE_REASSEMBLY_MIN_NS     150000000ull
#define WD_LINK_TILE_REASSEMBLY_DEFAULT_NS 250000000ull
#define WD_LINK_TILE_REASSEMBLY_MAX_NS     900000000ull

#define WD_LINK_ACTIVE_SUMMARY_INTERVAL_MIN_NS     50000000ull
#define WD_LINK_ACTIVE_SUMMARY_INTERVAL_DEFAULT_NS WD_GENERATION_SUMMARY_DELTA_INTERVAL_NS
#define WD_LINK_ACTIVE_SUMMARY_INTERVAL_MAX_NS     500000000ull

#define WD_LINK_CLEAN_SUMMARY_INTERVAL_MIN_NS     200000000ull
#define WD_LINK_CLEAN_SUMMARY_INTERVAL_DEFAULT_NS WD_GENERATION_SUMMARY_CLEAN_DELTA_INTERVAL_NS
#define WD_LINK_CLEAN_SUMMARY_INTERVAL_MAX_NS     WD_NSEC_PER_SEC

#define WD_LINK_SUMMARY_BUDGET_PERCENT              5u
#define WD_LINK_RUNTIME_GAP_PRESSURE_MIN_NS         50000000ull
#define WD_LINK_RUNTIME_GAP_PRESSURE_DECAY_PERCENT  75u
#define WD_LINK_STALE_REPAIR_BACKOFF_PERCENT        75u
#define WD_LINK_STALE_REPAIR_BACKOFF_MULTIPLIER     2u
#define WD_LINK_LARGE_SUMMARY_REPAIR_PERCENT        25u
#define WD_LINK_LARGE_SUMMARY_REPAIR_LOSS_SIGNAL_NS 2000000000ull
#define WD_LINK_LARGE_SUMMARY_REPAIR_COOLDOWN_NS    WD_NSEC_PER_SEC
#define WD_CLIENT_REPAIR_RETRY_MAX_NS              (8ull * WD_NSEC_PER_SEC)
#define WD_CLIENT_REPAIR_PRESSURE_PERCENT           25u
#define WD_CLIENT_REPAIR_PRESSURE_MAX_QUEUE_TILES   2048u

/* Client-side link estimators.  Numerator/denominator pairs are EWMA
 * retention weights; deviation and jitter multipliers add conservative
 * headroom without changing protocol timers. */
#define WD_CLIENT_TILE_REASSEMBLY_TIMEOUT_SLACK_NS            (50ull * WD_NSEC_PER_MSEC)
#define WD_CLIENT_TILE_REASSEMBLY_EWMA_OLD_NUMERATOR          7u
#define WD_CLIENT_TILE_REASSEMBLY_EWMA_DENOMINATOR            8u
#define WD_CLIENT_TILE_REASSEMBLY_DEVIATION_OLD_NUMERATOR     3u
#define WD_CLIENT_TILE_REASSEMBLY_DEVIATION_DENOMINATOR       4u
#define WD_CLIENT_TILE_REASSEMBLY_INITIAL_DEVIATION_DIVISOR   2u
#define WD_CLIENT_TILE_REASSEMBLY_DEVIATION_MULTIPLIER        2u
#define WD_CLIENT_TILE_REASSEMBLY_LOSS_DECAY_PERCENT          75u
#define WD_CLIENT_RETRANSMIT_JITTER_INITIAL_DEVIATION_DIVISOR 4u
#define WD_CLIENT_RETRANSMIT_JITTER_STDDEV_MULTIPLIER         2u

/* Audio and automatic-video product policy.
 * Audio values define the negotiated product defaults.  Video dirty coverage
 * and enter/exit durations govern automatic switching between tile and video
 * transport.  These detailed thresholds are intentionally configuration-only. */
#define WD_AUDIO_SAMPLE_RATE_DEFAULT        48000u
#define WD_AUDIO_FRAME_DURATION_MS_DEFAULT  20u
#define WD_AUDIO_FRAME_SAMPLES_DEFAULT      ((WD_AUDIO_SAMPLE_RATE_DEFAULT * WD_AUDIO_FRAME_DURATION_MS_DEFAULT) / WD_MSEC_PER_SEC)
#define WD_AUDIO_TARGET_LATENCY_MS_DEFAULT  20u
#define WD_AUDIO_TARGET_LATENCY_MS_MIN      10u
#define WD_AUDIO_TARGET_LATENCY_MS_MAX      400u
#define WD_AUDIO_AUTO_MIN_BYTES_PER_SECOND  1000000ull
#define WD_AUDIO_BITRATE_MIN                24000u
#define WD_AUDIO_BITRATE_DEFAULT            128000u
#define WD_VIDEO_MIN_DIRTY_PERCENT_DEFAULT  30u
#define WD_VIDEO_MIN_DIRTY_PERCENT_MAX      100u
#define WD_VIDEO_ENTER_SECONDS_DEFAULT      3u
#define WD_VIDEO_ENTER_SECONDS_MAX          60u
#define WD_VIDEO_EXIT_DIRTY_PERCENT_DEFAULT 15u
#define WD_VIDEO_EXIT_DIRTY_PERCENT_MAX     100u
#define WD_VIDEO_EXIT_SECONDS_DEFAULT       30u
#define WD_VIDEO_EXIT_SECONDS_MAX           300u

/* Audio/video pipeline buffering and scheduling.
 * Audio ring/queue values trade latency for underrun tolerance.  Worker/drain
 * timings control wakeups and bounded shutdown.  Client early/late thresholds
 * decide whether video waits for audio or is dropped to catch up. */
#define WD_AUDIO_CAPTURE_RING_MS                    200u
#define WD_AUDIO_TX_QUEUE_MS                        100u
#define WD_AUDIO_TX_MIN_PENDING_BYTES               4096u
#define WD_AUDIO_WORKER_SLEEP_US                    2000u
#define WD_AUDIO_CAPTURE_TIMESTAMP_TOLERANCE_CYCLES 2u
#define WD_AUDIO_CAPTURE_IDLE_DIAGNOSTIC_NS         (10ull * WD_NSEC_PER_SEC)
#define WD_AUDIO_TX_RING_ENTRIES                    64u
#define WD_AUDIO_TX_DRAIN_POLLS                     20u
#define WD_AUDIO_TX_DRAIN_SLEEP_US                  1000u
#define WD_CLIENT_AUDIO_DECODE_QUEUE_CAPACITY       32u
#define WD_AUDIO_CAPTURE_CONNECT_TIMEOUT_SECONDS    3u
#define WD_AUDIO_CAPTURE_PARAM_BUFFER_BYTES         1024u
#define WD_AUDIO_CAPTURE_CHANNEL_TEXT_BYTES         8u
#define WD_AUDIO_CAPTURE_RATE_TEXT_BYTES            16u
#define WD_AUDIO_CAPTURE_NODE_RATE_TEXT_BYTES       24u
#define WD_AUDIO_ROUTING_SINK_MAX                   96u
#define WD_AUDIO_ROUTING_TARGET_MAX                 96u
#define WD_AUDIO_ROUTING_SCOPE_MAX                  64u
#define WD_AUDIO_ROUTING_PULSE_PROPS_MAX            256u
#define WD_AUDIO_ROUTING_PIPEWIRE_PROPS_MAX         512u
#define WD_AUDIO_ENCODER_ENABLE_VBR                 1
#define WD_AUDIO_ENCODER_ENABLE_DTX                 0
#define WD_AUDIO_ENCODER_ENABLE_INBAND_FEC          0
#define WD_AUDIO_ENCODER_SIGNAL_MODE                1u /* 0=auto, 1=music, 2=voice. */
/* Presentation should be near the audio playhead, not inside a 120 ms
 * window. Allow a little more late slack for render/vsync scheduling. */
#define WD_CLIENT_VIDEO_AUDIO_EARLY_MS     15u
#define WD_CLIENT_VIDEO_AUDIO_LATE_MS      30u
#define WD_CLIENT_VIDEO_AUDIO_MAX_RETRY_MS 20u
#define WD_CLIENT_AUDIO_LATE_PACKET_MS     120u

/* Clipboard and primary-selection capture.
 * INITIAL_BYTES is the first allocation for asynchronous reads; TIMEOUT_MS
 * prevents a selection owner from holding compositor resources indefinitely.
 * Protocol payload limits remain in wd_protocol.h. */
#define WD_SELECTION_CAPTURE_INITIAL_BYTES     65536u
#define WD_SELECTION_CAPTURE_TIMEOUT_MS        2000u
#define WD_SELECTION_DELIVERY_TIMEOUT_MS       2000u
#define WD_SELECTION_CAPTURE_GROWTH_MULTIPLIER 2u

/* Encoder implementation policy.
 * Software threads bound CPU parallelism.  GOP controls keyframe cadence.
 * Both hardware encoders share the VAAPI probe geometry and rate.
 * VAAPI pool size and async depth control the
 * number of hardware surfaces and queued operations. */
#define WD_VIDEO_ENCODER_FALLBACK_FPS            60u
#define WD_VIDEO_ENCODER_SOFTWARE_THREADS        4u
#define WD_VIDEO_ENCODER_GOP_SECONDS             1u
#define WD_VIDEO_ENCODER_VAAPI_PROBE_FPS         30u
#define WD_VIDEO_ENCODER_VAAPI_PROBE_BITRATE_KIB 2048u
#define WD_VIDEO_ENCODER_VAAPI_FRAME_POOL_SIZE   8u
#define WD_VIDEO_ENCODER_VAAPI_ASYNC_DEPTH       "1"
#define WD_VIDEO_ENCODER_VAAPI_PROBE_WIDTH       256u
#define WD_VIDEO_ENCODER_VAAPI_PROBE_HEIGHT      256u
#define WD_VIDEO_FFMPEG_FRAME_ALIGNMENT  32u
#define WD_VIDEO_ENCODER_MAX_B_FRAMES            0u
#define WD_VIDEO_ENCODER_SOFTWARE_PRESET         "ultrafast"
#define WD_VIDEO_ENCODER_SOFTWARE_TUNE           "zerolatency"
#define WD_VIDEO_ENCODER_FORCE_IDR_OPTION        "1"
/* NVENC must emit a packet immediately and honor keyframe requests. */
#define WD_VIDEO_ENCODER_NVENC_OPTIONS           "preset=p3:tune=ull:rc=cbr:rc-lookahead=0:delay=0:zerolatency=1:forced-idr=" WD_VIDEO_ENCODER_FORCE_IDR_OPTION
#define WD_VIDEO_ENCODER_NVENC_VBV_FRAMES        2
#define WD_VIDEO_ENCODER_H264_PRIVATE_PARAMS     "repeat-headers=1:sliced-threads=1"
#define WD_VIDEO_ENCODER_H265_PRIVATE_PARAMS     "repeat-headers=1:log-level=warning:pools=none:frame-threads=1"
/* Bound explicit producer waits on a stalled or lost renderer. */
#define WD_CAPTURE_FENCE_TIMEOUT_MS              100
#define WD_VIDEO_SCALER_USE_FAST_BILINEAR        1
#define WD_CLIENT_VIDEO_DECODER_THREADS          1u

/* Automatic codec selection. Bandwidth thresholds are in hundredths of
 * a bit per pixel. CPU thresholds use the logical CPU buckets in the hello. */
#define WD_VIDEO_TIGHT_BPP_X100          8u
#define WD_VIDEO_AMPLE_BPP_X100          20u
#define WD_VIDEO_HEAVY_PIXELS_PER_SECOND (1920ull * 1080ull * 30ull)
#define WD_VIDEO_HEVC_ENCODE_CPUS        4u
#define WD_VIDEO_HEVC_DECODE_CPUS        2u
#define WD_VIDEO_HEVC_HEAVY_ENCODE_CPUS  8u
#define WD_VIDEO_HEVC_HEAVY_DECODE_CPUS  4u

/* Client request defaults and top-level stream budgets.
 * FPS and adaptive UDP rate bounds constrain client requests.  Throughput safety
 * reserves link headroom.  Video bitrate 0 selects the default encoder target.
 * The active video allocation bounds the target on constrained links.
 * Hardware-decode values are enum-compatible client policy modes. */
#define WD_DEFAULT_SESSION_FPS                      60u
#define WD_MAX_SESSION_FPS                          240u
#define WD_STREAM_TOKEN_BURST_DIVISOR               4u
#define WD_UDP_RATE_DEFAULT_BYTES_PER_SECOND        (1024ull * 1024ull)
#define WD_UDP_RATE_MIN_BYTES_PER_SECOND            (25ull * 1024ull)
#define WD_UDP_RATE_MAX_BYTES_PER_SECOND            (1000ull * 1024ull * 1024ull * 1024ull)
#define WD_UDP_THROUGHPUT_SAFETY_PERCENT            85u
#define WD_VIDEO_DEFAULT_BITRATE_KIB_PER_SECOND     8192u
#define WD_VIDEO_DERIVED_BITRATE_MAX_KIB_PER_SECOND 100000u
#define WD_CLIENT_VIDEO_DECODER_AUTO                0u
#define WD_CLIENT_VIDEO_DECODER_SOFTWARE            1u
#define WD_CLIENT_VIDEO_DECODER_VAAPI               2u
#define WD_CLIENT_VIDEO_DECODER_OFF                 3u

/* Stream adaptation and link-health policy.
 * Loss/pressure streaks reduce rate or FPS; sustained good periods increase
 * them.  Recovery/cooldown values prevent oscillation.  Wire tile size is
 * chosen per dirty region from the supported ladder rather than by a CLI mode. */
#define WD_WIRE_TILE_MAX_WIDTH                               128u
#define WD_WIRE_TILE_MAX_HEIGHT                              64u
#define WD_STREAM_LINK_LOSS_SECONDS_TO_DECREASE              2u
#define WD_STREAM_LINK_GOOD_SECONDS_TO_INCREASE              4u
#define WD_STREAM_RATE_PRESSURE_DECREASE_PERCENT             65u
#define WD_STREAM_RATE_INCREASE_PERCENT                      125u
#define WD_STREAM_RATE_INCREASE_MIN_BYTES                    (64ull * 1024ull)
#define WD_STREAM_CLIENT_COMPLETION_MIN_PACKETS              4u
#define WD_STREAM_CLIENT_COMPLETION_LOSS_PERCENT             35u
#define WD_STREAM_CLIENT_RENDER_FPS_PRESSURE_PERCENT         85u
#define WD_STREAM_CLIENT_RENDER_PRESSURE_SECONDS_TO_DECREASE 5u
#define WD_STREAM_MULTIPACKET_LOSS_COOLDOWN_SECONDS          2u
#define WD_STREAM_TILE_RECOVERY_TIMEOUT_SECONDS              5u
#define WD_STREAM_VIDEO_RETRY_COOLDOWN_SECONDS               5u

#define WD_VIDEO_ENCODE_PACING_WARMUP_SAMPLES   4u
#define WD_VIDEO_ENCODE_PACING_HEADROOM_PERCENT 85u

#define WD_STREAM_FPS_MIN                       5u
#define WD_STREAM_HIDDEN_CLIENT_FPS             5u
#define WD_STREAM_FPS_DECREASE_PERCENT          65u
#define WD_STREAM_FPS_PRESSURE_DECREASE_PERCENT 70u
#define WD_STREAM_FPS_INCREASE_PERCENT          140u
#define WD_STREAM_FPS_GOOD_SECONDS_TO_INCREASE  3u

/* Stream workers, compression, and automatic video entry.
 * Thread/result limits bound CPU and queue fan-out.  Compression requires both
 * absolute and percentage savings.  The base tile advisor samples entropy and
 * bypasses repeatedly poor candidates.  Automatic video entry combines dirty
 * coverage, sustained change, wire pressure, and FPS pressure. */
#define WD_STREAM_ENCODER_MAX_THREADS                  4u
#define WD_STREAM_ENCODER_RESERVED_CPUS                1u
#define WD_STREAM_ENCODER_QUEUE_WAVES                  4u
#define WD_STREAM_ENCODER_MAX_RESULTS_PER_JOB          32u
#define WD_STREAM_DIRTY_REGION_STARVATION_NS           (100ull * WD_NSEC_PER_MSEC)
#define WD_STREAM_TILE_COMPRESSION_MIN_SAVINGS_BYTES   64u
#define WD_STREAM_TILE_COMPRESSION_MIN_SAVINGS_PERCENT 3u
#define WD_STREAM_VIDEO_CLIENT_FAILURE_SECONDS         4u
#define WD_STREAM_VIDEO_RECOVERY_TIMEOUT_SECONDS       4u
#define WD_STREAM_VIDEO_RECOVERY_MAX_ATTEMPTS          3u
#define WD_STREAM_VIDEO_DECODE_HEADROOM_PERCENT        85u
#define WD_STREAM_VIDEO_DECODE_EWMA_NEW_NUMERATOR      1u
#define WD_STREAM_VIDEO_DECODE_EWMA_DENOMINATOR        4u
#define WD_STREAM_VIDEO_FPS_DEADBAND                   3u
#define WD_STREAM_VIDEO_OVERLOAD_DECREASE_PERCENT      90u
#define WD_STREAM_VIDEO_FPS_INCREASE_STEP              3u
#define WD_STREAM_VIDEO_FPS_GOOD_SECONDS_TO_INCREASE   15u

/* Connection-level bandwidth allocations. Percentages are nominal class
 * budgets derived from the safe throughput probe. Audio and control are
 * protected classes; unused capacity remains safety headroom unless a later
 * scheduler explicitly lends it to media. */
#define WD_BANDWIDTH_VIDEO_PERCENT                     75u
#define WD_BANDWIDTH_TILE_FRESH_PERCENT                70u
#define WD_BANDWIDTH_TILE_REPAIR_PERCENT               5u
#define WD_BANDWIDTH_AUDIO_PERCENT                     10u
#define WD_BANDWIDTH_CONTROL_PERCENT                   10u
#define WD_BANDWIDTH_OVERHEAD_PERCENT                  5u
#define WD_BANDWIDTH_AUDIO_TRANSPORT_ALLOWANCE_PERCENT 20u

/* Supported wire-tile ladder, largest to base.  Keep endpoints aligned with
 * the protocol geometry and derive counts instead of repeating literals. */
#define WD_TILE_SIZE_LARGE_WIDTH     128u
#define WD_TILE_SIZE_LARGE_HEIGHT    64u
#define WD_TILE_SIZE_MEDIUM_WIDTH    64u
#define WD_TILE_SIZE_MEDIUM_HEIGHT   64u
#define WD_TILE_SIZE_SMALL_WIDTH     32u
#define WD_TILE_SIZE_SMALL_HEIGHT    32u
#define WD_TILE_SIZE_BASE_WIDTH      16u
#define WD_TILE_SIZE_BASE_HEIGHT     16u
#define WD_SUPPORTED_TILE_SIZE_COUNT 4u
#define WD_WIRE_TILE_MAX_BASE_TILES  ((WD_WIRE_TILE_MAX_WIDTH / WD_BASE_TILE_WIDTH) * (WD_WIRE_TILE_MAX_HEIGHT / WD_BASE_TILE_HEIGHT))

/* Tile compressibility advisor and automatic-video thresholds. */
#define WD_TILE_ADVISOR_ENTROPY_SAMPLE_COUNT         64u
#define WD_TILE_ADVISOR_SMALL_PAYLOAD_PIXELS         16u
#define WD_TILE_ADVISOR_MAX_UNIQUE_NUMERATOR         7u
#define WD_TILE_ADVISOR_MAX_UNIQUE_DENOMINATOR       8u
#define WD_TILE_ADVISOR_MIN_ADJACENT_REPEATS         2u
#define WD_TILE_ADVISOR_REPEATED_DELTA_DIVISOR       8u
#define WD_TILE_ADVISOR_BYPASS_PROBE_INTERVAL        16u
#define WD_TILE_ADVISOR_POOR_STREAK_LIMIT            8u
#define WD_TILE_ADVISOR_BYPASS_ATTEMPTS              64u
#define WD_TILE_AUTO_ENTRY_MIN_DIRTY_PERCENT_DEFAULT WD_VIDEO_MIN_DIRTY_PERCENT_DEFAULT
#define WD_TILE_AUTO_ENTRY_CHANGED_FRAMES_PERCENT    25u
#define WD_TILE_AUTO_ENTRY_WIRE_PRESSURE_PERCENT     85u
#define WD_TILE_AUTO_ENTRY_FPS_PRESSURE_PERCENT      85u

/* Link-timer formula coefficients.
 * These multipliers, divisors, and fixed margins turn measured RTT/jitter into
 * summary, retransmit, and reassembly deadlines before clamping to the bounds
 * above. */
#define WD_LINK_PROFILE_JITTER_MULTIPLIER          2u
#define WD_LINK_JITTER_MAX_RTT_DIVISOR             2u
#define WD_LINK_PROBE_JITTER_SPREAD_DIVISOR        2u
#define WD_LINK_PROFILE_SUMMARY_MARGIN_NS          (50ull * WD_NSEC_PER_MSEC)
#define WD_LINK_PROFILE_RETRANSMIT_MARGIN_NS       (100ull * WD_NSEC_PER_MSEC)
#define WD_LINK_PROFILE_REASSEMBLY_RTT_DIVISOR     2u
#define WD_LINK_PROFILE_REASSEMBLY_MARGIN_NS       (150ull * WD_NSEC_PER_MSEC)
#define WD_LINK_PROFILE_ACTIVE_SUMMARY_RTT_DIVISOR 4u
#define WD_LINK_PROFILE_CLEAN_SUMMARY_RTT_DIVISOR  2u
#define WD_LINK_PROFILE_CLEAN_TO_ACTIVE_MULTIPLIER 2u

/* Client window, render loop, decoder queues, and UI behavior.
 * Debounce/wait values trade responsiveness for wakeups.  Upload thresholds
 * choose dirty rectangles versus bounding/full uploads.  Decoder queue
 * capacities are ordered metadata >= decoded >= present.  Context-menu and
 * wheel values are local UI geometry, not protocol policy. */
#define WD_CLIENT_DEFAULT_SESSION_FPS              WD_DEFAULT_SESSION_FPS
#define WD_CLIENT_RESIZE_DEBOUNCE_NS               150000000ull
#define WD_CLIENT_FRAME_DELAY_MS                   8
/* The receive pass never waits for more packets. SDL can group a fresh
 * noninteractive burst across passes, measured from the first completion. */
#define WD_CLIENT_TILE_WAKE_MAX_NS                 (500ull * WD_NSEC_PER_USEC)
#define WD_CLIENT_TILE_BURST_NS                    WD_NSEC_PER_MSEC
#define WD_CLIENT_AUDIO_VIDEO_STARTUP_HOLD_MAX_MS  1000u
#define WD_CLIENT_AUDIO_VIDEO_PLAYING_HOLD_MAX_MS  2000u
#define WD_CLIENT_DIRTY_RECT_FULL_UPLOAD_THRESHOLD 256u
#define WD_CLIENT_DIRTY_RECT_FULL_UPLOAD_PERCENT   60u
/* Render-planning calibration.  Fixed costs are elapsed nanoseconds rather
 * than equivalent pixel counts; the implementation combines them with the
 * measured per-pixel cost. */
/* Render-cost calibration.  Fixed call costs are nanoseconds; per-pixel cost
 * uses Q16 fixed point and an EWMA with clamped samples. */
#define WD_CLIENT_RENDER_COST_MIN_SAMPLES           4u
#define WD_CLIENT_RENDER_DEFAULT_PIXEL_COST_Q16     (1ull << 16u)
#define WD_CLIENT_RENDER_DEFAULT_SNAPSHOT_COST_Q16  (1ull << 16u)
#define WD_CLIENT_TEXTURE_UPDATE_CALL_COST_NS       16384ull
#define WD_CLIENT_TEXTURE_LOCK_CALL_COST_NS         131072ull
#define WD_CLIENT_RENDER_COST_EWMA_OLD_NUMERATOR    7u
#define WD_CLIENT_RENDER_COST_EWMA_DENOMINATOR      8u
#define WD_CLIENT_RENDER_COST_SAMPLE_CLAMP_DIVISOR  4u
#define WD_CLIENT_RENDER_COST_MIN_PIXEL_SAMPLE      (64ull * 1024ull)
#define WD_CLIENT_RENDER_COST_MIN_Q16               (1ull << 8u)
#define WD_CLIENT_RENDER_COST_MAX_Q16               (1000ull << 16u)
#define WD_CLIENT_BOUNDS_UPLOAD_MIN_SAVINGS_PERCENT 15u
#define WD_CLIENT_FULL_UPLOAD_MIN_SAVINGS_PERCENT   20u
/* Client window, framebuffer, decoder, and local UI bounds. */
#define WD_CLIENT_MIN_WINDOW_WIDTH                  256
#define WD_CLIENT_MIN_WINDOW_HEIGHT                 256
#define WD_CLIENT_MAX_FRAMEBUFFER_BYTES             (512ull * 1024ull * 1024ull)
#define WD_CLIENT_VIDEO_METADATA_QUEUE_CAPACITY     64u
#define WD_CLIENT_VIDEO_DECODE_INPUT_QUEUE_CAPACITY 4u
#define WD_CLIENT_VIDEO_DECODED_QUEUE_CAPACITY      8u
#define WD_CLIENT_VIDEO_PRESENT_QUEUE_CAPACITY      6u
#define WD_CLIENT_WHEEL_AXIS_STEP                   60
#define WD_CLIENT_CONTEXT_MENU_PADDING_X            8
#define WD_CLIENT_CONTEXT_MENU_PADDING_Y            7
#define WD_CLIENT_CONTEXT_MENU_ITEM_HEIGHT          20
#define WD_CLIENT_CONTEXT_MENU_WIDTH                184
#define WD_CLIENT_CONTEXT_MENU_TEXT_SCALE           1
#define WD_CLIENT_CONTEXT_MENU_TEXT_X               8
#define WD_CLIENT_CONTEXT_MENU_TEXT_Y               6
#define WD_CLIENT_FRAMEBUFFER_CLEAR_XRGB            0xff202020u
#define WD_CLIENT_CONTEXT_MENU_SHADOW_OFFSET_PX     5
#define WD_CLIENT_CONTEXT_MENU_TEXT_ENABLED_R       242u
#define WD_CLIENT_CONTEXT_MENU_TEXT_ENABLED_G       242u
#define WD_CLIENT_CONTEXT_MENU_TEXT_ENABLED_B       242u
#define WD_CLIENT_CONTEXT_MENU_TEXT_DISABLED_R      135u
#define WD_CLIENT_CONTEXT_MENU_TEXT_DISABLED_G      135u
#define WD_CLIENT_CONTEXT_MENU_TEXT_DISABLED_B      135u
#define WD_CLIENT_CONTEXT_MENU_SHADOW_ALPHA         150u
#define WD_CLIENT_CONTEXT_MENU_BG_R                 26u
#define WD_CLIENT_CONTEXT_MENU_BG_G                 29u
#define WD_CLIENT_CONTEXT_MENU_BG_B                 33u
#define WD_CLIENT_CONTEXT_MENU_BG_ALPHA             248u
#define WD_CLIENT_CONTEXT_MENU_BORDER_R             72u
#define WD_CLIENT_CONTEXT_MENU_BORDER_G             78u
#define WD_CLIENT_CONTEXT_MENU_BORDER_B             86u
#define WD_CLIENT_CONTEXT_MENU_INNER_R              43u
#define WD_CLIENT_CONTEXT_MENU_INNER_G              47u
#define WD_CLIENT_CONTEXT_MENU_INNER_B              53u
#define WD_CLIENT_CONTEXT_MENU_HOVER_R              56u
#define WD_CLIENT_CONTEXT_MENU_HOVER_G              116u
#define WD_CLIENT_CONTEXT_MENU_HOVER_B              186u
#define WD_CLIENT_CONTEXT_MENU_SEPARATOR_R          66u
#define WD_CLIENT_CONTEXT_MENU_SEPARATOR_G          70u
#define WD_CLIENT_CONTEXT_MENU_SEPARATOR_B          76u
/* Client event-loop networking and runtime feedback cadence. */
#define WD_CLIENT_UDP_DRAIN_BATCH                     256u
#define WD_CLIENT_TCP_DRAIN_BATCH                     16u
#define WD_CLIENT_MAX_IDLE_WAIT_NS                    (50ull * WD_NSEC_PER_MSEC)
#define WD_CLIENT_CONFIG_SYNC_WAIT_NS                 (10ull * WD_NSEC_PER_MSEC)
#define WD_CLIENT_RUNTIME_GAP_MIN_SAMPLES             16u
#define WD_CLIENT_FRAMEBUFFER_LOCK_EWMA_OLD_NUMERATOR 7u
#define WD_CLIENT_FRAMEBUFFER_LOCK_EWMA_DENOMINATOR   8u

/* Server compositor, input, and child-process behavior.
 * Move/resize zones and minimum sizes shape interaction.  Frame-service and
 * repair sampling control compositor work cadence.  Input capacities bound
 * queued events.  Repeat settings emulate a keyboard.  Process grace periods
 * bound TERM/KILL shutdown and polling. */
#define WD_FALLBACK_MOVE_ZONE_HEIGHT                  32.0
#define WD_RESIZE_EDGE_ZONE                           8.0
#define WD_MIN_WINDOW_WIDTH                           120u
#define WD_MIN_WINDOW_HEIGHT                          80u
#define WD_XDG_ACTIVATION_TOKEN_TIMEOUT_MS            10000
#define WD_SERVER_FRAME_SERVICE_COMPLETIONS_PER_SENDER 32u
#define WD_SERVER_FRAME_SERVICE_MIN_INTERVAL_MS       1u
#define WD_SERVER_FRAME_SERVICE_MAX_INTERVAL_MS       8u
#define WD_SERVER_READBACK_REGION_CAPACITY            16u
#define WD_SERVER_DIRTY_REGION_HEAP_INITIAL_CAPACITY  16u
#define WD_SERVER_DIRTY_REGION_HEAP_GROWTH_MULTIPLIER 2u
#define WD_SERVER_POINTER_LOG_MOVE_THRESHOLD_PX       24
#define WD_SERVER_POINTER_LOG_INTERVAL_NS             (250ull * WD_NSEC_PER_MSEC)
#define WD_SERVER_STALE_REPAIR_MIN_SAMPLES            16u
#define WD_SERVER_KEY_QUEUE_CAPACITY                  4096u
#define WD_SERVER_POINTER_QUEUE_CAPACITY              4096u
#define WD_SERVER_PRESSED_KEY_CAPACITY                256u
#define WD_SERVER_PRESSED_BUTTON_CAPACITY             32u
#define WD_SERVER_KEYBOARD_REPEAT_RATE_HZ             25u
#define WD_SERVER_KEYBOARD_REPEAT_DELAY_MS            600u
#define WD_SERVER_PROCESS_TERM_GRACE_MS               1000u
#define WD_SERVER_PROCESS_KILL_GRACE_MS               1000u
#define WD_SERVER_PROCESS_POLL_INTERVAL_MS            10u

/* Initial native-surface scene placement.
 * Margins/insets keep new windows visible, cascade values spread peers, and
 * fallback dimensions place dialogs/children that do not provide usable
 * geometry. */
#define WD_SCENE_DIALOG_PARENT_THRESHOLD_PX      160u
#define WD_SCENE_DIALOG_PARENT_INSET_PX          80u
#define WD_SCENE_OUTPUT_MARGIN_X_PX              160u
#define WD_SCENE_OUTPUT_MARGIN_Y_PX              120u
#define WD_SCENE_DIALOG_MIN_WIDTH_PX             320u
#define WD_SCENE_DIALOG_MIN_HEIGHT_PX            200u
#define WD_SCENE_CASCADE_POSITION_COUNT          8u
#define WD_SCENE_CASCADE_STEP_PX                 40u
#define WD_SCENE_CHILD_FALLBACK_WIDTH_PX         480u
#define WD_SCENE_CHILD_FALLBACK_HEIGHT_PX        320u
#define WD_SCENE_CHILD_VERTICAL_POSITION_DIVISOR 3u

/* Xwayland fallback geometry and server-side decorations.
 * Used only when WD_SERVER_DEFAULT_ENABLE_XWAYLAND is enabled and the build
 * contains Xwayland support.  Pixel values define initial visibility and
 * titlebar/button layout. */
#define WD_XWAYLAND_DEFAULT_WIDTH      800u
#define WD_XWAYLAND_DEFAULT_HEIGHT     600u
#define WD_XWAYLAND_MIN_VISIBLE_WIDTH  64u
#define WD_XWAYLAND_MIN_VISIBLE_HEIGHT 48u
#define WD_XWAYLAND_TITLEBAR_HEIGHT    28u
#define WD_XWAYLAND_BUTTON_SIZE        18u
#define WD_XWAYLAND_BUTTON_MARGIN      5u
#define WD_XWAYLAND_BUTTON_GAP         5u
#define WD_XWAYLAND_TITLEBAR_COLOR_R   0.14f
#define WD_XWAYLAND_TITLEBAR_COLOR_G   0.16f
#define WD_XWAYLAND_TITLEBAR_COLOR_B   0.18f
#define WD_XWAYLAND_CLOSE_COLOR_R      0.80f
#define WD_XWAYLAND_CLOSE_COLOR_G      0.18f
#define WD_XWAYLAND_CLOSE_COLOR_B      0.16f
#define WD_XWAYLAND_MAXIMIZE_COLOR_R   0.22f
#define WD_XWAYLAND_MAXIMIZE_COLOR_G   0.62f
#define WD_XWAYLAND_MAXIMIZE_COLOR_B   0.24f
#define WD_XWAYLAND_MINIMIZE_COLOR_R   0.86f
#define WD_XWAYLAND_MINIMIZE_COLOR_G   0.66f
#define WD_XWAYLAND_MINIMIZE_COLOR_B   0.18f

/* Configuration invariants.  Keep these close to the defaults so invalid
 * combinations fail every C and C++ build instead of surfacing at runtime. */
#if defined(__cplusplus)
#define WD_CONFIG_STATIC_ASSERT(condition, message) static_assert((condition), message)
#else
#define WD_CONFIG_STATIC_ASSERT(condition, message) _Static_assert((condition), message)
#endif

WD_CONFIG_STATIC_ASSERT(WD_NET_PENDING_CONNECTIONS > 0u && WD_NET_PENDING_CONNECTIONS <= 1024u && WD_NET_PENDING_PER_SOURCE > 0u &&
                            WD_NET_PENDING_PER_SOURCE <= WD_NET_PENDING_CONNECTIONS && WD_NET_ADMISSION_ACCEPT_BUDGET > 0u &&
                            WD_NET_ADMISSION_ACCEPT_RETRY_NS > 0u,
                        "connection admission limits must be bounded and nonzero");
WD_CONFIG_STATIC_ASSERT(WD_NET_AUX_CONNECT_BASE_NS > 0u && WD_NET_AUX_CONNECT_MIN_NS >= WD_TCP_NEGOTIATION_FRAME_MAX_LIFETIME_NS &&
                            WD_NET_AUX_CONNECT_MIN_NS <= WD_NET_AUX_CONNECT_MAX_NS && WD_NET_AUX_CONNECT_RTT_MULTIPLIER > 0u &&
                            WD_NET_AUX_ACCEPT_RTT_MULTIPLIER > 0u &&
                            WD_NET_AUX_CONNECT_MAX_NS + WD_NET_AUX_ACCEPT_MARGIN_NS +
                                    WD_NET_AUX_ACCEPT_RTT_MULTIPLIER * WD_LINK_RTT_MAX_NS <=
                                (uint64_t)WD_TCP_NEGOTIATION_TIMEOUT_MS * WD_NSEC_PER_MSEC,
                        "invalid auxiliary connection deadline policy");
WD_CONFIG_STATIC_ASSERT(WD_SECURITY_IDENTITY_VALIDITY_DAYS > 0u && WD_SECURITY_IDENTITY_VALIDITY_DAYS <= 3650u &&
                            WD_SECURITY_IDENTITY_MAX_FILE_BYTES >= 16384u && WD_SECURITY_IDENTITY_MAX_FILE_BYTES <= 1048576u,
                        "invalid identity provisioning limits");
WD_CONFIG_STATIC_ASSERT(WD_SECURITY_DEFAULT_REQUIRED <= 1u, "security default must be off or required");
WD_CONFIG_STATIC_ASSERT(WD_SECURITY_PASSWORD_MAX_BYTES > 0u && WD_SECURITY_PASSWORD_MAX_BYTES <= 1024u,
                        "security password policy must fit the v1 wire limit");
WD_CONFIG_STATIC_ASSERT(WD_SECURITY_ARGON2_MEMORY_KIB >= 8u * WD_SECURITY_ARGON2_PARALLELISM && WD_SECURITY_ARGON2_ITERATIONS > 0u &&
                            WD_SECURITY_ARGON2_PARALLELISM > 0u && WD_SECURITY_ARGON2_MEMORY_KIB <= WD_SECURITY_ARGON2_MAX_MEMORY_KIB &&
                            WD_SECURITY_ARGON2_ITERATIONS <= WD_SECURITY_ARGON2_MAX_ITERATIONS &&
                            WD_SECURITY_ARGON2_PARALLELISM <= WD_SECURITY_ARGON2_MAX_LANES &&
                            WD_SECURITY_ARGON2_MAX_MEMORY_KIB <= 262144u && WD_SECURITY_ARGON2_MAX_ITERATIONS <= 10u &&
                            WD_SECURITY_ARGON2_MAX_LANES <= 16u,
                        "Argon2 policy must fit the bounded verifier profile");
WD_CONFIG_STATIC_ASSERT(WD_SECURITY_CREDENTIAL_MAX_FILE_BYTES >= 128u && WD_SECURITY_CREDENTIAL_MAX_FILE_BYTES <= 4096u,
                        "credential file capacity must fit the PHC profile");
WD_CONFIG_STATIC_ASSERT(WD_SECURITY_AUTH_WORKERS > 0u && WD_SECURITY_AUTH_PENDING_ENTRIES > 0u &&
                            WD_SECURITY_AUTH_WORKERS + WD_SECURITY_AUTH_PENDING_ENTRIES <= WD_SECURITY_PENDING_CONNECTIONS &&
                            WD_SECURITY_PENDING_PER_SOURCE > 0u && WD_SECURITY_PENDING_PER_SOURCE <= WD_SECURITY_PENDING_CONNECTIONS &&
                            WD_SECURITY_AUTH_SOURCE_BURST > 0u && WD_SECURITY_AUTH_GLOBAL_BURST > 0u &&
                            WD_SECURITY_AUTH_SOURCE_REFILL_MS > 0u && WD_SECURITY_AUTH_GLOBAL_REFILL_MS > 0u &&
                            WD_SECURITY_AUTH_RATE_TABLE_ENTRIES > 0u,
                        "security admission limits must be bounded and nonzero");
WD_CONFIG_STATIC_ASSERT(WD_SECURITY_CONNECT_TIMEOUT_MS > 0u && WD_SECURITY_HANDSHAKE_TIMEOUT_MS > 0u && WD_SECURITY_AUTH_TIMEOUT_MS > 0u &&
                            WD_SECURITY_BIND_TIMEOUT_MS > 0u && WD_SECURITY_NEGOTIATION_TIMEOUT_MS > 0u &&
                            WD_SECURITY_TLS_PENDING_BYTES >= 65536u && WD_SECURITY_PATH_TIMEOUT_MS > 0u && WD_SECURITY_PATH_RETRY_MS > 0u &&
                            WD_SECURITY_PATH_MAX_ATTEMPTS > 0u && WD_SECURITY_UDP_REKEY_TIMEOUT_MS > 0u &&
                            WD_SECURITY_UDP_PREVIOUS_EPOCH_GRACE_MS > 0u,
                        "security deadlines and buffer limits must allow progress");
WD_CONFIG_STATIC_ASSERT(WD_SECURITY_REPLAY_MIN_PACKETS >= 1024u &&
                            (WD_SECURITY_REPLAY_MIN_PACKETS & (WD_SECURITY_REPLAY_MIN_PACKETS - 1u)) == 0u &&
                            WD_SECURITY_REPLAY_DEFAULT_PACKETS >= WD_SECURITY_REPLAY_MIN_PACKETS &&
                            WD_SECURITY_REPLAY_DEFAULT_PACKETS <= WD_SECURITY_REPLAY_MAX_PACKETS &&
                            WD_SECURITY_REPLAY_MAX_PACKETS <= 1048576u &&
                            (WD_SECURITY_REPLAY_DEFAULT_PACKETS & (WD_SECURITY_REPLAY_DEFAULT_PACKETS - 1u)) == 0u &&
                            (WD_SECURITY_REPLAY_MAX_PACKETS & (WD_SECURITY_REPLAY_MAX_PACKETS - 1u)) == 0u &&
                            WD_SECURITY_REPLAY_REORDER_MS > 0u && WD_SECURITY_REPLAY_MARGIN > 0u,
                        "security replay windows must be bounded powers of two");
WD_CONFIG_STATIC_ASSERT(
    WD_SECURITY_UDP_REKEY_SOFT_PACKETS > 0u && WD_SECURITY_UDP_REKEY_SOFT_PACKETS < WD_SECURITY_UDP_REKEY_HARD_PACKETS &&
        WD_SECURITY_UDP_REKEY_HARD_PACKETS <= (1ull << 22) && WD_SECURITY_UDP_REKEY_SOFT_BYTES > 0u &&
        WD_SECURITY_UDP_REKEY_SOFT_BYTES < WD_SECURITY_UDP_REKEY_HARD_BYTES && WD_SECURITY_UDP_REKEY_HARD_BYTES <= (1ull << 34) &&
        WD_SECURITY_UDP_REKEY_SOFT_BLOCKS > 0u && WD_SECURITY_UDP_REKEY_SOFT_BLOCKS < WD_SECURITY_UDP_REKEY_HARD_BLOCKS &&
        WD_SECURITY_UDP_REKEY_HARD_BLOCKS <= (1ull << 30) && WD_SECURITY_UDP_REKEY_MAX_FAILED_OPENS > 0u &&
        WD_SECURITY_UDP_REKEY_MAX_FAILED_OPENS <= (1ull << 18) &&
        WD_SECURITY_UDP_REKEY_MAX_FAILED_OPENS < WD_SECURITY_UDP_REKEY_HARD_PACKETS && WD_SECURITY_UDP_REKEY_SOFT_AGE_SECONDS > 0u &&
        WD_SECURITY_UDP_REKEY_SOFT_AGE_SECONDS < WD_SECURITY_UDP_REKEY_HARD_AGE_SECONDS && WD_SECURITY_UDP_REKEY_HARD_AGE_SECONDS <= 3600u,
    "UDP key usage must stay within the v1 profile ceilings");
WD_CONFIG_STATIC_ASSERT(WD_SECURITY_TLS_REKEY_SOFT_RECORDS > 0u &&
                            WD_SECURITY_TLS_REKEY_SOFT_RECORDS < WD_SECURITY_TLS_REKEY_HARD_RECORDS &&
                            WD_SECURITY_TLS_REKEY_HARD_RECORDS <= (1ull << 23) &&
                            WD_SECURITY_TLS_REKEY_RECORD_RESERVE <
                                WD_SECURITY_TLS_REKEY_HARD_RECORDS - WD_SECURITY_TLS_REKEY_SOFT_RECORDS &&
                            WD_SECURITY_TLS_REKEY_TIMEOUT_MS > 0u,
                        "TLS record rotation must stay within the v1 profile ceiling");

WD_CONFIG_STATIC_ASSERT(WD_SECURITY_BENCH_DEFAULT_WORKERS > 0u && WD_SECURITY_BENCH_DEFAULT_WORKERS <= WD_SECURITY_BENCH_MAX_WORKERS &&
                            WD_SECURITY_BENCH_MAX_WORKERS <= 8u &&
                            (WD_SECURITY_BENCH_DEFAULT_WORKERS & (WD_SECURITY_BENCH_DEFAULT_WORKERS - 1u)) == 0u &&
                            (WD_SECURITY_BENCH_MAX_WORKERS & (WD_SECURITY_BENCH_MAX_WORKERS - 1u)) == 0u &&
                            WD_SECURITY_BENCH_DEFAULT_PACKETS > 0u && WD_SECURITY_BENCH_DEFAULT_PACKETS <= WD_SECURITY_BENCH_MAX_PACKETS &&
                            WD_SECURITY_BENCH_WARMUP_PACKETS > 0u &&
                            (uint64_t)WD_SECURITY_BENCH_MAX_PACKETS + WD_SECURITY_BENCH_WARMUP_PACKETS <= (1ull << 18) &&
                            WD_SECURITY_BENCH_DEFAULT_REPEATS > 0u && WD_SECURITY_BENCH_DEFAULT_REPEATS <= WD_SECURITY_BENCH_MAX_REPEATS &&
                            WD_SECURITY_BENCH_SAMPLE_INTERVAL > 0u && WD_SECURITY_BENCH_WORKING_SET_BYTES > 0u,
                        "offline benchmark defaults must remain bounded");

WD_CONFIG_STATIC_ASSERT(WD_DEFAULT_TCP_PORT > 0u && WD_DEFAULT_TCP_PORT <= UINT16_MAX, "default TCP port must fit uint16_t");
WD_CONFIG_STATIC_ASSERT(WD_CLIENT_DEFAULT_UDP_PORT > 0u && WD_CLIENT_DEFAULT_UDP_PORT <= UINT16_MAX,
                        "default client UDP port must fit uint16_t");
WD_CONFIG_STATIC_ASSERT(WD_ASYNC_MIN_RING_ENTRIES > 0u && WD_SERVER_CONTROL_TX_RING_ENTRIES >= WD_ASYNC_MIN_RING_ENTRIES &&
                            WD_SERVER_VIDEO_TX_RING_ENTRIES >= WD_ASYNC_MIN_RING_ENTRIES &&
                            WD_CLIENT_TCP_TX_RING_ENTRIES >= WD_ASYNC_MIN_RING_ENTRIES,
                        "async ring defaults must satisfy the implementation minimum");
WD_CONFIG_STATIC_ASSERT(WD_SERVER_ASYNC_UDP_PENDING_MIN_PACKETS <= WD_SERVER_ASYNC_UDP_PENDING_MAX_PACKETS,
                        "server UDP pending bounds must be ordered");
WD_CONFIG_STATIC_ASSERT(WD_NET_MTU_PROBE_PAYLOAD_FLOOR >= WD_MIN_PROBED_UDP_PAYLOAD, "MTU payload floor must satisfy the accepted minimum");
WD_CONFIG_STATIC_ASSERT(WD_SERVER_MIN_OUTPUT_SCALE_MILLI > 0u && WD_SERVER_MIN_OUTPUT_SCALE_MILLI <= WD_SERVER_DEFAULT_OUTPUT_SCALE_MILLI &&
                            WD_SERVER_DEFAULT_OUTPUT_SCALE_MILLI <= WD_SERVER_MAX_OUTPUT_SCALE_MILLI,
                        "server output-scale defaults must be ordered");
WD_CONFIG_STATIC_ASSERT(WD_STREAM_TILE_COMPRESSION_MIN_SAVINGS_PERCENT <= 100u && WD_TILE_AUTO_ENTRY_CHANGED_FRAMES_PERCENT <= 100u &&
                            WD_TILE_AUTO_ENTRY_WIRE_PRESSURE_PERCENT <= 100u && WD_TILE_AUTO_ENTRY_FPS_PRESSURE_PERCENT <= 100u,
                        "stream percentages must be valid");
WD_CONFIG_STATIC_ASSERT(WD_WIRE_TILE_MAX_WIDTH % WD_BASE_TILE_WIDTH == 0u && WD_WIRE_TILE_MAX_HEIGHT % WD_BASE_TILE_HEIGHT == 0u &&
                            WD_WIRE_TILE_MAX_BASE_TILES > 0u && WD_WIRE_TILE_MAX_BASE_TILES <= UINT16_MAX,
                        "wire-tile coverage must fit base-tile storage");
WD_CONFIG_STATIC_ASSERT(WD_TILE_SIZE_LARGE_WIDTH == WD_WIRE_TILE_MAX_WIDTH && WD_TILE_SIZE_LARGE_HEIGHT == WD_WIRE_TILE_MAX_HEIGHT &&
                            WD_TILE_SIZE_BASE_WIDTH == WD_BASE_TILE_WIDTH && WD_TILE_SIZE_BASE_HEIGHT == WD_BASE_TILE_HEIGHT,
                        "supported tile endpoints must match protocol geometry");
WD_CONFIG_STATIC_ASSERT(WD_AUDIO_TARGET_LATENCY_MS_MIN <= WD_AUDIO_TARGET_LATENCY_MS_DEFAULT &&
                            WD_AUDIO_TARGET_LATENCY_MS_DEFAULT <= WD_AUDIO_TARGET_LATENCY_MS_MAX,
                        "audio latency defaults must be ordered");
WD_CONFIG_STATIC_ASSERT(WD_AUDIO_SAMPLE_RATE_DEFAULT > 0u && WD_AUDIO_FRAME_DURATION_MS_DEFAULT > 0u &&
                            (uint64_t)WD_AUDIO_SAMPLE_RATE_DEFAULT * WD_AUDIO_FRAME_DURATION_MS_DEFAULT % WD_MSEC_PER_SEC == 0u &&
                            WD_AUDIO_FRAME_SAMPLES_DEFAULT > 0u,
                        "default audio frame duration must produce an integral sample count");
WD_CONFIG_STATIC_ASSERT(WD_VIDEO_MIN_DIRTY_PERCENT_DEFAULT <= WD_VIDEO_MIN_DIRTY_PERCENT_MAX &&
                            WD_VIDEO_EXIT_DIRTY_PERCENT_DEFAULT <= WD_VIDEO_EXIT_DIRTY_PERCENT_MAX &&
                            WD_VIDEO_MIN_DIRTY_PERCENT_MAX <= 100u && WD_VIDEO_EXIT_DIRTY_PERCENT_MAX <= 100u,
                        "video dirty thresholds must be valid percentages");
WD_CONFIG_STATIC_ASSERT(WD_VIDEO_ENTER_SECONDS_DEFAULT <= WD_VIDEO_ENTER_SECONDS_MAX &&
                            WD_VIDEO_EXIT_SECONDS_DEFAULT <= WD_VIDEO_EXIT_SECONDS_MAX,
                        "video mode durations must be ordered");
WD_CONFIG_STATIC_ASSERT(WD_CLIENT_FRAMEBUFFER_LOCK_EWMA_OLD_NUMERATOR < WD_CLIENT_FRAMEBUFFER_LOCK_EWMA_DENOMINATOR,
                        "framebuffer lock EWMA must retain some new samples");
WD_CONFIG_STATIC_ASSERT(WD_SERVER_KEY_QUEUE_CAPACITY > 0u && WD_SERVER_POINTER_QUEUE_CAPACITY >= 2u &&
                            WD_SERVER_PRESSED_KEY_CAPACITY > 0u && WD_SERVER_PRESSED_BUTTON_CAPACITY > 0u,
                        "input queue capacities must support an atomic pointer click");
WD_CONFIG_STATIC_ASSERT(WD_SERVER_PROCESS_TERM_GRACE_MS > 0u && WD_SERVER_PROCESS_KILL_GRACE_MS > 0u &&
                            WD_SERVER_PROCESS_POLL_INTERVAL_MS > 0u,
                        "process shutdown timing must be bounded");
WD_CONFIG_STATIC_ASSERT(WD_SERVER_MIN_REFRESH_HZ > 0u && WD_SERVER_MIN_REFRESH_HZ <= WD_SERVER_IDLE_REFRESH_HZ &&
                            WD_SERVER_IDLE_REFRESH_HZ <= WD_SERVER_MAX_REFRESH_HZ,
                        "server refresh defaults must be ordered");
WD_CONFIG_STATIC_ASSERT(WD_TILE_WIDTH > 0u && WD_TILE_HEIGHT > 0u, "tile dimensions must be nonzero");
WD_CONFIG_STATIC_ASSERT(WD_SERVER_TILE_COMPRESSION_BENCHMARK_MODE_DEFAULT <= 3u, "tile compression benchmark mode must be valid");
WD_CONFIG_STATIC_ASSERT(WD_BASE_TILE_WIDTH > 0u && WD_BASE_TILE_HEIGHT > 0u, "base tile dimensions must be nonzero");
WD_CONFIG_STATIC_ASSERT(WD_MAX_RENDER_BASE_TILES > 0u && WD_MAX_RENDER_BASE_TILES <= UINT16_MAX,
                        "maximum render surface must fit the 16-bit base-tile grid");
WD_CONFIG_STATIC_ASSERT(WD_TILE_ADVISOR_ENTROPY_SAMPLE_COUNT > 0u && WD_TILE_ADVISOR_MAX_UNIQUE_DENOMINATOR > 0u &&
                            WD_TILE_ADVISOR_REPEATED_DELTA_DIVISOR > 0u && WD_TILE_ADVISOR_BYPASS_PROBE_INTERVAL > 0u,
                        "tile advisor sample counts and divisors must be nonzero");
WD_CONFIG_STATIC_ASSERT(WD_WIRE_TILE_MAX_WIDTH % WD_BASE_TILE_WIDTH == 0u && WD_WIRE_TILE_MAX_HEIGHT % WD_BASE_TILE_HEIGHT == 0u,
                        "wire tile dimensions must align to the base grid");
WD_CONFIG_STATIC_ASSERT(WD_DISPLAY_WIDTH <= WD_MAX_RENDER_WIDTH && WD_DISPLAY_HEIGHT <= WD_MAX_RENDER_HEIGHT,
                        "default display must fit the render envelope");
WD_CONFIG_STATIC_ASSERT(WD_MAX_VIDEO_CODED_WIDTH <= UINT16_MAX && WD_MAX_VIDEO_CODED_HEIGHT <= UINT16_MAX,
                        "coded video envelope must fit wire dimensions");
WD_CONFIG_STATIC_ASSERT(WD_CLIENT_DIRTY_RECT_FULL_UPLOAD_PERCENT <= 100u && WD_CLIENT_BOUNDS_UPLOAD_MIN_SAVINGS_PERCENT <= 100u &&
                            WD_CLIENT_FULL_UPLOAD_MIN_SAVINGS_PERCENT <= 100u,
                        "render percentages must be valid");
WD_CONFIG_STATIC_ASSERT(WD_UDP_THROUGHPUT_SAFETY_PERCENT <= 100u && WD_LINK_SUMMARY_BUDGET_PERCENT <= 100u &&
                            WD_CLIENT_REPAIR_PRESSURE_PERCENT <= 100u,
                        "network percentages must be valid");
WD_CONFIG_STATIC_ASSERT(WD_AUDIO_BITRATE_MIN > 0u && WD_AUDIO_BITRATE_MIN <= WD_AUDIO_BITRATE_DEFAULT,
                        "audio bitrate bounds must be ordered and nonzero");
WD_CONFIG_STATIC_ASSERT(WD_BANDWIDTH_VIDEO_PERCENT + WD_BANDWIDTH_AUDIO_PERCENT + WD_BANDWIDTH_CONTROL_PERCENT +
                                WD_BANDWIDTH_OVERHEAD_PERCENT ==
                            100u,
                        "video bandwidth classes must consume exactly the safe-link budget");
WD_CONFIG_STATIC_ASSERT(WD_BANDWIDTH_TILE_FRESH_PERCENT + WD_BANDWIDTH_TILE_REPAIR_PERCENT + WD_BANDWIDTH_AUDIO_PERCENT +
                                WD_BANDWIDTH_CONTROL_PERCENT + WD_BANDWIDTH_OVERHEAD_PERCENT ==
                            100u,
                        "tile bandwidth classes must consume exactly the safe-link budget");
WD_CONFIG_STATIC_ASSERT(WD_VIDEO_EXIT_DIRTY_PERCENT_DEFAULT < WD_VIDEO_MIN_DIRTY_PERCENT_DEFAULT,
                        "automatic video exit must remain below the entry threshold");
WD_CONFIG_STATIC_ASSERT(WD_MAX_SESSION_FPS <= WD_SERVER_MAX_REFRESH_HZ, "client-selected cadence must fit the compositor refresh range");
WD_CONFIG_STATIC_ASSERT(WD_UDP_RATE_MIN_BYTES_PER_SECOND <= WD_UDP_RATE_DEFAULT_BYTES_PER_SECOND &&
                            WD_UDP_RATE_DEFAULT_BYTES_PER_SECOND <= WD_UDP_RATE_MAX_BYTES_PER_SECOND,
                        "UDP rate defaults must be ordered");
WD_CONFIG_STATIC_ASSERT(WD_CLIENT_VIDEO_METADATA_QUEUE_CAPACITY >= WD_CLIENT_VIDEO_DECODED_QUEUE_CAPACITY &&
                            WD_CLIENT_VIDEO_DECODED_QUEUE_CAPACITY >= WD_CLIENT_VIDEO_PRESENT_QUEUE_CAPACITY,
                        "video queue capacities must be ordered");
WD_CONFIG_STATIC_ASSERT(WD_AUDIO_CAPTURE_RING_MS >= WD_AUDIO_TX_QUEUE_MS, "audio capture buffering must cover the transmit queue");
WD_CONFIG_STATIC_ASSERT(WD_CLIENT_VIDEO_AUDIO_EARLY_MS < WD_CLIENT_VIDEO_AUDIO_LATE_MS,
                        "video early hold must be smaller than the late-drop threshold");
WD_CONFIG_STATIC_ASSERT(WD_VIDEO_ENCODER_FALLBACK_FPS > 0u && WD_VIDEO_ENCODER_SOFTWARE_THREADS > 0u && WD_VIDEO_ENCODER_GOP_SECONDS > 0u,
                        "video encoder defaults must be nonzero");
WD_CONFIG_STATIC_ASSERT(WD_CLIENT_RENDER_COST_EWMA_OLD_NUMERATOR < WD_CLIENT_RENDER_COST_EWMA_DENOMINATOR,
                        "render EWMA must retain less than one full sample");
WD_CONFIG_STATIC_ASSERT(WD_CLIENT_TILE_REASSEMBLY_EWMA_OLD_NUMERATOR < WD_CLIENT_TILE_REASSEMBLY_EWMA_DENOMINATOR &&
                            WD_CLIENT_TILE_REASSEMBLY_DEVIATION_OLD_NUMERATOR < WD_CLIENT_TILE_REASSEMBLY_DEVIATION_DENOMINATOR,
                        "tile reassembly EWMAs must retain new samples");
WD_CONFIG_STATIC_ASSERT(WD_CLIENT_TILE_REASSEMBLY_LOSS_DECAY_PERCENT > 0u && WD_CLIENT_TILE_REASSEMBLY_LOSS_DECAY_PERCENT < 100u,
                        "tile reassembly loss decay must reduce the timeout");
WD_CONFIG_STATIC_ASSERT(WD_CLIENT_TILE_REASSEMBLY_MAX_ACTIVE_ENTRIES > 0u && WD_CLIENT_TILE_REASSEMBLY_MAX_ACTIVE_PAYLOAD_BYTES > 0u &&
                            WD_CLIENT_TILE_REASSEMBLY_INITIAL_RESERVE_ENTRIES <= WD_CLIENT_TILE_REASSEMBLY_MAX_ACTIVE_ENTRIES,
                        "tile reassembly resource bounds must be ordered");
WD_CONFIG_STATIC_ASSERT(WD_SERVER_DIRTY_REGION_HEAP_INITIAL_CAPACITY > 0u && WD_SERVER_DIRTY_REGION_HEAP_GROWTH_MULTIPLIER > 1u,
                        "dirty-region heap growth must make progress");
WD_CONFIG_STATIC_ASSERT(WD_AUDIO_CAPTURE_CONNECT_TIMEOUT_SECONDS > 0u && WD_AUDIO_CAPTURE_PARAM_BUFFER_BYTES > 0u &&
                            WD_CLIENT_AUDIO_DECODE_QUEUE_CAPACITY > 0u,
                        "audio queue and capture defaults must be nonzero");
WD_CONFIG_STATIC_ASSERT(WD_LINK_JITTER_MAX_RTT_DIVISOR > 0u && WD_LINK_PROBE_JITTER_SPREAD_DIVISOR > 0u,
                        "link jitter divisors must be nonzero");
WD_CONFIG_STATIC_ASSERT(WD_VIDEO_ENCODER_VAAPI_PROBE_WIDTH > 0u && WD_VIDEO_ENCODER_VAAPI_PROBE_HEIGHT > 0u &&
                            WD_VIDEO_FFMPEG_FRAME_ALIGNMENT >= 4u &&
                            (WD_VIDEO_FFMPEG_FRAME_ALIGNMENT & (WD_VIDEO_FFMPEG_FRAME_ALIGNMENT - 1u)) == 0u,
                        "video encoder probe geometry must be nonzero");
WD_CONFIG_STATIC_ASSERT(WD_AUDIO_ENCODER_SIGNAL_MODE <= 2u, "audio encoder signal mode must be auto, music, or voice");
WD_CONFIG_STATIC_ASSERT(WD_STREAM_VIDEO_DECODE_EWMA_NEW_NUMERATOR > 0u &&
                            WD_STREAM_VIDEO_DECODE_EWMA_NEW_NUMERATOR < WD_STREAM_VIDEO_DECODE_EWMA_DENOMINATOR,
                        "video decode EWMA must retain both old and new samples");
WD_CONFIG_STATIC_ASSERT(WD_STREAM_VIDEO_FPS_DEADBAND < WD_MAX_SESSION_FPS && WD_STREAM_VIDEO_OVERLOAD_DECREASE_PERCENT > 0u &&
                            WD_STREAM_VIDEO_OVERLOAD_DECREASE_PERCENT < 100u,
                        "video cadence hysteresis and overload reduction must be bounded");
WD_CONFIG_STATIC_ASSERT(WD_STREAM_VIDEO_FPS_INCREASE_STEP > 0u && WD_STREAM_VIDEO_FPS_GOOD_SECONDS_TO_INCREASE > 0u,
                        "video cadence recovery must make bounded forward progress");
WD_CONFIG_STATIC_ASSERT(WD_CLIENT_VIDEO_DECODER_THREADS > 0u, "client video decoder thread count must be nonzero");

WD_CONFIG_STATIC_ASSERT(WD_SECURITY_TCP_IO_CHUNK_BYTES > 0u && WD_SECURITY_TCP_IO_CHUNK_BYTES <= WD_SECURITY_TLS_PENDING_BYTES / 2u,
                        "security socket staging must fit a BIO direction");

#undef WD_CONFIG_STATIC_ASSERT

#ifdef __cplusplus
}
#endif
