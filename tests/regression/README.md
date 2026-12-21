# Arch regression and performance suite

Run from the repository root on an x86-64 Linux Docker host with BuildKit.

```sh
bash tests/regression/run.sh
```

The default measures **five minutes of live traffic** across twelve independent cases.
Allow additional time for the image build, CTest, component benchmarks, startup,
three seconds of warm-up per case, reconnects and shutdown. Use a shorter run
while changing the harness, or increase the duration for longer samples.

```sh
bash tests/regression/run.sh --seconds 10
JOBS=4 RESULTS_DIR=out/regression/long bash tests/regression/run.sh --seconds 120
```

The argument sets **seconds per case** from 10 to 300. The default is 25.
Results go to a new directory under `out/regression/`. An existing destination
is rejected to keep previous measurements intact. `JOBS` defaults to 4 build
workers. `IMAGE` defaults to `waydisplay-regression:local`.

For a manual GitHub run, put the workflow on the default branch. Under **Actions**
open **Arch regression and performance**, choose **Run workflow**, select the
branch and duration, then download the artifact from the completed run.
The workflow has no automatic triggers. It uploads available diagnostics on
failure and keeps them for 14 days.

## Using host io_uring and VA-API

On a trusted Linux Docker host, choose the same render node that works with
`vainfo` on the host. Each option works independently.

```sh
ls -l /dev/dri/renderD*
bash tests/regression/run.sh --io-uring --vaapi /dev/dri/renderD128
```

* `--io-uring` uses host Python 3 to fetch the SHA-256 pinned Moby seccomp
  v0.3.0 profile from GitHub. It adds only `io_uring_setup`, `io_uring_enter`
  and `io_uring_register` to that profile. The generated `seccomp.json` is
  saved in the output. This replaces Docker's selected profile for this
  container. Use it only where local policy permits the Moby baseline and
  native rings. The suite fails if the secure UDP test skips, a native
  transport benchmark skips, an endpoint reports socket fallback or the
  uncapped tile run lacks ring completions on either peer.
* `--vaapi PATH` gives the builder read/write access to one DRM render node
  and adds its numeric group. The image includes Mesa and Intel media drivers.
  The runner saves `vainfo.log` and matches H.264 High, HEVC Main and AV1
  Profile 0 for encode and decode separately. Each advertised direction is
  required to work in that codec's live case. Other directions use software.
  A failed probe or no matching profile fails the run. Pixman still captures
  frames on the CPU. Use [hardware acceptance](../../docs/hardware-acceptance.md)
  separately for GPU compositing and DRM PRIME export.

Check `summary.json` for `kernel_settings`, `require_io_uring`, `socket_fallbacks`,
`uring_completions`, `render_node` and `vaapi_paths`. The completion counts
include setup and shutdown. A nonzero `io_uring_disabled` sysctl, a parent
seccomp policy, or resource limits can still restrict rings. Rootless Docker
may map the device group differently. Check host device permissions and the
container driver if the host probe succeeds and the container probe fails.
These options are opt-in. The hosted GitHub workflow uses portable defaults.

## What runs

The image builds the checkout with [the Arch PKGBUILD](../../packaging/arch/PKGBUILD)
as an unprivileged builder and installs the resulting Release package. The image
sets `WAYDISPLAY_PACKAGE_REGRESSION=1` and `WAYDISPLAY_PACKAGE_LOG_LEVEL=DEBUG`.
Both build trees include performance targets, lock tracing, io_uring counters and
two-second stats. Normal builds retain the 60-second stats interval. The Debug
tree runs CTest at container startup. The Release tree supplies the benchmarks
and workload. The live runner uses the installed client, server and security tool.

The loopback server binds TCP and UDP 5000. The suite leaves the client
receive port unspecified to exercise automatic selection of a free local
port. The fallback case binds the client on a different loopback address
to simulate a missing UDP path.

The suite first checks report generation, runs CTest, benchmarks synthetic workloads
and tries native UDP and TCP transport benchmarks. The following cases each start
at 800×600 with a requested 60 FPS. By default they use Xvfb, Mesa software Vulkan, the
Pixman compositor and software codecs.

