"""Run the Arch regression image's test and benchmark matrix."""
import argparse
import csv
import datetime
import json
import os
from pathlib import Path
import platform
import resource
import shutil
import subprocess
import sys
import time
from xml.etree.ElementTree import ParseError

from gpu_probe import probe_vaapi
from report import ctest_result, live_result, summary, value

ROOT = Path("/work")
BUILD = ROOT / "packaging/arch/src"
RELEASE = BUILD / "build-release"
TOOLS = ROOT / "tools/performance"
OUT = Path("/results")
# Each case gets a separate server, viewer, credential directory and manifest.
CASES = {
    "tiles": ["--plaintext"],
    "capped": ["--plaintext", "--link-cap-kib-per-sec", "512"],
    "input": ["--lite", "--interactive", "--reconnect", "--scenario", "input"],
    "full": ["--full"],
    "fallback": ["--full"],
    "h264": ["--full", "--video-mode", "force", "--video-codec", "h264", "--interactive"],
    "h265": ["--full", "--video-mode", "force", "--video-codec", "h265"],
    "av1": ["--full", "--video-mode", "force", "--video-codec", "av1"],
}

for base in ("tiles", "capped", "input", "full"):
    CASES[base + "-tcp"] = CASES[base].copy()


def nvenc_cases(codecs):
    return {f"nvenc-{codec}-{path}": ["--full", "--video-mode", "force", "--video-codec", codec,
                                      "--nvenc-path", path] for codec in codecs for path in ("upload", "prime")}


def kernel_settings():
    settings = {"io_uring_disabled": None, "memlock_bytes": resource.getrlimit(resource.RLIMIT_MEMLOCK)[0]}
    try:
        settings["io_uring_disabled"] = int(Path("/proc/sys/kernel/io_uring_disabled").read_text())
    except OSError:
        pass
    for line in Path("/proc/self/status").read_text().splitlines():
        name, _, number = line.partition(":")
        if name in ("Seccomp", "Seccomp_filters"):
            settings[name.lower()] = int(number)
    return settings


def vaapi_prime_cases(codecs):
    return {f"vaapi-{codec}-prime": ["--full", "--video-mode", "force", "--video-codec", codec,
                                     "--require-gpu-encode"] for codec in codecs}


def csv_rows(path):
    with path.open() as stream:
        rows = [{k: value(v) if v else None for k, v in row.items()} for row in csv.DictReader(stream)]
    if not rows:
        raise ValueError("no benchmark samples")
    return rows


def live_command(name, settings, seconds, installed, vaapi=None):
    profile, *flags = settings
    transport = "tcp" if name.endswith("-tcp") else "udp" if name in ("capped", "input") else "auto"
    flags.extend(["--tile-transport", transport])
    if profile != "--plaintext":
        flags.append("--provision-security")
    gpu = "--nvenc-path" in flags or "--require-gpu-encode" in flags
    if not gpu:
        flags.extend(["--vaapi-video", vaapi] if vaapi else ["--software-video"])
    return [sys.executable, TOOLS / "live_runner.py", profile, installed, *flags,
            "--workload", RELEASE / "waydisplay_perf_live_workload", "--out", OUT / name,
            "--warmup", "3", "--duration", str(seconds), "--repeats", "1", "--display-size", "800x600",
            "--session-fps", "60", "--compositor-renderer", "gles2" if gpu else "pixman", "--measure-loopback"]


