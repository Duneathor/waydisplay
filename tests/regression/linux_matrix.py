"""Matched Linux tile sessions for the Arch regression image."""
import argparse
import csv
import json
import os
from pathlib import Path
import platform
import socket
import statistics
import subprocess
import sys
import time

ROOT = Path(__file__).resolve().parent
FPS = (60, 24, 120)


def loopback_rtt():
    # A fresh TCP handshake traverses the qdisc once each way.
    with socket.socket() as listener:
        listener.bind(("127.0.0.1", 0))
        listener.listen()
        times = []
        for _ in range(5):
            start = time.monotonic()
            with socket.create_connection(listener.getsockname(), timeout=6):
                times.append((time.monotonic() - start) * 1000)
                listener.accept()[0].close()
        return round(statistics.median(times), 3)


def run_case(args, fps, transport, busy, seed):
    profile = "wan" if args.wan else ("contention" if busy else "compute")
    name = f"{profile}-{fps}-{transport}"
    directory = args.out / name
    cmd = [sys.executable, ROOT / "tile_latency.py", "linux", transport, "0",
           args.build / "waydisplay_perf_live_workload", directory, str(args.seconds),
           "--compute", "--fps", str(fps), "--seed", str(seed), "--source", args.source, "--warmup", str(args.warmup)]
    workers = []
    row = dict(name=name, status="failed", contention_workers=busy)
    try:
        for _ in range(busy):
            # Hard stop even if this driver dies. Workers share the endpoint CPU set.
            workers.append(subprocess.Popen([sys.executable, "-c",
                f"import time\nend=time.monotonic()+{args.seconds+150}\nwhile time.monotonic()<end: pass"]))
        proc = subprocess.run(cmd, text=True, capture_output=True)
        (args.out / f"{name}.stderr").write_text(proc.stderr)
        if proc.stdout.strip():
            row.update(json.loads(proc.stdout))
        if proc.returncode or any(w.poll() is not None for w in workers):
            raise ValueError("session or load worker failed")
        if args.require_io_uring:
            for endpoint in ("server", "viewer"):
                log = (directory / f"{endpoint}.log").read_text(errors="replace")
                if "using nonblocking sockets" in log or "using recvmmsg" in log:
                    raise ValueError(f"{endpoint} fell back to sockets")
            if transport == "udp" and os.getenv("WAYDISPLAY_UDP_RX") in ("multi", "defer"):
                if not row["multishot_armed"] or row["multishot_retired"]:
                    raise ValueError("requested multishot path was unavailable")
        row["status"] = "passed"
    except (OSError, ValueError) as exc:
        row["error"] = str(exc)
    finally:
        for worker in workers:
            worker.terminate()
            worker.wait()
    return row


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--build", type=Path, default=Path("/work/packaging/arch/src/build-release"))
    parser.add_argument("--out", type=Path, default=Path("/results"))
    parser.add_argument("--seconds", type=int, default=25)
    parser.add_argument("--seed", type=int, default=108060)
    parser.add_argument("--source", choices=("sdl", "shm"), default="shm")
    parser.add_argument("--warmup", type=int, default=7)
    parser.add_argument("--wan", action="store_true", help="require the isolated netem profile")
    parser.add_argument("--require-io-uring", action="store_true")
    args = parser.parse_args()
    if args.warmup < 0:
        parser.error("--warmup must be nonnegative")
    if not 6 <= args.seconds <= 300:
        parser.error("choose 6 to 300 seconds per case")
    args.out.mkdir(exist_ok=True, parents=True)
    if (args.out / "report.json").exists():
        parser.error("use an empty output directory")
    if args.require_io_uring and (os.getenv("WAYDISPLAY_UDP_RX") == "batch" or
                                  any(os.getenv(v) == "1" for v in ("WAYDISPLAY_UDP_GSO", "WAYDISPLAY_UDP_GRO"))):
        parser.error("socket offload and batch experiments require a run without --io-uring")
    cpus = sorted(os.sched_getaffinity(0))[:4]
    os.sched_setaffinity(0, cpus)
    rtt = loopback_rtt()
    report = dict(status="running", kernel=platform.release(), revision=os.getenv("REVISION", "local"),
                  profile="wan" if args.wan else "local", cpus=cpus, seconds=args.seconds, seed=args.seed,
                  primary="1920x1080@60", workload_source=args.source, warmup_s=args.warmup, handshake_median_ms=rtt, cases=[],
                  options={k: v for k, v in os.environ.items() if k in
                           ("WAYDISPLAY_UDP_RX", "WAYDISPLAY_UDP_GRO", "WAYDISPLAY_UDP_GSO",
                            "WAYDISPLAY_CPU_PLACEMENT", "WAYDISPLAY_MEMORY")})
    if args.wan:
        qdisc = subprocess.check_output(["tc", "-j", "qdisc", "show", "dev", "lo"], text=True)
        report["qdisc"] = json.loads(qdisc)
        if not any(q["kind"] == "netem" for q in report["qdisc"]) or not 260 <= rtt <= 500:
            raise RuntimeError(f"expected netem and 300 ms RTT, measured {rtt} ms")
    else:
        data = subprocess.check_output([args.build / "waydisplay_perf_memory"], text=True)
        (args.out / "memory.csv").write_text(data)
        rows = list(csv.DictReader(data.splitlines()))
        if len(rows) != 60 or len({r["checksum"] for r in rows}) != 1:
            raise ValueError("memory benchmark mismatch")
        report["memory"] = "memory.csv"
    dest = args.out / "report.json"

    def save():
        tmp = dest.with_suffix(".tmp")
        tmp.write_text(json.dumps(report, indent=2) + "\n")
        tmp.replace(dest)

    save()
    for busy in ([0] if args.wan else [0, max(1, len(cpus) // 2)]):
        for fps in FPS:
            for transport in ("udp", "tcp"):
                row = run_case(args, fps, transport, busy, args.seed + fps)
                report["cases"].append(row)
                save()
                print(row["name"], row["status"], "source FPS", row.get("source_fps"),
                      "capture FPS", row.get("capture_fps"), "drained FPS", row.get("drained_capture_fps"),
                      "present FPS", row.get("remote_present_fps"), "frame p99 ms", row.get("frame_interval_p99_ms"),
                      "input p99 ms", row.get("input_p99_ms"), flush=True)
    if args.wan:
        report["qdisc_after"] = json.loads(subprocess.check_output(["tc", "-s", "-j", "qdisc", "show", "dev", "lo"]))
    ok = all(r["status"] == "passed" for r in report["cases"])
    report["status"] = "passed" if ok else "failed"
    save()
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
