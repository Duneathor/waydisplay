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
import secrets
import select
import termios
import statistics
import tempfile
import subprocess
import sys
import time

PROFILES = ("plaintext", "lite", "full")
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
    def __init__(self, argv, log, *, env=None, own_group=False, password=None, confirm=False):
        self.log = log
        self.own_group = own_group
        self._tty = None
        self._password = password
        self._prompts = [b"New password: ", b"Confirm password: "] if confirm else [b"WayDisplay password: "]
        self._prompt = b""
        with log.open("wb") as output:
            if password is None:
                self.process = subprocess.Popen(argv, stdin=subprocess.DEVNULL, stdout=output,
                                                stderr=subprocess.STDOUT, env=env, start_new_session=own_group)
            else:
                # Both the provisioning tool and viewer require a controlling terminal.
                master, slave = os.openpty()
                try:
                    self.process = subprocess.Popen(["setsid", "--ctty", *argv], stdin=slave,
                                                    stdout=output, stderr=subprocess.STDOUT, env=env)
                    self._tty = master
                finally:
                    os.close(slave)
                    if self._tty is None:
                        os.close(master)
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

    def _answer_prompt(self):
        if not select.select([self._tty], [], [], 0)[0]:
            return
        expected = self._prompts[0]
        chunk = os.read(self._tty, 128)
        # A completed prompt emits a newline, possibly translated to CRLF.
        self._prompt = (self._prompt + chunk).lstrip(b"\r\n")
        if not chunk or not expected.startswith(self._prompt):
            raise RunFailure("unexpected password prompt")
        if self._prompt != expected:
            return
        if termios.tcgetattr(self._tty)[3] & (termios.ECHO | termios.ECHONL):
            raise RunFailure("password prompt has terminal echo enabled")
        line = self._password + b"\n"
        if os.write(self._tty, line) != len(line):
            raise RunFailure("incomplete password input")
        self._prompt = b""
        self._prompts.pop(0)
        if not self._prompts:
            self._password = None

    def check(self):
        code = self.process.poll()
        if code is not None:
            raise self.failure(f"{self.log.stem} exited with status {code}")
        if self._password is not None:
            self._answer_prompt()
        if self.workload_pid is not None:
            try:
                process_stats(self.workload_pid)
            except (FileNotFoundError, ProcessLookupError):
                raise self.failure("compositor workload exited") from None

    def stop(self, timeout=5):
        try:
            self._stop_process(timeout)
        finally:
            self._password = None
            if self._tty is not None:
                os.close(self._tty)
                self._tty = None

    def _stop_process(self, timeout):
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


def diagnostic_endpoint(args, argv, log, *, env=None, own_group=False, password=None):
    env = dict(os.environ if env is None else env)
    if args.diagnostics == "memcheck":
        argv = ["valgrind", "--tool=memcheck", "--track-origins=yes", "--num-callers=30",
                "--vex-guest-max-insns=16", "--error-exitcode=99",
                "--keep-debuginfo=yes", "--leak-check=full", "--errors-for-leak-kinds=definite,indirect",
                "--trace-children=no", f"--log-file={log.with_suffix('.memcheck.log').resolve()}", *argv]
    elif args.diagnostics == "sanitizers":
        env.update(ASAN_OPTIONS="detect_leaks=1:halt_on_error=1",
                   UBSAN_OPTIONS="print_stacktrace=1:halt_on_error=1")
        # Preserve load addresses for libraries that dlclose removes before LSan runs.
        env.update(LD_DEBUG="files", LD_DEBUG_OUTPUT=str(log.with_suffix(".loader").resolve()))
    return Endpoint(argv, log, env=env, own_group=own_group, password=password)


def check_diagnostic_exit(args, endpoint):
    if endpoint.process.returncode != 0:
        raise endpoint.failure(f"diagnostic shutdown returned {endpoint.process.returncode}")
    if args.diagnostics == "memcheck":
        report = endpoint.log.with_suffix('.memcheck.log')
        # Forked children can write summaries into the endpoint log as well.
        text = report.read_text(errors="replace") if report.is_file() else ""
        summaries = re.findall(r"ERROR SUMMARY: ([0-9,]+) errors from ([0-9,]+) contexts", text)
        if not summaries or any(pair != ("0", "0") for pair in summaries):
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


def video_resize_recovery_ms(resized, video_frames, workload_events):
    """Require a presented tile epoch acknowledged by the server before new video."""
    first_resize = resized[0][0]
    if not any(t < first_resize for t, _ in video_frames):
        raise RunFailure("no video presentation before resize")
    acknowledged = {int(expected) for expected, presented in
                    re.findall(rb"perf-recovery: expected=(\d+) presented=(\d+)", workload_events)
                    if 0 < int(expected) <= int(presented)}
    tile = next(((t, epoch) for t, epoch, count in resized if count and epoch in acknowledged), None)
    if not tile:
        raise RunFailure("no acknowledgement of the resize recovery epoch")
    for t, epoch in video_frames:
        if t > tile[0] and epoch > tile[1]:
            return (t - first_resize) / 1e6
    raise RunFailure("video did not resume after resize")