def collect(step, require_uring=False):
    name = step["name"]
    if name == "ctest":
        step.update(ctest_result(OUT / "ctest.xml"))
        if step["counts"]["failed"] or not step["counts"]["passed"]:
            raise ValueError("CTest did not pass")
        if require_uring and any(c["name"] == "waydisplay.performance_secure_udp" and c["status"] == "skipped"
                                 for c in step["cases"]):
            raise ValueError("required secure UDP io_uring test skipped")
    elif name in CASES or name.startswith(("nvenc-", "vaapi-")):
        step.update(live_result(OUT / name))
        run = step["metrics"]
        if run["status"] != "passed":
            raise ValueError(run.get("error", "incomplete live run"))
        expected = "tcp" if name.endswith("-tcp") or name == "fallback" else "udp"
        if name == "fallback":
            server = OUT / name / run["logs"] / "server.log"
            if "authenticated UDP path timed out" not in server.read_text(errors="replace"):
                raise ValueError("expected a real timeout on the isolated UDP path")
        if run.get("tile_transport") != expected:
            raise ValueError(f"expected {expected} tiles, got {run.get('tile_transport')}")
        cap = step["options"]["link_cap_kib_per_sec"]
        if cap and cap not in step["endpoints"]["server.log"]["link_budgets_kib_per_sec"]:
            raise ValueError(f"server did not apply the {cap} KiB/s cap")
        viewer = "reconnected.log" if run.get("reconnected") else "client.log"
        if require_uring and any(e["socket_fallbacks"] for e in step["endpoints"].values()):
            raise ValueError("required io_uring fell back to sockets")
        for endpoint in ("server.log", viewer):
            if require_uring and name == "tiles" and not step["endpoints"][endpoint]["uring_completions"]:
                raise ValueError(f"missing io_uring completions for {endpoint}")
            if not step["endpoints"][endpoint]["interval_records_in_window"]:
                raise ValueError(f"missing measured interval logs for {endpoint}")
    elif name == "generation":
        with (OUT / step["log"]).open() as results:
            rows = list(csv.DictReader(results))
        if len(rows) != 16 or any(int(row["v5_bytes"]) > int(row["raw_bytes"]) for row in rows):
            raise ValueError("Invalid generation compression benchmark")
        step["generation"] = [{key: value(val) for key, val in row.items()} for row in rows]
    elif name in ("private-bus", "taskbar"):
        if step["exit_code"]:
            raise ValueError(f"Desktop regression failed, see {name}.stderr")
        step["desktop"] = json.loads((OUT / step["log"]).read_text())
    elif name.startswith("windows-video-"):
        if step["exit_code"]:
            raise ValueError(f"Windows viewer measurement failed, see {name}.stderr")
        step["windows_video"] = json.loads((OUT / step["log"]).read_text())
    elif name == "synthetic":
        step["samples"] = csv_rows(OUT / name / "results.csv")
    elif name.startswith("transport-"):
        step["samples"] = csv_rows(OUT / (name + ".log"))


def step_environment(name, nvenc_node, render_node):
    if name == "fallback":
        return dict(os.environ, WAYDISPLAY_REGRESSION_ISOLATE_UDP="1")
    if name.startswith("nvenc-") or name == "ctest":
        node = nvenc_node
    elif name.startswith("vaapi-"):
        node = render_node
    else:
        node = None
    if node or (render_node and name in ("ctest", "h264", "h265", "av1")):
        env = os.environ.copy()
        env.pop("LIBGL_ALWAYS_SOFTWARE", None)
        if node:
            env["WLR_RENDER_DRM_DEVICE"] = str(node)
        return env
    return None


def execute(name, command, require_uring=False, nvenc_node=None, render_node=None):
    print(f"Running {name}", flush=True)
    start = time.monotonic()
    step = dict(name=name, status="failed", command=list(map(str, command)), log=name + ".log")
    try:
        with (OUT / step["log"]).open("w") as log, (OUT / (name + ".stderr")).open("w") as errors:
            env = step_environment(name, nvenc_node, render_node)
            result = subprocess.run(command, stdout=log, stderr=errors, env=env)
        step["exit_code"] = result.returncode
        if name.startswith("transport-") and result.returncode == 77:
            if require_uring:
                raise ValueError("required io_uring unavailable, see " + name + ".stderr")
            step.update(status="skipped", reason="io_uring unavailable")
        else:
            collect(step, require_uring)
            if result.returncode == 0:
                step["status"] = "passed"
    except (OSError, ValueError, KeyError, ParseError, csv.Error) as error:
        step["error"] = str(error).split("\n", 1)[0]
    step["elapsed_s"] = round(time.monotonic() - start, 3)
    print(f"{name} {step['status']} ({step['elapsed_s']}s) {step.get('error', '')}", flush=True)
    return step