| Case | Security | Exercise |
| --- | --- | --- |
| tiles, tiles-tcp | off | Motion with auto selecting UDP and with forced TCP |
| capped, capped-tcp | off | Same motion with a 512 KiB/s budget verified in the server log |
| input, input-tcp | lite | Reconnect the viewer, inject pointer and keyboard events, resize and correlate presentations |
| full, full-tcp | full | Compare authenticated UDP tiles with tiles on the TLS control channel |
| fallback | full | Bind the client UDP socket to a different loopback address. Require the authenticated UDP path timeout and frames delivered over TCP in auto mode. |
| h264 | full | Force H.264, inject input, resize, check recovery tiles and video resumption |
| h265 | full | Force H.265 and check decoded presentations |
| av1 | full | Force AV1 and check decoded presentations |

The default container has an isolated loopback interface, no external network, published
ports, host display, GPU or host credentials. The build needs network access.
Secure cases generate temporary local credentials. Run trusted checkouts and
review logs before sharing them. Live audio is disabled. Without a PipeWire
service, the server can log a private sink creation error at startup. Separate
audio tests run in CTest.

A failed test, missing measurements, failed negotiation or unclean exit fails the
suite. Each completed step updates the report so later failures retain earlier
results. By default, native transport benchmarks that return 77 because io_uring is
unavailable are listed as skipped. The live sessions can still use sockets.
Check the CTest skip list for hardware and kernel coverage.

## Reading a result

Start with `summary.json`. Each live case checks the server and viewer selections,
including both viewers in reconnect runs. The `tcp_minus_udp` section gives
signed differences for matched pairs. Loopback TX counts both directions and
all channels, including acknowledgements. The 512 KiB/s case compares equal
configured budgets. Uncapped UDP uses a probe estimate while TCP starts at
1 MiB/s. Check presentation rate together with traffic and input latency.
The fallback case uses a regression-build-only loopback bind and needs no
changes to host firewall rules.

Look at measured seconds, failures and skips before
comparing performance. For each live case, check loopback traffic, the number
of inputs correlated versus offered, input latency, presentation cadence, CPU
and memory. Missing input percentiles mean there were no correlated samples.
Use the same machine and build options for timing comparisons. Performance
values are measurements with tracing overhead. There are no fixed speed gates.

| File | Contents |
| --- | --- |
| `report.json` | Schema version, revision, environment, each command and outcome, CTest cases, benchmark samples, endpoint metrics, options, hashes and log indexes |
| `packages.txt`, `build.log`, `run.log`, `ctest.xml` | Installed package versions, build and run transcripts, JUnit results |
| `<case>/manifest.json`, `<case>/results.csv` | Reproducible live run parameters and measurements |
| `<case>/01-*/intervals.json` | Client time windows and server reports from the live runner |
| `<case>/01-*/<endpoint>.jsonl` | One event per log line with line number, timestamp when available, level, group, parsed fields and measurement flag |
| `<case>/01-*/<endpoint>.intervals.json` | Count and last value for every measured interval field, plus minimum and maximum for numeric values |
| `<case>/01-*/<endpoint>.log` | Original log, including startup, teardown, debug messages and lock traces |

The input case measures `reconnected.log` and keeps the initial `client.log` for
diagnostics. `in_window` uses byte offsets at the measurement boundaries.
An interval emitted in the window can include some warm-up traffic. Look for
lock summaries at shutdown outside the window. To inspect capped tile choices,
open `capped/01-plaintext/server.intervals.json` and find `tile-stream/interval`.
For individual samples and any new fields, filter the matching JSONL by group.

`loopback_tx_kib_per_sec` counts the change in Linux loopback TX bytes once
for both directions, including control traffic and IP headers. The client cap
sets the session budget. Loopback does not simulate a physical MTU, packet loss
or a long RTT. Use [live measurements](../../docs/security/performance-live.md)
and [hardware checks](../../docs/hardware-acceptance.md) for those environments.
