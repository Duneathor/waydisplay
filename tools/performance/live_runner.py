#!/usr/bin/env python3
"""Run the compositor and SDL viewer on one Linux desktop and retain benchmark data."""

import argparse
import csv
import hashlib
import json
import math
import os
from pathlib import Path
import platform
import re
import shlex
import signal
import subprocess
import sys
import time

PROFILES = ("plaintext", "required")
WORKLOAD_READY = "perf-workload-ready"
FRAME = re.compile(r"perf-frame: presented_ns=(\d+)")
INPUT = re.compile(r"perf-input: sequence=(\d+) offered_ns=(\d+) queued=([01])")
PRESENT = re.compile(r"perf-present: sequence=(\d+) presented_ns=(\d+)")


class RunFailure(RuntimeError):
    pass


def file_hash(path):
    with path.open("rb") as stream:
        sha256 = hashlib.sha256()
        for chunk in iter(lambda: stream.read(1024 * 1024), b""):
            sha256.update(chunk)
        return sha256.hexdigest()


class Endpoint:
    def __init__(self, argv, log, *, env=None, own_group=False):
        self.log = log
        self.own_group = own_group
        with log.open("wb") as output:
            self.process = subprocess.Popen(argv, stdin=subprocess.DEVNULL, stdout=output,
                                            stderr=subprocess.STDOUT, env=env, start_new_session=own_group)
        self.offset = 0
        self.pending = b""
        self.workload_pid = None

    def lines(self):
        with self.log.open("rb") as stream:
            stream.seek(self.offset)
            data = self.pending + stream.read()
            self.offset = stream.tell()
        records = data.split(b"\n")
        self.pending = records.pop()
        return [line.decode("utf-8", errors="replace") for line in records]

    def failure(self, message):
        with self.log.open("rb") as stream:
            size = self.log.stat().st_size
            stream.seek(max(0, size - 4096))
            tail = stream.read().decode("utf-8", errors="replace").splitlines()[-8:]
        details = "\n".join(line if len(line) <= 240 else line[:237] + "..." for line in tail)
        return RunFailure(f"{message}. See {self.log}" + (f"\n{details}" if details else ""))

    def check(self):
        code = self.process.poll()
        if code is not None:
            raise self.failure(f"{self.log.stem} exited with status {code}")
        if self.workload_pid is not None:
            try:
                process_stats(self.workload_pid)
            except (FileNotFoundError, ProcessLookupError):
                raise self.failure("compositor workload exited") from None

    def stop(self, timeout=5):
        if self.process.poll() is not None:
            return
        self.process.terminate()
        try:
            self.process.wait(timeout=timeout)
        except subprocess.TimeoutExpired:
            if self.own_group:
                os.killpg(self.process.pid, signal.SIGKILL)
            else:
                self.process.kill()
            self.process.wait()


def diagnostic_endpoint(args, argv, log, *, env=None, own_group=False):
    env = dict(os.environ if env is None else env)
    if args.diagnostics == "memcheck":
        argv = ["valgrind", "--tool=memcheck", "--track-origins=yes", "--num-callers=30",
                "--vex-guest-max-insns=16", "--vex-iropt-level=0", "--error-exitcode=99",
                "--keep-debuginfo=yes", "--leak-check=full", "--errors-for-leak-kinds=definite,indirect",
                "--trace-children=no", f"--log-file={log.with_suffix('.memcheck.log').resolve()}", *argv]
    elif args.diagnostics == "sanitizers":
        env.update(ASAN_OPTIONS="detect_leaks=1:halt_on_error=1",
                   UBSAN_OPTIONS="print_stacktrace=1:halt_on_error=1")
        # Preserve load addresses for libraries that dlclose removes before LSan runs.
        env.update(LD_DEBUG="files", LD_DEBUG_OUTPUT=str(log.with_suffix(".loader").resolve()))
    return Endpoint(argv, log, env=env, own_group=own_group)


