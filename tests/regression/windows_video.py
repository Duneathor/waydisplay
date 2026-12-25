"""Exercise the exported Windows viewer against the installed Linux server."""
import argparse
import json
import math
import os
from pathlib import Path
import re
import shutil
import signal
import subprocess
import time


def measure(text, codec, seconds):
    if f"Video negotiation: codec={codec} decoder=software" not in text:
        raise ValueError(f"{codec} was not negotiated")
    frames = [dict((k, int(v)) for k, v in re.findall(r"(\w+)=(\d+)", line))
              for line in text.splitlines() if line.startswith("windows-video ")]
    if len(frames) < 2:
        raise ValueError("no sustained software video presentation")
    first, last = frames[0], frames[-1]
    elapsed = (last["time_us"] - first["time_us"]) / 1e6
    if elapsed < seconds * 0.9 or last["bytes"] <= first["bytes"]:
        raise ValueError("incomplete video measurement")
    result = dict(codec=codec, decoder="software", tile_transport="tcp", runtime="wine",
                  video_presents=len(frames), measured_s=round(elapsed, 3),
                  remote_present_fps=round((len(frames) - 1) / elapsed, 2),
                  video_payload_kib_s=round((last["bytes"] - first["bytes"]) / elapsed / 1024, 2),
                  superseded=last["skipped"] - first["skipped"],
                  recovery_requests=text.count("Video recovery:"))
    for field in ("decode_us", "present_us"):
        samples = sorted(f[field] for f in frames)
        for p in (50, 95, 99):
            result[f"{field[:-3]}_p{p}_ms"] = round(samples[math.ceil(len(samples) * p / 100) - 1] / 1000, 3)
    return result


def wait_for(process, path, marker, timeout):
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        if process.poll() is not None:
            raise RuntimeError(f"{path.name} exited early ({process.returncode})")
        if marker in path.read_text(errors="replace"):
            return
        time.sleep(0.1)
    raise TimeoutError(f"{path.name} missing {marker}")


def stop(proc, sig):
    if proc is None:
        return
    try:
        os.killpg(proc.pid, sig)
        proc.wait(timeout=5)
    except ProcessLookupError:
        proc.wait()
    except subprocess.TimeoutExpired:
        os.killpg(proc.pid, signal.SIGKILL)
        proc.wait()


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("codec", choices=["h264", "h265", "av1"])
    parser.add_argument("workload", type=Path)
    parser.add_argument("out", type=Path)
    parser.add_argument("seconds", type=int)
    args = parser.parse_args()
    args.out.mkdir()
    viewer = Path("/work/windows/waydisplay-client.exe")
    env = dict(os.environ, WINEDEBUG="-all", WINEDLLOVERRIDES="mscoree,mshtml=",
               WAYDISPLAY_PERF_TRACE="1")
    wine = shutil.which("wine") or shutil.which("wine64")
    if not wine or not viewer.exists():
        raise RuntimeError("missing Wine or Windows package")
    sp, cp = args.out / "server.log", args.out / "viewer.log"
    server = client = None
    try:
        with sp.open("wb") as log:
            server = subprocess.Popen(["waydisplay-server", "-v", "--listen-ipv4", "127.0.0.1",
                                       "--compositor-renderer", "pixman", "--video-encoder", "software",
                                       "--display-size", "800x600", "--launch-command", f"{args.workload} motion"],
                                      stdout=log, stderr=subprocess.STDOUT, start_new_session=True)
        wait_for(server, sp, "server ready:", 25)
        with cp.open("wb") as log:
            client = subprocess.Popen([wine, viewer, "127.0.0.1", "--tile-transport", "tcp",
                                       "--video-mode", "force", "--video-codec", args.codec],
                                      stdout=log, stderr=subprocess.STDOUT, env=env, start_new_session=True)
        wait_for(client, cp, "windows-video ", 75)
        time.sleep(1)
        offset = cp.stat().st_size
        time.sleep(args.seconds)
        end = cp.stat().st_size
        if client.poll() is not None or server.poll() is not None:
            raise RuntimeError("endpoint stopped during measurement")
    finally:
        stop(server, signal.SIGINT)
        stop(client, signal.SIGTERM)
    data = cp.read_bytes()
    # Keep the actual negotiation evidence, and only samples in the timed window.
    header = data[:offset].decode(errors="replace").split("windows-video ")[0]
    metrics = measure(header + data[offset:end].decode(errors="replace"), args.codec, args.seconds)
    print(json.dumps(metrics))


if __name__ == "__main__":
    main()
