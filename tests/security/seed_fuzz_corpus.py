#!/usr/bin/env python3
"""Generate deterministic, synthetic security fuzz seeds in a build directory."""
import argparse
from pathlib import Path
import struct


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("output", type=Path)
    args = parser.parse_args()
    replay = args.output / "replay"
    udp = args.output / "udp"
    replay.mkdir(parents=True, exist_ok=True)
    udp.mkdir(parents=True, exist_ok=True)
    # Four-byte replay operations: selector, little-endian delta, commit flag.
    def ops(*items):
        return b"".join(struct.pack("<BHB", *item) for item in items)
    (replay / "duplicates").write_bytes(ops((0, 0, 1), (4, 0, 1), (7, 0, 1)))
    (replay / "growth").write_bytes(ops((0, 1024, 1), (2, 0, 1), (16, 2048, 1), (3, 0, 1)))
    (replay / "limit").write_bytes(ops((5, 0, 1), (5, 1, 1), (1, 1, 1), (7, 0, 1)))
    # Existing synthetic known-answer vector (test_udp.c), plus malformed
    # length and header boundaries. No user credentials or captured traffic.
    vector = bytes.fromhex("57440104000000000000000000000000189754032fc823dc8106b72a66d75a194abb2625e1c188bf2093af6840abf008")
    (udp / "vector").write_bytes(vector)
    (udp / "truncated").write_bytes(vector[:-1])
    (udp / "header").write_bytes(vector[:16])
    (udp / "max_datagram").write_bytes(vector[:16] + bytes(65507 - 16))
    for i in range(len(vector)):
        (udp / f"mutation_{i:02d}").write_bytes(bytes((i, 0)))
    (udp / "short_output").write_bytes(bytes((17, 3)))


if __name__ == "__main__":
    main()