def save(report):
    temp = OUT / "report.tmp"
    temp.write_text(json.dumps(report, indent=2, allow_nan=False) + "\n")
    temp.replace(OUT / "report.json")
    (OUT / "summary.json").write_text(json.dumps(summary(report), indent=2, allow_nan=False) + "\n")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--seconds", type=int, default=25, help="measured seconds per live case, 10 to 300")
    parser.add_argument("--require-io-uring", action="store_true")
    parser.add_argument("--gpu-mode", choices=("auto", "cpu", "manual"), default="manual")
    parser.add_argument("--gpu-note", action="append", default=[])
    parser.add_argument("--render-node", type=Path)
    parser.add_argument("--nvenc-node", type=Path)
    parser.add_argument("--nvenc-codec", choices=("h264", "h265", "av1"), action="append")
    args = parser.parse_args()
    if args.gpu_mode == "cpu" and (args.nvenc_node or args.render_node):
        parser.error("CPU-only mode cannot select a GPU")
    if args.nvenc_codec and not args.nvenc_node:
        parser.error("--nvenc-codec requires --nvenc and a render node")
    cases = dict(CASES)
    if not 10 <= args.seconds <= 300:
        parser.error("choose 10 to 300 seconds per case")
    if any(OUT.iterdir()):
        parser.error("/results must be empty")
    revision = os.getenv("REVISION", "local")
    report = dict(schema=1, status="running", revision=revision, started_utc=datetime.datetime.now(datetime.UTC).isoformat(),
                  kernel=platform.release(), machine=platform.machine(), cpus=sorted(os.sched_getaffinity(0)),
                  seconds_per_case=args.seconds, planned_live_seconds=len(cases) * args.seconds,
                  steps=[], scope="Isolated loopback, Pixman, Linux software Vulkan and Windows CPU surfaces under Wine, audio off, 2 s statistics",
                  require_io_uring=args.require_io_uring, kernel_settings=kernel_settings(),
                  gpu_mode=args.gpu_mode, gpu_discovery=args.gpu_note,
                  render_node=str(args.render_node) if args.render_node else None, vaapi_paths={}, vaapi_prime_codecs=[])
    if args.nvenc_node:
        report.update(nvenc_node=str(args.nvenc_node), nvenc_codecs=args.nvenc_codec or ["h264", "h265"])
        cases.update(nvenc_cases(report["nvenc_codecs"]))
        report["scope"] += ". NVENC pairs use GLES2 and software decoding"
    if args.render_node:
        try:
            with (OUT / "vainfo.log").open("w") as stream:
                paths, prime = probe_vaapi(args.render_node, stream)
            report.update(vaapi_paths=paths, vaapi_prime_codecs=prime)
            cases.update(vaapi_prime_cases(prime))
            if prime:
                report["scope"] += ". VAAPI direct capture uses GLES2"
        except (OSError, ValueError, subprocess.TimeoutExpired) as exc:
            report.update(status="failed", failures=["vainfo"], error=str(exc))
            save(report)
            print(exc, file=sys.stderr)
            return 1
    report["planned_live_seconds"] = (len(cases) + 3) * args.seconds
    save(report)
    shutil.copy(ROOT / "packages.txt", OUT)
    installed = Path(os.environ["XDG_RUNTIME_DIR"]) / "installed"
    installed.mkdir()
    for name in ("waydisplay-client", "waydisplay-server", "waydisplay-security"):
        (installed / name).symlink_to(Path("/usr/bin") / name)
    (installed / "CMakeCache.txt").symlink_to(RELEASE / "CMakeCache.txt")

    commands = {
        "private-bus": ["dbus-run-session", "--", sys.executable, ROOT / "tests/regression/desktop.py", "private-bus"],
        "taskbar": [sys.executable, ROOT / "tests/regression/desktop.py", "taskbar"],
        "report-tests": [sys.executable, ROOT / "tests/regression/test_report.py"],
        "ctest": ["ctest", "--test-dir", BUILD / "build-tests", "--output-on-failure", "--no-tests=error",
                  "--output-junit", OUT / "ctest.xml", "--parallel", "2"],
        "generation": [RELEASE / "waydisplay_perf_generation"],
        "synthetic": [sys.executable, TOOLS / "run.py", RELEASE / "waydisplay_perf", OUT / "synthetic",
                      "--source-revision", revision, "--build-profile", "Release", "--warmup", "1", "--duration", "2", "--repeats", "2"],
    }
    for mode in ("udp", "tcp-server", "tcp-client"):
        commands["transport-" + mode] = [RELEASE / "waydisplay_perf_transport", "--mode", mode,
                                         "--warmup", "1", "--duration", "2", "--repeats", "2"]
    for name, settings in cases.items():
        commands[name] = live_command(name, settings, args.seconds, installed, report["vaapi_paths"].get(name))
    for codec in ("h264", "h265", "av1"):
        name = "windows-video-" + codec
        commands[name] = [sys.executable, ROOT / "tests/regression/windows_video.py", codec,
                          RELEASE / "waydisplay_perf_live_workload", OUT / name, str(args.seconds)]
    for name, command in commands.items():
        report["steps"].append(execute(name, command, args.require_io_uring, args.nvenc_node, args.render_node))
        save(report)
    failures = [step["name"] for step in report["steps"] if step["status"] == "failed"]
    measured = sum(s.get("metrics", {}).get("loopback_sample_s", 0) + s.get("windows_video", {}).get("measured_s", 0) for s in report["steps"])
    report.update(status="failed" if failures else "passed", failures=failures,
                  measured_live_seconds=round(measured, 3), finished_utc=datetime.datetime.now(datetime.UTC).isoformat())
    save(report)
    return int(bool(failures))


if __name__ == "__main__":
    sys.exit(main())
