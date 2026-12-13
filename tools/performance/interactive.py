#!/usr/bin/env python3
"""Exercise only the X11 viewer started by live_runner, on a dedicated display."""
import os
import subprocess
import sys
import time


def xdo(*args):
    return subprocess.check_output(["xdotool", *args], text=True).strip()


def main():
    duration = float(sys.argv[1])
    pid = os.environ["WAYDISPLAY_CLIENT_PID"]
    window, = xdo("search", "--all", "--onlyvisible", "--pid", pid, "--name", "^WayDisplay Client").splitlines()
    xdo("windowfocus", "--sync", window)
    geometry = dict(row.split("=") for row in xdo("getwindowgeometry", "--shell", window).splitlines())
    width = int(geometry["WIDTH"])
    height = int(geometry["HEIGHT"])
    start = time.monotonic()
    for index in range(6):
        time.sleep(max(0, start + duration * index / 8 - time.monotonic()))
        if xdo("getwindowfocus") != window:
            raise RuntimeError("viewer lost focus")
        xdo("mousemove", "--window", window, str(60 + 25 * index), "80")
        # A capture carries only the latest injection. Exercise movement, press
        # and release at distinct times instead of posting all three at once.
        spacing = min(0.2, duration / 32)
        time.sleep(spacing)
        if xdo("getwindowfocus") != window:
            raise RuntimeError("viewer lost focus")
        xdo("key", "--delay", str(round(spacing * 2000)), "space")
        if index == 2:
            xdo("windowsize", window, str(width + 64), str(height + 32))


if __name__ == "__main__":
    main()