def check_diagnostic_exit(args, endpoint):
    if endpoint.process.returncode != 0:
        raise endpoint.failure(f"diagnostic shutdown returned {endpoint.process.returncode}")
    if args.diagnostics == "memcheck":
        report = endpoint.log.with_suffix('.memcheck.log')
        if not report.is_file() or not re.search(r"ERROR SUMMARY: 0 errors from 0 contexts", report.read_text(errors="replace")):
            raise RunFailure(f"missing or non-clean Memcheck summary: {report}")
    elif re.search(r"AddressSanitizer|LeakSanitizer|UndefinedBehaviorSanitizer|runtime error:", endpoint.log.read_text(errors="replace")):
        raise endpoint.failure("sanitizer report detected")


def process_stats(pid):
    # comm can contain spaces or parentheses. Fields after the last ')' start at field 3.
    fields = Path(f"/proc/{pid}/stat").read_text().rsplit(")", 1)[1].split()
    if fields[0] in ("Z", "X"):
        raise ProcessLookupError(pid)
    return {"ticks": int(fields[11]) + int(fields[12]),
            "rss_bytes": int(fields[21]) * os.sysconf("SC_PAGE_SIZE")}


def observe_server(server):
    ready = workload_ready = False
    for line in server.lines():
        if "perf-workload-error:" in line:
            raise server.failure("workload reported an error")
        launch = re.search(r"launched app pid=(\d+) process_group=", line)
        if launch and server.workload_pid is None:
            server.workload_pid = int(launch[1])
        ready |= "server ready: tcp=" in line
        workload_ready |= WORKLOAD_READY in line
    server.check()
    return ready, workload_ready


def wait_until(probe, seconds, label):
    deadline = time.monotonic() + seconds
    while True:
        if probe():
            return
        remaining = deadline - time.monotonic()
        if remaining <= 0:
            raise RunFailure(f"timed out waiting for {label}")
        time.sleep(min(remaining, 0.05))


def current_metrics(path, start_ns, end_ns, input_timeout_ns):
    offered = {}
    presented = {}
    frames = 0
    with path.open(errors="replace") as stream:
        for line in stream:
            if match := FRAME.search(line):
                frames += start_ns <= int(match[1]) < end_ns
            elif match := INPUT.search(line):
                sequence, timestamp, queued = map(int, match.groups())
                if start_ns <= timestamp < end_ns:
                    offered[sequence] = (timestamp, queued)
            elif match := PRESENT.search(line):
                sequence, timestamp = map(int, match.groups())
                presented.setdefault(sequence, timestamp)
    latencies = []
    queue_rejected = 0
    for sequence, (offered_ns, queued) in offered.items():
        if not queued:
            queue_rejected += 1
            continue
        presented_ns = presented.get(sequence)
        if presented_ns is not None and 0 <= presented_ns - offered_ns <= input_timeout_ns:
            latencies.append((presented_ns - offered_ns) / 1e6)
    latencies.sort()
    metrics = {
        "trace_status": "available",
        "remote_presents": frames,
        "remote_present_fps": frames / ((end_ns - start_ns) / 1e9),
        "inputs_offered": len(offered),
        "inputs_rejected": queue_rejected,
        "inputs_correlated": len(latencies),
        "inputs_without_correlation": len(offered) - queue_rejected - len(latencies),
    }
    for key, quantile in (("p50", .5), ("p95", .95), ("p99", .99), ("p999", .999)):
        metrics[f"input_{key}_ms"] = latencies[math.ceil(len(latencies) * quantile) - 1] if latencies else None
    return metrics


