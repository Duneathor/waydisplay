"""Matched Linux and Wine tile latency tests for the isolated Arch/Xvfb suite."""
import argparse
import json
import math
import os
from pathlib import Path
import re
import shlex
import shutil
import signal
import subprocess
import time

from windows_video import exercise_pointer, stop, wait_for


def measure(window, viewer, server, samples=None):
    # Restrict offers to the measurement window. Allow their matching frames
    # to arrive in the drain period. A long tail belongs in the distribution.
    inputs = {int(i): int(t) for i, t in re.findall(
        r"perf-input: sequence=(\d+) offered_ns=(\d+) queued=1", window)}
    received, processing, presented, server_work = {}, {}, {}, {}
    for i, t, p in re.findall(r"perf-tile-receive: sequence=(\d+) received_ns=(\d+)(?: processing_ns=(\d+))?", viewer):
        received.setdefault(int(i), int(t))
        if p:
            processing.setdefault(int(i), int(p))
    for i, t in re.findall(r"perf-present: sequence=(\d+) presented_ns=(\d+)", viewer):
        presented.setdefault(int(i), int(t))
    for i, a, b in re.findall(r"perf-tile-input: sequence=(\d+) injected_ns=(\d+) enqueue_ns=(\d+)", server):
        # This is the only subtraction involving server timestamps.
        server_work.setdefault(int(i), int(b) - int(a))
    result = {"inputs_offered": len(inputs)}
    for key, start, end in (("input", inputs, presented), ("input_receive", inputs, received),
                            ("receive_processing", received, processing), ("receive_present", received, presented),
                            ("server_inject_enqueue", dict.fromkeys(inputs, 0), server_work)):
        ids = inputs.keys() & start.keys() & end.keys()
        ns = sorted(end[i] - start[i] for i in ids if end[i] >= start[i])
        if samples is not None:
            samples[key + "_ns"] = ns
        result[key + "_samples"] = len(ns)
        for label, q in (("p50", .50), ("p95", .95), ("p99", .99), ("max", 1)):
            result[f"{key}_{label}_ms"] = round(ns[math.ceil(q * len(ns)) - 1] / 1e6, 3) if ns else None
    result["inputs_correlated"] = result["input_samples"]
    result["inputs_without_correlation"] = len(inputs) - result["inputs_correlated"]
    result["remote_presents"] = window.count("perf-frame:")
    return result


def measure_cadence(source, viewer, duration, samples):
    """Use one measurement window, keeping partial presentations distinct from capture."""
    steps = re.findall(rb"perf-workload-step=(\d+) ts=(\d+)", source)
    # The child and the server share stderr. A workload record can fall
    # between the prefix and the completion of a server log line.
    source = re.sub(rb"perf-workload-step=\d+ ts=\d+\n", b"", source)
    captures = [tuple(map(int, row)) for row in re.findall(
        rb"perf-capture: start_ns=(\d+) worker_ns=(\d+) read_ns=(\d+) stream_ns=(\d+) end_ns=(\d+) "
        rb"changed=(\d+) processed=(\d+) pending=(\d+)", source)]
    captures = [r for r in captures if r[0] and all(a <= b for a, b in zip(r[:4], r[1:5]))]
    drained = sum(changed > 0 and processed and pending == 0
                  for *_, changed, processed, pending in captures)
    metrics = dict(source_frames=len(steps), source_fps=round(len(steps) / duration, 2),
                   captures=len(captures), capture_fps=round(len(captures) / duration, 2),
                   drained_captures=drained, drained_capture_fps=round(drained / duration, 2))
    for name, times in (("frame", list(map(int, re.findall(rb"perf-frame: presented_ns=(\d+)", viewer)))),
                        ("capture", [r[0] for r in captures]), ("source", [int(t) for _, t in steps])):
        samples[name + "_interval_ns"] = sorted(b - a for a, b in zip(times, times[1:]) if b >= a)
    for i, name in enumerate(("render_dispatch", "readback", "diff_snapshot", "encode_enqueue")):
        samples[name + "_ns"] = sorted(row[i + 1] - row[i] for row in captures)
    for name in ("frame_interval", "capture_interval", "source_interval", "render_dispatch",
                 "readback", "diff_snapshot", "encode_enqueue"):
        values = samples[name + "_ns"]
        for label, q in (("p50", .5), ("p99", .99)):
            metrics[f"{name}_{label}_ms"] = round(values[math.ceil(q * len(values)) - 1] / 1e6, 3) if values else None
    return metrics


