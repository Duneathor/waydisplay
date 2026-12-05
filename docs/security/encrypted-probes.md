# Encrypted MTU and throughput probes

The probe owner extends the [validated path](path-validation.md) and uses its
existing AES-256-GCM epoch and replay bitmap. `wd_security_probe.{h,c}` is a
socket-scheduler-independent component. It does not enable secure mode or
introduce a separate benchmark network path. Plaintext negotiation is unchanged.

## Negotiation and accounting

Existing protocol-v2 MTU/throughput START and RESULT frames run inside control
TLS. The control owner admits at most one round of each type, requires the
corresponding validated path, requires MTU (if used) before throughput, and
rejects overlapping rounds, incorrect identity, invalid duration/count/payload,
unsolicited or repeated reports. Active transition is forbidden while a round
is incomplete. The optional MTU path can fail without blocking conservative
main-path operation. MTU is retired after its report commits or on fallback;
retire its key owners and socket only after their outstanding I/O completes.
The existing control negotiation deadline remains the absolute outer bound.

The caller queues START through `wd_security_control_queue`. Begin the send
round after TLS has consumed START and drained its ciphertext; the scheduler
can reuse the existing startup grace (`WD_NET_PROBE_STARTUP_DELAY_MS`) and
should service incoming control before UDP on the client. TCP and UDP can
still reorder, so early or lost datagrams are not counted. No new handshake,
acknowledgement or startup delay is required by the probe component.

Use the normal UDP send slots and their preallocated buffers. Each successful
seal returns one immutable ciphertext datagram and a caller-owned completion
ticket. Only a full successful send completion increments the sent count;
EMSGSIZE, cancellation, short sends and other errors do not. Retries may
reuse identical ciphertext while the ticket remains outstanding. Every new
seal consumes a packet number even if it is never sent. The application must
not copy live tickets, reuse their buffers before completion, or destroy the
path before all tickets retire. A finish call stops new submission immediately;
if completions remain it returns EAGAIN. A valid RESULT that races the final
completions is retained in the control owner (one small control frame, no media
queue), stops further submission and is normalized only after those tickets
retire. Service the control owner after UDP completion even if TCP has no new
readiness. The ordinary control deadline also bounds this deferred report.

The client supplies the actual receiving descriptor, source address, datagram
length and monotonic completion timestamp. The path checks the endpoint, opens
in place using the existing AEAD/replay engine, then checks the inner tile
header, probe class/sentinel, session ID, token, generation, fragment count and
exact payload length. MTU candidate IDs must be unique; throughput fragment
IDs intentionally repeat and count only distinct authenticated crypto sequence
numbers. Invalid authenticated inner frames consume their replay number but
never contribute to results. No packet contents are buffered for statistics.

## MTU and wire lengths

The selected tile-data budget reserves the maximum 44-byte tile header and
32-byte security envelope. For IPv4 link MTU `M`:

* selected payload = `M - 20 - 8 - 32 - 44` (checked, max 65431);
* MTU probe synthetic data = selected payload + 8 (36-byte header);
* actual UDP datagram = selected payload + 44 + 32.

For example, MTU 1500 uses a 1396-byte tile payload, 1404-byte synthetic probe
payload and 1472-byte encrypted UDP datagram. The 65535-byte IPv4 candidate
uses a 65431-byte tile payload and a 65507-byte encrypted UDP datagram. Coarse
payload candidates and conservative fallback deduct the security envelope
exactly once from the existing config values. With no verified MTU result,
the fallback is `WD_NET_MTU_PROBE_PAYLOAD_FLOOR - WD_SECURITY_UDP_OVERHEAD_BYTES`
(1168 bytes with the current config). The MTU socket retains DF. An inflated
report is clamped to the largest successfully submitted candidate no larger
than the claim; an empty result selects fallback. This does not establish
an honest remote receiver or an exact PMTU in the presence of loss.

The client reports after `WD_NET_MTU_PROBE_CLIENT_DEADLINE_NS` or after every
candidate has arrived. Unique authenticated candidates also update mean and
population variance of receive offsets using constant-space Welford
accumulation; the existing client retransmit-grace calculation can consume
these observations, with its configured default when no samples arrive.

## Throughput

Use the selected secure tile payload and the actual 36-byte probe header.
The send interval is `WD_THROUGHPUT_PROBE_DURATION_MS` (1250 ms), with the
existing receive padding. The result counts full UDP datagram bytes, including
the AEAD envelope but excluding IP/UDP headers, and reports the fixed configured
duration. The server bounds bytes by both reported packet count and actual
successful full sends, discards fractional packets, and uses the existing
85% safety factor and minimum/default/maximum link rate policy. No result or
zero data uses the existing default rate. A peer can still lie about delivery
within the observed send budget; report authentication alone cannot prove
its receive capacity. The client grows its replay window, if needed, using a
local observed packet-rate estimate rather than an untrusted report. Crypto
usage ceilings remain enforced for every packet.

## Integration boundary

Production callers must use `wd_security_probe_selected_payload` and
`wd_security_probe_selected_rate`, not the plaintext fallback functions;
pass `wd_security_probe_mtu_timing` to the existing retransmit-grace policy.
Use the public probe interface during negotiation and the bulk tile interface
only after ACTIVE. Existing send/receive scheduling, completion ownership,
actual network rate measurements, production server/client migration, and
key rotation remain integration work. There are no new per-packet heap
allocations, locks, copies, threads, queues, or cryptographic contexts; only
a small ticket per existing send slot and one report frame per round. The
optional replay-window growth occurs once at throughput report preparation,
not in the packet path.