def interval_metrics(path, start_offset, end_offset):
    """Keep common client counters for complete log intervals inside the window."""
    seen = set()
    totals = {}
    patterns = {
        "udp_packets": re.compile(r"client-udp/interval: pkts=(\d+)"),
        "remote_presents": re.compile(r"client-render/interval: .*?\bremote_frames=(\d+)"),
    }
    with path.open("rb") as stream:
        preceding_byte = b"\n"
        if start_offset:
            stream.seek(start_offset - 1)
            preceding_byte = stream.read(1)
        lines = stream.read(end_offset - start_offset).split(b"\n")
    # Boundary offsets can fall inside a write made by the client.
    start_line = 0 if preceding_byte == b"\n" else 1
    for raw in lines[start_line:-1]:
        line = raw.decode("utf-8", errors="replace")
        for key, pattern in patterns.items():
            if match := pattern.search(line):
                if key in seen:
                    totals[f"interval_{key}"] = totals.get(f"interval_{key}", 0) + int(match[1])
                    totals[f"interval_{key}_samples"] = totals.get(f"interval_{key}_samples", 0) + 1
                seen.add(key)
    return totals


def run_profile(args, spec, profile, directory, run):
    server = client = driver = None
    workload_ready = False
    try:
        server = diagnostic_endpoint(args, spec["server"], directory / "server.log", own_group=True)

        def server_ready():
            nonlocal workload_ready
            ready, workload = observe_server(server)
            workload_ready |= workload
            return ready

        wait_until(server_ready, args.startup_timeout, "compositor readiness")
        if profile == "required":
            print("Enter the provisioned password at the SDL client's terminal prompt.", flush=True)
        env = dict(os.environ, WAYDISPLAY_PERF_TRACE="1")
        client = diagnostic_endpoint(args, spec["client"], directory / "client.log", env=env)

        def client_ready():
            nonlocal workload_ready
            _, workload = observe_server(server)
            workload_ready |= workload
            client.check()
            return workload_ready and any(FRAME.search(line) for line in client.lines())

        wait_until(client_ready, args.startup_timeout, "workload and first remote presentation")

        def check_live():
            observe_server(server)
            client.check()
            if driver and (exit_code := driver.process.poll()) not in (None, 0):
                raise driver.failure(f"input driver exited with status {exit_code}")

        def hold_until(deadline_ns):
            while True:
                check_live()
                remaining = (deadline_ns - time.monotonic_ns()) / 1e9
                if remaining <= 0:
                    return
                time.sleep(min(remaining, 0.05))

        hold_until(time.monotonic_ns() + round(args.warmup * 1e9))
        processes = {"server": server.process.pid, "client": client.process.pid}
        if server.workload_pid is not None:
            processes["workload"] = server.workload_pid
        before = {name: process_stats(pid) for name, pid in processes.items()}
        start_offset = client.log.stat().st_size
        start_ns = time.monotonic_ns()
        end_ns = start_ns + round(args.duration * 1e9)
        timeout_ns = round(args.input_timeout * 1e9)
        if args.input_driver:
            driver = Endpoint([str(args.input_driver), str(args.duration)], directory / "input.log", own_group=True)
        hold_until(end_ns)
        end_offset = client.log.stat().st_size
        after = {name: process_stats(pid) for name, pid in processes.items()}
        elapsed = (time.monotonic_ns() - start_ns) / 1e9
        run.update(measurement_start_ns=start_ns, measurement_end_ns=end_ns, resource_sample_elapsed_s=elapsed)
        tick_rate = os.sysconf("SC_CLK_TCK")
        for name, sample in after.items():
            run[f"{name}_cpu_percent"] = 100 * (sample["ticks"] - before[name]["ticks"]) / tick_rate / elapsed
            run[f"{name}_rss_bytes_end"] = sample["rss_bytes"]
        run.update(interval_metrics(client.log, start_offset, end_offset))
        hold_until(end_ns + timeout_ns)
        run.update(current_metrics(client.log, start_ns, end_ns, timeout_ns))
        if args.scenario == "motion" and run["remote_presents"] == 0:
            raise RunFailure(f"no remote frames were presented during the motion run. See {client.log}")
        if args.require_video:
            video_frames = re.findall(r"perf-video-frame: presented_ns=(\d+)", client.log.read_text(errors="replace"))
            run["video_presents"] = sum(start_ns <= int(t) < end_ns for t in video_frames)
            if not run["video_presents"]:
                raise client.failure("no decoded video frame presented during the measurement")
        run["status"] = "passed"
    finally:
        for endpoint in (driver, client, server):
            if endpoint:
                endpoint.stop(args.shutdown_timeout)
    if args.diagnostics != "off":
        failures = []
        for endpoint in (client, server):
            try:
                check_diagnostic_exit(args, endpoint)
            except RunFailure as exc:
                failures.append(f"{endpoint.log.stem}: {exc}")
        if failures:
            raise RunFailure("\n".join(failures))


