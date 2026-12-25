"""Normalize WayDisplay endpoint logs without a fixed list of telemetry fields."""
import json
import math
import re
from collections import Counter, defaultdict
from xml.etree import ElementTree

LOG = re.compile(r'^(?:\[([^]]+)\] )?WayDisplay \[(\w+)\]: (.*)')
FIELD = re.compile(r'(?:^|\s)([\w.-]+)=([^\s]+)')
SECRET = re.compile(r'(?i)\b([\w.-]*(?:token|password|secret|private_key)[\w.-]*)=\S+')


def value(raw):
    if re.fullmatch(r'-?\d+', raw):
        return int(raw)
    if re.fullmatch(r'-?\d+\.\d+', raw):
        number = float(raw)
        if math.isfinite(number):
            return number
    if re.fullmatch(r'\d+x\d+:\d+(?:,\d+x\d+:\d+)*', raw):
        return {key: int(count) for key, count in (pair.split(':') for pair in raw.split(','))}
    return raw


def event(text):
    timestamp, level = None, "external"
    if match := LOG.match(text):
        timestamp, level, text = match.groups()
    text = SECRET.sub(r'\1=[redacted]', text)
    if text.startswith(("wd-trace ", "wd_uring_perf ")):
        group, _, body = text.partition(" ")
    else:
        group, sep, body = text.partition(": ")
        if not sep or "=" in group:
            group, body = "message", text
    fields = {key: value(raw) for key, raw in FIELD.findall(body)}
    row = dict(time=timestamp, level=level, group=group, fields=fields)
    if group == "message" or not fields or level in ("warn", "error"):
        row["message"] = text
    return row


def endpoint(path, window):
    """Log offsets classify emissions. An interval can straddle the warmup boundary."""
    levels, groups = Counter(), Counter()
    socket_fallbacks = uring_completions = 0
    samples = []
    link_budgets = []
    intervals = defaultdict(dict)
    emitted_intervals = 0
    with path.open("rb") as stream, path.with_suffix(".jsonl").open("w") as output:
        offset = 0
        for line_no, raw in enumerate(stream, 1):
            end = offset + len(raw)
            row = event(raw.decode(errors="replace").rstrip())
            measured = bool(window and window[0] <= offset and end <= window[1])
            offset = end
            row.update(line=line_no, in_window=measured)
            output.write(json.dumps(row, separators=(",", ":"), allow_nan=False) + "\n")
            levels[row["level"]] += 1
            groups[row["group"]] += 1
            if row["group"] == "wd_uring_perf" and isinstance(row["fields"].get("completions"), int):
                uring_completions += row["fields"]["completions"]
            if b"io_uring" in raw and b"using nonblocking sockets" in raw:
                socket_fallbacks += 1
            if row["group"] == "bandwidth plan" and "link_safe" in row["fields"]:
                link_budgets.append(row["fields"]["link_safe"])
            if measured and row["group"].endswith("/interval") and row["fields"]:
                emitted_intervals += 1
                group = intervals[row["group"]]
                for key, sample in row["fields"].items():
                    item = group.setdefault(key, {"count": 0})
                    item["count"] += 1
                    item["last"] = sample
                    if isinstance(sample, (int, float)):
                        item["min"] = min(item.get("min", sample), sample)
                        item["max"] = max(item.get("max", sample), sample)
            if row["level"] in ("error", "warn") and len(samples) < 4:
                samples.append(dict(line=line_no, level=row["level"], detail=row["message"][:300]))
    stats = path.with_suffix(".intervals.json")
    stats.write_text(json.dumps(intervals, indent=2, allow_nan=False) + "\n")
    return dict(levels=levels, groups=groups, diagnostics=samples, interval_records_in_window=emitted_intervals,
                link_budgets_kib_per_sec=link_budgets,
                socket_fallbacks=socket_fallbacks, uring_completions=uring_completions,
                intervals=stats.name, events=path.with_suffix(".jsonl").name)


def live_result(directory):
    manifest = json.loads((directory / "manifest.json").read_text())
    run, = manifest["runs"]
    folder = directory / run["logs"]
    windows = run.get("log_window_bytes", {})
    endpoints = {}
    for name in ("server.log", "client.log", "reconnected.log"):
        if (folder / name).is_file():
            endpoints[name] = endpoint(folder / name, windows.get(name))
    return dict(metrics=run, endpoints=endpoints, options=manifest["options"],
                builds=manifest["profiles"], workload=manifest["workload"])