def current_metrics(path, start_ns, end_ns, input_timeout_ns, server_log=None):
    video_inputs = {}
    if server_log:
        with server_log.open(errors="replace") as stream:
            for line in stream:
                match = re.search(r"perf-video-input: epoch=(\d+) frame=(\d+) sequence=(\d+)", line)
                if match:
                    video_inputs[match[1], match[2]] = int(match[3])
    offered = {}
    received = {}
    presented = {}
    frames = 0
    frame_times = []
    playheads = []
    with path.open(errors="replace") as stream:
        for line in stream:
            if match := FRAME.search(line):
                if start_ns <= int(match[1]) < end_ns:
                    frames += 1
                    frame_times.append(int(match[1]))
            elif match := re.search(r"perf-audio: queued_ns=(\d+) playhead=(\d+) signal=1", line):
                if start_ns <= int(match[1]) < end_ns:
                    playheads.append(int(match[2]))
            elif match := INPUT.search(line):
                sequence, timestamp, queued = map(int, match.groups())
                if start_ns <= timestamp < end_ns:
                    offered[sequence] = (timestamp, queued)
            elif match := re.search(r"perf-video-frame: presented_ns=(\d+) epoch=(\d+) frame=(\d+)", line):
                sequence = video_inputs.get((match[2], match[3]))
                if sequence:
                    presented.setdefault(sequence, int(match[1]))
            elif match := re.search(r"perf-tile-receive: sequence=(\d+) received_ns=(\d+)", line):
                received.setdefault(int(match[1]), int(match[2]))
            elif match := PRESENT.search(line):
                sequence, timestamp = map(int, match.groups())
                presented.setdefault(sequence, timestamp)
    latencies = []
    tile_receipts = []
    queue_rejected = 0
    late = 0
    for sequence, (offered_ns, queued) in offered.items():
        if not queued:
            queue_rejected += 1
            continue
        if sequence in received and received[sequence] >= offered_ns:
            tile_receipts.append((received[sequence] - offered_ns) / 1e6)
        presented_ns = presented.get(sequence)
        if presented_ns is not None and presented_ns - offered_ns > input_timeout_ns:
            late += 1
        if presented_ns is not None and 0 <= presented_ns - offered_ns <= input_timeout_ns:
            latencies.append((presented_ns - offered_ns) / 1e6)
    latencies.sort()
    tile_receipts.sort()
    metrics = {
        "trace_status": "available",
        "remote_presents": frames,
        "remote_present_fps": frames / ((end_ns - start_ns) / 1e9),
        "inputs_offered": len(offered),
        "inputs_rejected": queue_rejected,
        "inputs_correlated": len(latencies),
        "inputs_received_on_tiles": len(tile_receipts),
        "inputs_presented_late": late,
        "inputs_without_correlation": len(offered) - queue_rejected - len(latencies),
    }
    intervals = sorted((b - a) / 1e6 for a, b in zip(frame_times, frame_times[1:]))
    metrics["audio_signal_packets"] = len(playheads)
    metrics["audio_playhead_advanced"] = any(b > a for a, b in zip(playheads, playheads[1:]))
    for key, quantile in (("p50", .5), ("p95", .95), ("p99", .99), ("p999", .999)):
        metrics[f"frame_interval_{key}_ms"] = intervals[math.ceil(len(intervals) * quantile) - 1] if intervals else None
        metrics[f"input_tile_receive_{key}_ms"] = tile_receipts[math.ceil(len(tile_receipts) * quantile) - 1] if tile_receipts else None
        metrics[f"input_{key}_ms"] = latencies[math.ceil(len(latencies) * quantile) - 1] if latencies else None
    return metrics


def complete_lines(path, start_offset, end_offset):
    """The measurement offsets may fall inside an endpoint log write."""
    with path.open("rb") as stream:
        if start_offset:
            stream.seek(start_offset - 1)
            if stream.read(1) != b"\n":
                stream.readline(end_offset - start_offset)
        for raw in stream.read(end_offset - stream.tell()).split(b"\n")[:-1]:
            yield raw.decode("utf-8", errors="replace")