def options():
    parser = argparse.ArgumentParser(description=__doc__)
    for profile in PROFILES:
        parser.add_argument(f"--{profile}", type=Path, metavar="BUILD_DIR")
    parser.add_argument("--workload", required=True, type=Path, metavar="EXECUTABLE")
    parser.add_argument("--scenario", choices=("motion", "input"), default="motion")
    parser.add_argument("--input-driver", type=Path, help="Optional executable receiving measurement seconds as its single argument")
    parser.add_argument("--out", required=True, type=Path, metavar="NEW_DIRECTORY")
    parser.add_argument("--warmup", type=float, default=5)
    parser.add_argument("--duration", type=float, default=30)
    parser.add_argument("--repeats", type=int, default=3)
    parser.add_argument("--startup-timeout", type=float, default=60)
    parser.add_argument("--input-timeout", type=float, default=1, help="Correlation deadline in seconds")
    parser.add_argument("--tcp-port", type=int, default=5000)
    parser.add_argument("--udp-port", type=int, default=6000, help="Local client UDP port")
    parser.add_argument("--display-size", default="1280x720")
    parser.add_argument("--session-fps", type=int, default=60)
    parser.add_argument("--video-mode", choices=("off", "auto", "force"), default="off")
    parser.add_argument("--video-codec", choices=("auto", "h264", "h265", "av1"), default="h265")
    parser.add_argument("--audio", action="store_true")
    parser.add_argument("--diagnostics", choices=("off", "memcheck", "sanitizers"), default="off")
    parser.add_argument("--shutdown-timeout", type=float, default=5)
    parser.add_argument("--compositor-renderer", choices=("auto", "pixman", "gles2", "vulkan"))
    parser.add_argument("--software-video", action="store_true")
    parser.add_argument("--require-video", action="store_true")
    args = parser.parse_args()
    if args.require_video and args.video_mode != "force":
        parser.error("--require-video requires --video-mode force")
    if not any(getattr(args, profile) for profile in PROFILES):
        parser.error("choose --plaintext or --required")
    if args.required:
        try:
            with open("/dev/tty"):
                pass
        except OSError:
            parser.error("--required needs a controlling terminal for the SDL client's password prompt")
    durations = (args.warmup, args.duration, args.startup_timeout, args.input_timeout, args.shutdown_timeout)
    if (any(not math.isfinite(s) or s < 0 for s in durations)
            or min(durations[1:]) < 0.001 or args.repeats < 1):
        parser.error("use timings of at least 0.001 s and positive repeats. Warmup may be zero")
    if any(not 1 <= port <= 65535 for port in (args.tcp_port, args.udp_port)):
        parser.error("ports must be in 1..65535")
    return args


def executable(path):
    path = path.resolve(strict=True)
    if not path.is_file() or not os.access(path, os.X_OK):
        raise RunFailure(f"{path} is not executable")
    return path


