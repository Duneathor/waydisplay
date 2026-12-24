"""Probe one render node as the benchmark user in an isolated Arch container."""
import argparse
import os
import re
import subprocess
import sys
from pathlib import Path

CODECS = {"h264": "h264_nvenc", "h265": "hevc_nvenc", "av1": "av1_nvenc"}


def vaapi_paths(text):
    # Match the same 8-bit profiles and entrypoints as the production probes.
    paths = {}
    for codec, profile in (("h264", "H264High"), ("h265", "HEVCMain"), ("av1", "AV1Profile0")):
        entries = set(re.findall(rf"VAProfile{profile}\s*:\s*VAEntrypoint(\w+)", text))
        encode = bool(entries & {"EncSlice", "EncSliceLP"})
        decode = "VLD" in entries
        if encode or decode:
            paths[codec] = "both" if encode and decode else "encode" if encode else "decode"
    return paths


def vaapi_prime_codecs(text, paths):
    if not re.search(r"VAProfileNone\s*:\s*VAEntrypointVideoProc\b", text):
        return []
    return [codec for codec, direction in paths.items() if direction in ("encode", "both")]


def probe_vaapi(node, stream):
    env = os.environ.copy()
    env.pop("LIBGL_ALWAYS_SOFTWARE", None)
    result = subprocess.run(["vainfo", "--display", "drm", "--device", str(node)],
                            stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=30, env=env,
                            text=True, errors="replace")
    stream.write(result.stdout)
    paths = vaapi_paths(result.stdout)
    if result.returncode or not paths:
        raise ValueError(f"no compatible VAAPI profiles on {node}, check permissions and driver")
    return paths, vaapi_prime_codecs(result.stdout, paths)


def probe_nvenc(codecs, stream):
    # FFmpeg registers wrappers even when the GPU can't encode that codec.
    # Use the same input format, dimensions and low-latency settings as the live runs.
    available = []
    for codec in codecs:
        command = ["ffmpeg", "-nostdin", "-hide_banner", "-loglevel", "error", "-f", "lavfi",
                   "-i", "color=size=800x600:rate=60,format=nv12", "-frames:v", "1",
                   "-c:v", CODECS[codec], "-preset", "p3", "-tune", "ull", "-rc", "cbr",
                   "-rc-lookahead", "0", "-delay", "0", "-zerolatency", "1", "-forced-idr", "1",
                   "-b:v", "4M", "-f", "rawvideo", "pipe:1"]
        try:
            result = subprocess.run(command, stdout=subprocess.PIPE, stderr=stream, timeout=20)
        except subprocess.TimeoutExpired:
            print(f"{codec} probe timed out", file=stream)
            continue
        if result.returncode == 0 and result.stdout:
            available.append(codec)
    return available


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("backend", choices=("vaapi", "nvenc"))
    parser.add_argument("node", type=Path)
    parser.add_argument("--codec", choices=tuple(CODECS), action="append")
    args = parser.parse_args()
    try:
        if args.backend == "nvenc":
            requested = list(dict.fromkeys(args.codec or CODECS))
            codecs = probe_nvenc(requested, sys.stderr)
            if not codecs or (args.codec and codecs != requested):
                raise ValueError("no usable NVENC device for the requested codecs")
            print(len(codecs), *codecs)
        else:
            paths, prime = probe_vaapi(args.node, sys.stderr)
            score = sum(2 if path == "both" else 1 for path in paths.values())
            # Prefer the widest codec coverage, then direct capture support.
            print(score * 10 + len(prime), *(f"{key}:{val}" for key, val in paths.items()))
    except (OSError, ValueError, subprocess.TimeoutExpired) as exc:
        print(exc, file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