def check_output_mode(server_data, start, end, size, fps):
    # Disconnect restores the default mode. Validate the active mode at the
    # start and every change inside the window, independently of teardown.
    pattern = rb"(?:created headless output|updated headless output mode to) (\d+x\d+) refresh=([\d.]+)Hz"
    modes = []
    for match in re.finditer(pattern, server_data[:end]):
        if match.start() < start:
            modes.clear()
        modes.append((match[1].decode(), float(match[2])))
    if not modes or any(mode != (size, fps) for mode in modes):
        raise ValueError(f"unexpected compositor output modes {modes}")


def cpu_ticks(proc):
    # The process name in /proc/PID/stat can contain spaces and parentheses.
    fields = Path(f"/proc/{proc.pid}/stat").read_text().rsplit(")", 1)[1].split()
    return int(fields[11]) + int(fields[12])


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("viewer", choices=("linux", "windows"))
    parser.add_argument("transport", choices=("tcp", "udp"))
    parser.add_argument("link", type=int)
    parser.add_argument("workload", type=Path)
    parser.add_argument("out", type=Path)
    parser.add_argument("seconds", type=int)
    parser.add_argument("--fps", type=int, choices=(24, 60, 120), default=24)
    parser.add_argument("--seed", type=int)
    parser.add_argument("--compute", action="store_true")
    parser.add_argument("--source", choices=("sdl", "shm"), default="sdl")
    parser.add_argument("--warmup", type=int, default=2)
    args = parser.parse_args()
    if args.source == "shm" and not args.compute:
        parser.error("--source shm requires --compute")
    if args.warmup < 0:
        parser.error("--warmup must be nonnegative")
    size = "1920x1080" if args.compute else "800x600"
    counter = Path("/sys/class/net/lo/statistics/tx_bytes")
    args.out.mkdir()
    sp, cp = args.out / "server.log", args.out / "viewer.log"
    env = dict(os.environ, WAYDISPLAY_PERF_TRACE="1", WINEDEBUG="-all",
               WINEDLLOVERRIDES="mscoree,mshtml=", SDL_RENDER_DRIVER="software")
    env.pop("WAYDISPLAY_WORKLOAD_SHM", None)
    if args.source == "shm":
        env["WAYDISPLAY_WORKLOAD_SHM"] = "1"
    if args.compute:
        env["WAYDISPLAY_WORKLOAD_FPS"] = str(args.fps)
    if args.viewer == "windows":
        wine = shutil.which("wine") or shutil.which("wine64")
        if not wine:
            raise RuntimeError("missing Wine")
        client_cmd = [wine, "/work/windows/waydisplay-client.exe", "127.0.0.1"]
        title = "WayDisplay"
    else:
        client_cmd = ["waydisplay-client", "127.0.0.1", "-v", "--display-size", size]
        title = "WayDisplay Client"
    client_cmd.extend(["--session-fps", str(args.fps), "--audio", "none", "--video-mode", "off",
                       "--tile-transport", args.transport])
    if args.link:
        client_cmd.extend(["--link", str(args.link)])
    server_cmd = ["waydisplay-server", "-v", "--listen-ipv4", "127.0.0.1", "--udp-port", "5001",
                  "--display-size", size, "--compositor-renderer", "pixman", "--video-encoder", "off",
                  "--launch-command", shlex.join([str(args.workload), "motion"])]
    server = client = None
    try:
        with sp.open("wb") as log:
            server = subprocess.Popen(server_cmd, stdout=log, stderr=subprocess.STDOUT, env=env, start_new_session=True)
        wait_for(server, sp, "server ready:", 25)
        wait_for(server, sp, "perf-workload-ready", 25)
        with cp.open("wb") as log:
            client = subprocess.Popen(client_cmd, stdout=log, stderr=subprocess.STDOUT, env=env, start_new_session=True)
        wait_for(client, cp, "perf-frame:", 75)
        time.sleep(args.warmup)
        server_offset = sp.stat().st_size
        offset = cp.stat().st_size
        if args.compute:
            cpu_start = (cpu_ticks(server), cpu_ticks(client))
        start_bytes = int(counter.read_text()) if args.compute else 0
        started = time.monotonic()
        exercise_pointer(args.seconds, title, hz=8, seed=args.seed)
        duration = time.monotonic() - started
        end = cp.stat().st_size
        server_end = sp.stat().st_size
        sent = int(counter.read_text()) - start_bytes if args.compute else 0
        if args.compute:
            cpu_end = (cpu_ticks(server), cpu_ticks(client))
        time.sleep(2)
        if client.poll() is not None or server.poll() is not None:
            raise RuntimeError("endpoint exited during measurement")
    finally:
        stop(client, signal.SIGTERM)
        stop(server, signal.SIGINT)
    server_data = sp.read_bytes()
    server_log = server_data.decode(errors="replace")
    if (f"tile transport: selected={args.transport}" not in server_log or
            f"requested_session_fps={args.fps} requested_link_cap_kib_per_sec={args.link} " not in server_log):
        raise ValueError("transport or session settings did not match")
    if args.compute and (f"perf-workload-ready size={size} fps={args.fps}" not in server_log or
                         f"output={size} " not in server_log or
                         any(v != size for v in re.findall(r"perf-workload-size=(\d+x\d+)", server_log)) or
                         any(v != size for v in re.findall(r"client resized display to (\d+x\d+)", server_log))):
        raise ValueError("workload resolution or cadence mismatch")
    data = cp.read_bytes()
    samples = {} if args.compute else None
    metrics = measure(data[offset:end].decode(errors="replace"), data.decode(errors="replace"), server_log, samples)
    metrics.update(viewer=args.viewer, tile_transport=args.transport, link_cap_kib_s=args.link or None,
                   session_fps=args.fps, display_size=size, input_seed=args.seed, measured_s=round(duration, 3),
                   remote_present_fps=round(metrics["remote_presents"] / duration, 2))
    if args.compute:
        viewer = data.decode(errors="replace")
        sizes = set(re.findall(r"perf-frame: presented_ns=\d+ size=(\d+x\d+)", data[offset:end].decode(errors="replace")))
        if sizes != {size}:
            raise ValueError(f"unexpected presentation dimensions {sizes}")
        check_output_mode(server_data, server_offset, server_end, size, args.fps)
        if f"fps={args.fps} source={args.source}" not in server_log:
            raise ValueError("workload source mismatch")
        metrics.update(workload_source=args.source, warmup_s=args.warmup)
        metrics.update(measure_cadence(server_data[server_offset:server_end], data[offset:end], duration, samples))
        if not metrics["captures"] or not metrics["source_frames"]:
            raise ValueError("missing source or capture telemetry")
        (args.out / "samples.json").write_text(json.dumps(samples) + "\n")
        before = re.findall(rb"UDP socket drops=(\d+)", data[:offset])
        during = re.findall(rb"UDP socket drops=(\d+)", data[offset:end])
        initial = int(before[-1]) if before else 0
        if args.transport == "udp":
            metrics.update(pre_window_socket_drops=initial,
                           window_socket_drops=(int(during[-1]) - initial) % (1 << 32) if during else 0)
        for process, start, stop_ticks in zip(("server", "client"), cpu_start, cpu_end):
            metrics[process + "_cpu_percent"] = round((stop_ticks - start) * 100 / os.sysconf("SC_CLK_TCK") / duration, 2)
        metrics.update(loopback_tx_kib_s=round(sent / duration / 1024, 2),
                       target_fraction=round(metrics["remote_presents"] / duration / args.fps, 4),
                       multishot_armed="UDP multishot armed:" in viewer,
                       multishot_retired="UDP multishot retired" in viewer,
                       gso_used="UDP GSO active" in server_log, gro_used="UDP GRO active" in viewer)
    # Preserve counts even when starvation makes a percentile impossible.
    print(json.dumps(metrics))
    if not metrics["input_samples"] or not metrics["input_receive_samples"]:
        raise ValueError("no correlated input or tile receipt samples")


if __name__ == "__main__":
    main()