def profiles(args):
    workload = executable(args.workload)
    if args.input_driver:
        args.input_driver = executable(args.input_driver)
    result = {}
    for profile in PROFILES:
        build = getattr(args, profile)
        if build is None:
            continue
        server_path = executable(build / "waydisplay-server")
        client_path = executable(build / "waydisplay-client")
        # The compositor starts commands via a shell. Replace it so the recorded PID belongs to the workload.
        command = "exec " + shlex.join([str(workload), args.scenario])
        server = [str(server_path), "-v", "--listen-ipv4", "127.0.0.1", "--tcp-port", str(args.tcp_port),
                  "--display-size", args.display_size, "--launch-command", command]
        client = [str(client_path), "127.0.0.1", str(args.tcp_port), str(args.udp_port), "-v",
                  "--display-size", args.display_size, "--session-fps", str(args.session_fps),
                  "--video-mode", args.video_mode, "--video-codec", args.video_codec]
        if args.compositor_renderer:
            server.extend(("--compositor-renderer", args.compositor_renderer))
        if args.diagnostics != "off" and args.video_mode == "off":
            server.extend(("--video-encoder", "off"))
        elif args.software_video:
            server.extend(("--video-encoder", "software"))
        if args.software_video:
            client.extend(("--video-decoder", "software"))
        if not args.audio:
            client.append("--no-audio")
        policy = "required" if profile == "required" else "off"
        server.extend(("--security", policy))
        client.extend(("--security", policy))
        cache = build / "CMakeCache.txt"
        options = {}
        if cache.is_file():
            for line in cache.read_text(errors="replace").splitlines():
                if re.match(r"^(WAYDISPLAY_[A-Z0-9_]+|CMAKE_(BUILD_TYPE|C_COMPILER|CXX_COMPILER|C_FLAGS|CXX_FLAGS)):", line):
                    key, value = line.split("=", 1)
                    options[key.split(":", 1)[0]] = value
        if args.diagnostics != "off":
            expected = "ON" if args.diagnostics == "sanitizers" else "OFF"
            if options.get("WAYDISPLAY_ENABLE_SANITIZERS", "OFF") != expected:
                raise RunFailure(f"{build}: expected WAYDISPLAY_ENABLE_SANITIZERS={expected}")
        result[profile] = {"server": server, "client": client, "server_sha256": file_hash(server_path),
                           "client_sha256": file_hash(client_path), "cmake": options}
    return result, {"argv": [str(workload), args.scenario], "sha256": file_hash(workload)}


def save_results(directory, manifest):
    (directory / "manifest.json").write_text(json.dumps(manifest, indent=2) + "\n")
    runs = manifest["runs"]
    if runs:
        columns = list(dict.fromkeys(key for run in runs for key in run))
        with (directory / "results.csv").open("w", newline="") as stream:
            writer = csv.DictWriter(stream, fieldnames=columns)
            writer.writeheader()
            writer.writerows(runs)


def main():
    args = options()
    try:
        specs, workload = profiles(args)
        args.out.mkdir(mode=0o700, parents=True)
        manifest = {
            "schema": 1, "kernel": platform.uname()._asdict(), "cpu_affinity": sorted(os.sched_getaffinity(0)),
            "cpu_model": next((line.split(":", 1)[1].strip() for line in Path("/proc/cpuinfo").read_text().splitlines()
                               if line.startswith("model name")), platform.machine()),
            "options": {key: str(value) if isinstance(value, Path) else value for key, value in vars(args).items()},
            "workload": workload, "profiles": specs, "runs": [],
        }
        if args.input_driver:
            manifest["input_driver_sha256"] = file_hash(args.input_driver)
        order = list(specs)
        for repeat in range(args.repeats):
            offset = repeat % len(order)
            for profile in order[offset:] + order[:offset]:
                directory = args.out / f"{repeat + 1:02}-{profile}"
                directory.mkdir()
                print(f"Run {repeat + 1}/{args.repeats} {profile} → {directory}", flush=True)
                run = {"repeat": repeat + 1, "profile": profile, "status": "running", "logs": directory.name}
                manifest["runs"].append(run)
                save_results(args.out, manifest)
                try:
                    run_profile(args, specs[profile], profile, directory, run)
                except (OSError, RunFailure, KeyboardInterrupt) as exc:
                    run.update(status="interrupted" if isinstance(exc, KeyboardInterrupt) else "failed",
                               error=str(exc))
                    raise
                finally:
                    save_results(args.out, manifest)
    except (OSError, RunFailure, ValueError) as exc:
        print(f"Live benchmark failed. {exc}", file=sys.stderr)
        return 1
    except KeyboardInterrupt:
        return 130
    return 0


if __name__ == "__main__":
    sys.exit(main())