def ctest_result(path):
    cases = []
    for case in ElementTree.parse(path).iter("testcase"):
        status = "passed"
        if case.find("failure") is not None or case.find("error") is not None:
            status = "failed"
        elif case.find("skipped") is not None or case.get("status") in ("notrun", "disabled"):
            status = "skipped"
        cases.append(dict(name=case.attrib["name"], seconds=float(case.get("time", 0)), status=status))
    if not cases:
        raise ValueError("empty CTest report")
    return dict(counts=Counter(c["status"] for c in cases), cases=cases)


def summary(report):
    """Small entry point for comparing runs without loading logs or every CTest case."""
    result = {k: v for k, v in report.items() if k != "steps"}
    result["steps"] = {}
    for step in report["steps"]:
        item = {k: step[k] for k in ("status", "reason", "counts", "elapsed_s", "exit_code", "error") if k in step}
        if "cases" in step:
            item["failed"] = [c["name"] for c in step["cases"] if c["status"] == "failed"]
            item["skipped"] = [c["name"] for c in step["cases"] if c["status"] == "skipped"]
        if "desktop" in step:
            item.update(step["desktop"])
        if "windows_video" in step:
            item.update(step["windows_video"])
        if "metrics" in step:
            metrics = step["metrics"]
            item["uring_completions"] = {n: e["uring_completions"] for n, e in step.get("endpoints", {}).items()}
            item["socket_fallbacks"] = sum(e["socket_fallbacks"] for e in step.get("endpoints", {}).values())
            for key in ("profile", "tile_transport", "requested_tile_transport", "vaapi_video", "loopback_sample_s", "loopback_tx_kib_per_sec", "inputs_offered", "inputs_correlated", "input_p50_ms", "input_p95_ms",
                        "input_p99_ms", "remote_present_fps", "frame_interval_p99_ms", "video_presents",
                        "video_resize_recovery_ms", "server_cpu_percent", "client_cpu_percent", "server_rss_bytes_end",
                        "client_rss_bytes_end", "nvenc_encoders", "gpu_intervals", "gpu_nvenc_prime_ok",
                        "gpu_nvenc_upload_ok", "gpu_nvenc_prime_failed", "nvenc_prime_pct", "nvenc_convert_avg_us",
                        "gpu_capture_attempts", "gpu_eligible", "gpu_export_ok", "gpu_encode_attempts", "gpu_encode_ok",
                        "gpu_encode_failed", "gpu_export_failed", "active_renderer", "encoder_policy", "logs"):
                if key in metrics:
                    item[key] = metrics[key]
        result["steps"][step["name"]] = item
    result["prime_minus_upload"] = {}
    for codec in ("h264", "h265", "av1"):
        prime = result["steps"].get(f"nvenc-{codec}-prime", {})
        upload = result["steps"].get(f"nvenc-{codec}-upload", {})
        if prime.get("status") == upload.get("status") == "passed":
            result["prime_minus_upload"][codec] = {
                key: round(prime[key] - upload[key], 3)
                for key in ("loopback_tx_kib_per_sec", "remote_present_fps", "frame_interval_p99_ms",
                            "server_cpu_percent", "client_cpu_percent", "server_rss_bytes_end")
                if isinstance(prime.get(key), (int, float)) and isinstance(upload.get(key), (int, float))
            }
    result["tcp_minus_udp"] = {}
    for name, tcp in result["steps"].items():
        if not name.endswith("-tcp") or tcp["status"] != "passed":
            continue
        base = name.removesuffix("-tcp")
        udp = result["steps"].get(base, {})
        if udp.get("status") != "passed" or udp.get("tile_transport") != "udp" or tcp.get("tile_transport") != "tcp":
            continue
        result["tcp_minus_udp"][base] = {
            k: round(tcp[k] - udp[k], 3)
            for k in ("loopback_tx_kib_per_sec", "input_p95_ms", "remote_present_fps",
                      "frame_interval_p99_ms", "server_cpu_percent", "client_cpu_percent")
            if isinstance(tcp.get(k), (int, float)) and isinstance(udp.get(k), (int, float))
        }
    return result