def interval_metrics(path, start_offset, end_offset):
    """Keep common client counters for complete log intervals inside the window."""
    seen = set()
    totals = {}
    patterns = {
        "tcp_tiles": re.compile(r"client-tcp-tiles/interval: pkts=(\d+)"),
        "udp_packets": re.compile(r"client-udp/interval: pkts=(\d+)"),
        "remote_presents": re.compile(r"client-render/interval: .*?\bremote_frames=(\d+)"),
    }
    for line in complete_lines(path, start_offset, end_offset):
        for key, pattern in patterns.items():
            if match := pattern.search(line):
                if key in seen:
                    totals[f"interval_{key}"] = totals.get(f"interval_{key}", 0) + int(match[1])
                    totals[f"interval_{key}_samples"] = totals.get(f"interval_{key}_samples", 0) + 1
                seen.add(key)
    return totals


def write_intervals(directory, client, server, start_ns, end_ns, server_start, server_end):
    """Keep local monotonic presentation windows and independent endpoint observations."""
    windows = {}
    for left in range(start_ns, end_ns, 10**9):
        windows[left] = dict(start_ns=left, end_ns=min(left + 10**9, end_ns), remote=0, video=0, audio_signal=0)
    with client.open(errors="replace") as stream:
        for line in stream:
            event = re.search(r"perf-(frame|video-frame|audio): (?:presented|queued)_ns=(\d+)", line)
            if not event:
                continue
            timestamp = int(event[2])
            if not start_ns <= timestamp < end_ns:
                continue
            key = {"frame": "remote", "video-frame": "video", "audio": "audio_signal"}[event[1]]
            if key != "audio_signal" or "signal=1" in line:
                windows[start_ns + (timestamp - start_ns) // 10**9 * 10**9][key] += 1
    observations = []
    for line in complete_lines(server, server_start, server_end):
        if match := re.search(r"^\[([^]]+)\].*? ([\w-]+)/interval: (.+)", line):
            fields = dict(re.findall(r"(\w+)=([^ ]+)", match[3]))
            observations.append(dict(log_time=match[1], group=match[2], fields=fields))
    (directory / "intervals.json").write_text(json.dumps(
        {"client_windows": list(windows.values()), "server_reports": observations}, indent=2) + "\n")
    return observations


def gpu_metrics(reports):
    # Like the client counters, the first report may include warmup.
    samples = [row["fields"] for row in reports if row["group"] == "video-gpu"][1:]
    keys = ("capture_attempts", "export_ok", "export_failed", "eligible", "ineligible",
            "import_unavailable", "backoff_frames", "encode_attempts", "encode_ok", "encode_failed",
            "nvenc_prime_ok", "nvenc_upload_ok", "nvenc_prime_failed", "nvenc_convert_ns")
    totals = {"gpu_intervals": len(samples)}
    for key in keys:
        if samples and all(row.get(key, "").isdecimal() for row in samples):
            totals["gpu_" + key] = sum(int(row[key]) for row in samples)
    return totals


def check_gpu_encode(args, run, policy="vaapi"):
    renderer = run.get("active_renderer")
    if renderer not in ("gles2", "vulkan") or args.compositor_renderer not in (None, "auto", renderer):
        raise RunFailure(f"unexpected GPU renderer: {renderer}")
    if run.get("encoder_policy") != policy:
        raise RunFailure(f"server did not select the requested {policy.upper()} policy")
    if run.get("initial_output") != args.display_size:
        raise RunFailure("initial server output differs from requested display size")
    if not run["gpu_intervals"]:
        run["status"] = "insufficient"
        raise RunFailure("no complete video-gpu interval. Check STATS logs and GPU support, or extend the run")
    for field in ("gpu_capture_attempts", "gpu_export_ok", "gpu_eligible", "gpu_encode_attempts", "gpu_encode_ok"):
        if field not in run:
            run["status"] = "insufficient"
            raise RunFailure(f"missing or malformed GPU counter: {field}")
        if not run[field]:
            raise RunFailure(f"no measured GPU activity for {field}")


def check_nvenc_path(args, run):
    if not run.get("video_presents"):
        raise RunFailure("no decoded NVENC video presentations")
    keys = ("gpu_nvenc_prime_ok", "gpu_nvenc_upload_ok", "gpu_nvenc_prime_failed", "gpu_nvenc_convert_ns")
    if not run.get("gpu_intervals") or any(key not in run for key in keys):
        run["status"] = "insufficient"
        raise RunFailure("missing complete NVENC interval counters")
    direct, uploaded, failed, elapsed = (run[key] for key in keys)
    if args.nvenc_path == "prime":
        check_gpu_encode(args, run, "nvenc")
        if not direct or not elapsed or failed or direct != run["gpu_encode_ok"]:
            raise RunFailure("NVENC DRM PRIME conversion or encoding failed or produced no packets")
        run["nvenc_convert_avg_us"] = elapsed / direct / 1000
    elif run.get("encoder_policy") != "nvenc-upload" or not uploaded or direct or failed:
        raise RunFailure("expected an NVENC upload-only run")
    run["nvenc_prime_pct"] = direct * 100.0 / (direct + uploaded)


def nvenc_encoders(server_text):
    encoders = sorted(set(re.findall(r"video encoder configured: backend=([\w-]+)", server_text)))
    if not encoders or any(name not in ("h264_nvenc", "hevc_nvenc", "av1_nvenc") for name in encoders):
        raise RunFailure(f"expected exclusively NVENC video, found configured encoders {encoders}")
    return encoders


def compare_results(current, baseline):
    if current.get("schema") != 2 or baseline.get("schema") != 2:
        raise RunFailure("comparison requires schema 2 manifests with validated shutdown and build settings")
    for key in ("workload", "cpu_model", "cpu_affinity", "input_driver_sha256"):
        if current.get(key) != baseline.get(key):
            raise RunFailure(f"comparison mismatch in {key}")
    if current["options"].get("require_gpu_encode", False) != baseline["options"].get("require_gpu_encode", False):
        raise RunFailure("comparison mismatch in require_gpu_encode")
    for key in ("tile_transport", "link_cap_kib_per_sec", "measure_loopback", "scenario", "duration", "warmup", "input_timeout", "display_size", "session_fps", "video_mode", "video_codec",
                "audio", "interactive", "reconnect", "compositor_renderer", "software_video", "vaapi_video", "nvenc_video", "nvenc_path", "diagnostics"):
        default = False if key in ("measure_loopback", "nvenc_video") else None
        if current["options"].get(key, default) != baseline["options"].get(key, default):
            raise RunFailure(f"comparison mismatch in {key}")
    rows = []
    for profile in current["profiles"]:
        builds = [report["profiles"].get(profile, {}).get("cmake", {}) for report in (baseline, current)]
        required = {"CMAKE_BUILD_TYPE", "CMAKE_C_COMPILER", "CMAKE_CXX_COMPILER", "CMAKE_C_FLAGS", "CMAKE_CXX_FLAGS",
                    "WAYDISPLAY_ENABLE_SANITIZERS", "WAYDISPLAY_INSTRUMENT_IO_URING", "WAYDISPLAY_LOG_LEVEL"}
        for build in builds:
            if not build.get("CMAKE_BUILD_TYPE") or not required.issubset(build):
                raise RunFailure(f"missing build metadata for {profile}")
        config = builds[1]["CMAKE_BUILD_TYPE"].upper()
        settings = required | {key for build in builds for key in build if key.startswith("WAYDISPLAY_ENABLE_") or key == "WAYDISPLAY_REGRESSION_TELEMETRY"}
        for flags in ("CMAKE_C_FLAGS", "CMAKE_CXX_FLAGS", "CMAKE_EXE_LINKER_FLAGS"):
            settings.update((flags, f"{flags}_{config}"))
        for key in sorted(settings):
            if builds[0].get(key) != builds[1].get(key):
                raise RunFailure(f"comparison mismatch in {profile} {key}")
        groups = [[r for r in report["runs"] if r["profile"] == profile and r["status"] == "passed"]
                  for report in (baseline, current)]
        if not all(groups):
            raise RunFailure(f"missing successful {profile} runs for comparison")
        modes = [{r.get("tile_transport") for r in group} for group in groups]
        if modes[0] != modes[1] or len(modes[0]) > 1:
            raise RunFailure(f"comparison mismatch in {profile} negotiated tile transport")
        for key in ("loopback_tx_kib_per_sec", "remote_present_fps", "frame_interval_p99_ms", "input_p99_ms", "server_cpu_percent",
                    "client_cpu_percent", "video_presents", "video_resize_recovery_ms", "audio_signal_packets"):
            samples = [[r[key] for r in group if r.get(key) is not None] for group in groups]
            if all(samples):
                before, after = map(statistics.median, samples)
                rows.append(dict(profile=profile, metric=key, baseline_median=before, current_median=after,
                                 delta=after - before, baseline_runs=len(samples[0]), current_runs=len(samples[1])))
    return rows


def provision_password(tool, env, password, log):
    endpoint = Endpoint([tool, "set-password"], log, env=env, password=password, confirm=True)
    try:
        def completed():
            code = endpoint.process.poll()
            if code is None:
                if endpoint._password is not None:
                    endpoint._answer_prompt()
                return False
            if code != 0 or endpoint._password is not None:
                raise endpoint.failure("password setup failed or skipped confirmation")
            return True

        wait_until(completed, 30, "password setup")
    finally:
        endpoint.stop()


def run_profile(args, spec, profile, directory, run):
    with tempfile.TemporaryDirectory(prefix="waydisplay-") as config:
        env = os.environ.copy()
        password = None
        if profile != "plaintext" and args.provision_security:
            env["XDG_CONFIG_HOME"] = config
            tool = executable(getattr(args, profile) / "waydisplay-security")
            password = secrets.token_hex(24).encode()
            if profile == "full":
                subprocess.run([tool, "init"], env=env, check=True, stdout=subprocess.DEVNULL)
                pin = subprocess.check_output([tool, "fingerprint"], env=env, text=True).strip()
                subprocess.run([tool, "trust", f"127.0.0.1:{args.tcp_port}", pin], env=env, check=True)
            provision_password(tool, env, password, Path(config) / "provision.log")
        measure_session(args, spec, profile, directory, run, env, password)


def measure_session(args, spec, profile, directory, run, env, password):
    server = client = driver = None
    clients = []
    workload_ready = False
    try:
        server_env = dict(env, WAYDISPLAY_PERF_TRACE="1")
        server_env["WAYDISPLAY_PERF_TONE"] = "1" if args.audio else "0"
        server = diagnostic_endpoint(args, spec["server"], directory / "server.log", env=server_env, own_group=True)

        def server_ready():
            nonlocal workload_ready
            ready, workload = observe_server(server)
            workload_ready |= workload
            return ready

        wait_until(server_ready, args.startup_timeout, "compositor readiness")

        def launch_client(name):
            if profile != "plaintext" and not password:
                print("Enter the provisioned password at the SDL client's terminal prompt.", flush=True)
            endpoint = diagnostic_endpoint(args, spec["client"], directory / name,
                                           env=dict(env, WAYDISPLAY_PERF_TRACE="1"), password=password)
            clients.append(endpoint)
            return endpoint

        client = launch_client("client.log")

        def client_ready():
            nonlocal workload_ready
            _, workload = observe_server(server)
            workload_ready |= workload
            client.check()
            return workload_ready and any(FRAME.search(line) for line in client.lines())

        wait_until(client_ready, args.startup_timeout, "workload and first remote presentation")

        if args.reconnect:
            client.stop(args.shutdown_timeout)
            if client.process.returncode:
                raise client.failure("initial client failed to stop cleanly")
            client = launch_client("reconnected.log")
            wait_until(client_ready, args.startup_timeout, "first presentation after reconnect")
            run["reconnected"] = True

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
        server_start = server.log.stat().st_size
        start_offset = client.log.stat().st_size
        # The regression container has its own loopback interface. Count TX
        # once (both directions), including control traffic and IP headers.
        loopback = Path("/sys/class/net/lo/statistics/tx_bytes")
        if args.measure_loopback:
            bytes_before = int(loopback.read_text())
        start_ns = time.monotonic_ns()
        end_ns = start_ns + round(args.duration * 1e9)
        timeout_ns = round(args.input_timeout * 1e9)
        if args.input_driver:
            driver = Endpoint([str(args.input_driver), str(args.duration)], directory / "input.log", own_group=True,
                              env=dict(os.environ, WAYDISPLAY_CLIENT_PID=str(client.process.pid)))
        hold_until(end_ns)
        if args.measure_loopback:
            sent = int(loopback.read_text()) - bytes_before
            seconds = (time.monotonic_ns() - start_ns) / 1e9
            if sent <= 0:
                raise RunFailure("loopback byte counter did not advance")
            run.update(loopback_tx_bytes=sent, loopback_sample_s=seconds, loopback_tx_kib_per_sec=sent / 1024 / seconds)
        server_end = server.log.stat().st_size
        end_offset = client.log.stat().st_size
        run["log_window_bytes"] = {server.log.name: [server_start, server_end], client.log.name: [start_offset, end_offset]}
        after = {name: process_stats(pid) for name, pid in processes.items()}
        elapsed = (time.monotonic_ns() - start_ns) / 1e9
        run.update(measurement_start_ns=start_ns, measurement_end_ns=end_ns, resource_sample_elapsed_s=elapsed)
        tick_rate = os.sysconf("SC_CLK_TCK")
        for name, sample in after.items():
            run[f"{name}_cpu_percent"] = 100 * (sample["ticks"] - before[name]["ticks"]) / tick_rate / elapsed
            run[f"{name}_rss_bytes_end"] = sample["rss_bytes"]
        reports = write_intervals(directory, client.log, server.log, start_ns, end_ns, server_start, server_end)
        run.update(gpu_metrics(reports))
        run.update(interval_metrics(client.log, start_offset, end_offset))
        hold_until(end_ns + timeout_ns)
        run.update(current_metrics(client.log, start_ns, end_ns, timeout_ns, server.log))
        if args.scenario == "motion" and run["remote_presents"] == 0:
            raise RunFailure(f"no remote frames were presented during the motion run. See {client.log}")
        if args.video_mode == "force":
            if args.video_codec != "auto" and f"video stream negotiation: enabled codec={args.video_codec} " not in client.log.read_text(errors="replace"):
                raise client.failure("requested video codec was not negotiated")
            video_frames = [(int(t), int(epoch)) for t, epoch in re.findall(
                r"perf-video-frame: presented_ns=(\d+) epoch=(\d+)", client.log.read_text(errors="replace"))
                if start_ns <= int(t) < end_ns]
            run["video_presents"] = len(video_frames)
            if not run["video_presents"]:
                raise client.failure("no decoded video frame presented during the measurement")
        if args.audio and not run["audio_playhead_advanced"]:
            raise client.failure("no advancing playback with non-silent decoded audio")
        if args.interactive:
            with server.log.open("rb") as stream:
                stream.seek(server_start)
                workload_events = stream.read(server_end - server_start)
            for kind in ("key", "pointer"):
                count = workload_events.count(f"perf-workload-{kind}".encode())
                run[f"workload_{kind}_events"] = count
                if not count:
                    raise server.failure(f"workload received no {kind} events")
            if not run["inputs_correlated"]:
                raise client.failure("no correlated input presentation")
            if driver.process.poll() != 0:
                raise driver.failure("interaction sequence did not complete")
            lines = client.log.read_text(errors="replace").splitlines()
            resized = [(int(m[1]), int(m[3]), int(m[4])) for line in lines
                       if (m := re.search(r"perf-frame: presented_ns=(\d+) size=(\d+x\d+) epoch=(\d+) tiles=(\d+)", line))
                       and start_ns <= int(m[1]) < end_ns and m[2] != args.display_size]
            if not resized:
                raise client.failure("no remote frame at resized dimensions")
            if args.video_mode == "force":
                run["video_resize_recovery_ms"] = video_resize_recovery_ms(resized, video_frames, workload_events)
            run["resized_presents"] = len(resized)
    finally:
        for endpoint in (driver, client, server):
            if endpoint:
                endpoint.stop(args.shutdown_timeout)
        endpoints = clients + ([server] if server else [])
        run["exit_codes"] = {e.log.stem: e.process.returncode for e in endpoints}
        if args.diagnostics != "off":
            failures = []
            for endpoint in endpoints:
                try:
                    check_diagnostic_exit(args, endpoint)
                except RunFailure as exc:
                    failures.append(f"{endpoint.log.stem}: {exc}")
            run["diagnostic_failures"] = failures
            if failures and sys.exc_info()[0] is None:
                raise RunFailure("\n".join(failures))

    server_text = server.log.read_text(errors="replace")
    if args.tile_transport:
        pattern = r"tile transport: selected=(tcp|udp)\b"
        selections = re.findall(pattern, server_text)
        viewers = [re.findall(pattern, viewer.log.read_text(errors="replace")) for viewer in clients]
        if len(selections) != len(clients) or viewers != [[mode] for mode in selections] or len(set(selections)) != 1:
            raise RunFailure(f"transport negotiation mismatch: server={selections}, clients={viewers}")
        run.update(tile_transport=selections[0], requested_tile_transport=args.tile_transport)
        if args.tile_transport not in ("auto", selections[0]):
            raise RunFailure(f"server did not honor {args.tile_transport} tile transport")
    if ready := re.search(r"server ready: tcp=.*? output=(\d+x\d+) renderer=(\w+) video_encoder_policy=([\w-]+)", server_text):
        run.update(initial_output=ready[1], active_renderer=ready[2], encoder_policy=ready[3])
    if args.nvenc_video or args.nvenc_path:
        run["nvenc_encoders"] = nvenc_encoders(server_text)
        if args.nvenc_path:
            check_nvenc_path(args, run)
    if args.vaapi_video:
        run["vaapi_video"] = args.vaapi_video
        if args.vaapi_video in ("encode", "both") and not re.search(
                r"video encoder configured: backend=\w+_vaapi\b", server_text):
            raise RunFailure("no configured VAAPI encoder found in the server log")
        if args.vaapi_video in ("decode", "both") and "VAAPI video decode device initialized:" not in client.log.read_text(errors="replace"):
            raise RunFailure("no VAAPI decoder device found in the viewer log")
    if any(run["exit_codes"].values()) or "server stopped" not in server_text:
        raise RunFailure(f"unclean endpoint shutdown {run['exit_codes']}")
    if server.workload_pid and Path(f"/proc/{server.workload_pid}").exists():
        raise RunFailure("workload still present after shutdown")
    if args.scenario == "input":
        if not run["inputs_offered"]:
            run["status"] = "insufficient"
            raise RunFailure("no input offered during measurement")
        if not run["remote_presents"] or not run["inputs_correlated"]:
            raise RunFailure("input measurement requires a remote frame and a correlated presentation")
    if args.require_gpu_encode:
        check_gpu_encode(args, run)
    run["status"] = "passed"


def options():
    parser = argparse.ArgumentParser(description=__doc__)
    for profile in PROFILES:
        parser.add_argument(f"--{profile}", type=Path, metavar="BUILD_DIR")
    parser.add_argument("--workload", required=True, type=Path, metavar="EXECUTABLE")
    parser.add_argument("--scenario", choices=("motion", "input"), default="motion")
    parser.add_argument("--input-driver", type=Path, help="Optional executable receiving measurement seconds as its single argument")
    parser.add_argument("--baseline", type=Path, help="Matched live runner manifest.json")
    parser.add_argument("--out", required=True, type=Path, metavar="NEW_DIRECTORY")
    parser.add_argument("--warmup", type=float, default=5)
    parser.add_argument("--duration", type=float, default=30)
    parser.add_argument("--repeats", type=int, default=3)
    parser.add_argument("--startup-timeout", type=float, default=60)
    parser.add_argument("--input-timeout", type=float, default=1, help="Correlation deadline in seconds")
    parser.add_argument("--tcp-port", type=int, default=5000)
    parser.add_argument("--server-udp-port", type=int, help="Server tile source port (default: follow TCP, 0: automatic)")
    parser.add_argument("--udp-port", type=int, help="Pin the local client UDP port (default: let the viewer choose)")
    parser.add_argument("--tile-transport", choices=("auto", "udp", "tcp"), help="Request and verify a tile transport")
    parser.add_argument("--measure-loopback", action="store_true", help="Count all loopback TX bytes in an isolated network namespace")
    parser.add_argument("--link", dest="link_cap_kib_per_sec", type=int, help="Client link budget in KiB/s")
    parser.add_argument("--display-size", default="1280x720")
    parser.add_argument("--session-fps", type=int, default=60)
    parser.add_argument("--video-mode", choices=("off", "auto", "force"), default="off")
    parser.add_argument("--video-codec", choices=("auto", "h264", "h265", "av1"), default="h265")
    parser.add_argument("--audio", action="store_true", help="Generate a tone and require non-silent SDL playback")
    parser.add_argument("--provision-security", action="store_true", help="Use disposable loopback credentials")
    parser.add_argument("--reconnect", action="store_true")
    parser.add_argument("--interactive", action="store_true", help="Drive the X11 viewer with xdotool and verify resize and input")
    parser.add_argument("--diagnostics", choices=("off", "memcheck", "sanitizers"), default="off")
    parser.add_argument("--shutdown-timeout", type=float, default=5)
    parser.add_argument("--compositor-renderer", choices=("auto", "pixman", "gles2", "vulkan"))
    backend = parser.add_mutually_exclusive_group()
    backend.add_argument("--software-video", action="store_true")
    backend.add_argument("--nvenc-path", choices=("prime", "upload"),
                         help="Require measured NVENC DRM PRIME or upload packets and software decoding")
    backend.add_argument("--nvenc-video", action="store_true",
                         help="Require confirmed NVIDIA encoding with software decoding")
    backend.add_argument("--vaapi-video", choices=("encode", "decode", "both"),
                         help="Force VAAPI on selected endpoints and software on the other endpoint")
    backend.add_argument("--require-gpu-encode", action="store_true",
                         help="Request VAAPI and require DRM PRIME export and encode counters in a complete interval")
    parser.add_argument("--require-video", action="store_true")
    args = parser.parse_args()
    if args.link_cap_kib_per_sec is not None and not 1 <= args.link_cap_kib_per_sec <= 0xffffffff:
        parser.error("link cap must be a positive uint32")
    if args.nvenc_path and (args.video_mode != "force" or (args.nvenc_path == "prime" and args.compositor_renderer == "pixman")):
        parser.error("--nvenc-path requires forced video and PRIME needs a GPU compositor")
    if args.nvenc_video and args.video_mode != "force":
        parser.error("--nvenc-video requires --video-mode force")
    if args.vaapi_video and args.video_mode != "force":
        parser.error("--vaapi-video requires --video-mode force")
    if args.require_gpu_encode and (args.video_mode != "force" or args.compositor_renderer == "pixman"):
        parser.error("--require-gpu-encode requires --video-mode force and a GPU compositor")
    if args.require_video and args.video_mode != "force":
        parser.error("--require-video requires --video-mode force")
    if not any(getattr(args, profile) for profile in PROFILES):
        parser.error("choose --plaintext, --lite or --full")
    if args.interactive and not args.input_driver:
        args.input_driver = Path(__file__).with_name("interactive.py")
    if args.provision_security and not (args.full or args.lite):
        parser.error("--provision-security requires --lite or --full")
    if (args.full or args.lite) and not args.provision_security:
        try:
            with open("/dev/tty"):
                pass
        except OSError:
            parser.error("password login needs a controlling terminal for the SDL client's password prompt")
    durations = (args.warmup, args.duration, args.startup_timeout, args.input_timeout, args.shutdown_timeout)
    if (any(not math.isfinite(s) or s < 0 for s in durations)
            or min(durations[1:]) < 0.001 or args.repeats < 1):
        parser.error("use timings of at least 0.001 s and positive repeats. Warmup may be zero")
    if not 1 <= args.tcp_port <= 65535 or (args.udp_port is not None and not 1 <= args.udp_port <= 65535):
        parser.error("TCP and client UDP ports must be in 1..65535")
    if args.server_udp_port is not None and not 0 <= args.server_udp_port <= 65535:
        parser.error("server UDP port must be in 0..65535")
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
    workload_args = [str(workload), args.scenario]
    result = {}
    for profile in PROFILES:
        build = getattr(args, profile)
        if build is None:
            continue
        server_path = executable(build / "waydisplay-server")
        client_path = executable(build / "waydisplay-client")
        # The compositor starts commands via a shell. Replace it so the recorded PID belongs to the workload.
        command = "exec " + shlex.join(workload_args)
        server = [str(server_path), "-v", "--listen-ipv4", "127.0.0.1", "--tcp-port", str(args.tcp_port),
                  "--display-size", args.display_size, "--launch-command", command]
        if args.server_udp_port is not None:
            server.extend(("--udp-port", str(args.server_udp_port)))
        client = [str(client_path), "127.0.0.1", str(args.tcp_port),
                  *([str(args.udp_port)] if args.udp_port is not None else []), "-v",
                  "--display-size", args.display_size, "--session-fps", str(args.session_fps),
                  "--video-mode", args.video_mode, "--video-codec", args.video_codec]
        if args.link_cap_kib_per_sec is not None:
            client.extend(("--link", str(args.link_cap_kib_per_sec)))
        if args.compositor_renderer:
            server.extend(("--compositor-renderer", args.compositor_renderer))
        if args.diagnostics != "off" and args.video_mode == "off":
            server.extend(("--video-encoder", "off"))
        elif args.nvenc_video or args.nvenc_path:
            server.extend(("--video-encoder", "nvenc-upload" if args.nvenc_path == "upload" else "nvenc"))
            client.extend(("--video-decoder", "software"))
        elif args.vaapi_video:
            server.extend(("--video-encoder", "software" if args.vaapi_video == "decode" else "vaapi"))
            client.extend(("--video-decoder", "software" if args.vaapi_video == "encode" else "vaapi"))
        elif args.require_gpu_encode:
            server.extend(("--video-encoder", "vaapi"))
        elif args.software_video:
            server.extend(("--video-encoder", "software"))
        if args.software_video:
            client.extend(("--video-decoder", "software"))
        client.extend(("--audio", "on" if args.audio else "none"))
        if args.tile_transport:
            client.extend(("--tile-transport", args.tile_transport))
        policy = "off" if profile == "plaintext" else profile
        server.extend(("--security", policy))
        client.extend(("--security", policy))
        cache = build / "CMakeCache.txt"
        options = {}
        if cache.is_file():
            for line in cache.read_text(errors="replace").splitlines():
                if re.match(r"^(WAYDISPLAY_[A-Z0-9_]+|CMAKE_(BUILD_TYPE|C_COMPILER|CXX_COMPILER|(?:C|CXX|EXE_LINKER)_FLAGS(?:_[A-Z0-9_]+)?)):", line):
                    key, value = line.split("=", 1)
                    options[key.split(":", 1)[0]] = value
        if args.diagnostics != "off":
            expected = "ON" if args.diagnostics == "sanitizers" else "OFF"
            if options.get("WAYDISPLAY_ENABLE_SANITIZERS", "OFF") != expected:
                raise RunFailure(f"{build}: expected WAYDISPLAY_ENABLE_SANITIZERS={expected}")
        result[profile] = {"server": server, "client": client, "server_sha256": file_hash(server_path),
                           "client_sha256": file_hash(client_path), "cmake": options}
    return result, {"argv": workload_args, "sha256": file_hash(workload)}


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
            "schema": 2, "kernel": platform.uname()._asdict(), "cpu_affinity": sorted(os.sched_getaffinity(0)),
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
                except (OSError, RunFailure, subprocess.SubprocessError, KeyboardInterrupt) as exc:
                    if run["status"] == "running":
                        run["status"] = "interrupted" if isinstance(exc, KeyboardInterrupt) else "failed"
                    run["error"] = str(exc)
                    raise
                finally:
                    save_results(args.out, manifest)
        if args.baseline:
            rows = compare_results(manifest, json.loads(args.baseline.read_text()))
            (args.out / "comparison.json").write_text(json.dumps(rows, indent=2) + "\n")
    except (OSError, RunFailure, subprocess.SubprocessError, ValueError, KeyError) as exc:
        print(f"Live benchmark failed. {exc}", file=sys.stderr)
        return 1
    except KeyboardInterrupt:
        return 130
    return 0


if __name__ == "__main__":
    sys.exit(main())
