"""Exercise installed WayDisplay binaries, isolated from any real login session."""
import argparse
from contextlib import contextmanager
import json
import os
from pathlib import Path
import signal
import subprocess as sp
import sys
import tempfile
import time


def wait_for(predicate, description, seconds=12):
    deadline = time.monotonic() + seconds
    while time.monotonic() < deadline:
        if predicate():
            return
        time.sleep(.05)
    raise RuntimeError("timeout waiting for " + description)


@contextmanager
def running(log, command, **env):
    with log.open("w") as stream:
        proc = sp.Popen(command, env=dict(os.environ, **env), stdout=stream, stderr=sp.STDOUT)
        try:
            yield proc
        except Exception:
            if Path("events").exists():
                print([x for x in Path("events").read_text().splitlines() if not x.startswith("app")], file=sys.stderr)
            print(log.read_text(errors="replace")[-3000:], file=sys.stderr)
            raise
        finally:
            if proc.poll() is None:
                proc.send_signal(signal.SIGINT)
                try:
                    proc.wait(timeout=8)
                except sp.TimeoutExpired:
                    proc.kill()
                    proc.wait()
                    raise


def server(port, launch, *, verbose=True):
    return ["waydisplay-server", *(["-v"] if verbose else []), "--listen-ipv4", "127.0.0.1", "--tcp-port", str(port),
            "--compositor-renderer", "pixman", "--video-encoder", "off", "--launch-command", launch]


def bus_id(address):
    reply = sp.run(["dbus-send", "--session", "--print-reply", "--dest=org.freedesktop.DBus",
                    "/", "org.freedesktop.DBus.GetId"], env=dict(os.environ, DBUS_SESSION_BUS_ADDRESS=address),
                   capture_output=True, text=True, timeout=3)
    return reply.stdout.split('"')[1] if not reply.returncode else None


def check_bus_logging(address, log, *, verbose):
    # A service that exits before claiming its name gives a synchronous reply
    # after both the daemon and the service have written to stderr.
    reply = sp.run(["dbus-send", "--session", "--print-reply", "--dest=org.freedesktop.DBus",
                    "/org/freedesktop/DBus", "org.freedesktop.DBus.StartServiceByName",
                    "string:org.waydisplay.LogProbe", "uint32:0"],
                   env=dict(os.environ, DBUS_SESSION_BUS_ADDRESS=address), capture_output=True, text=True, timeout=4)
    if "org.freedesktop.DBus.Error.Spawn.ChildExited" not in reply.stderr:
        raise RuntimeError(f"failed to activate logging probe: {reply.stderr}")
    output = log.read_text(errors="replace")
    if "wd-app-stderr" not in output.splitlines():
        raise RuntimeError("direct application stderr lost")
    for marker in ("org.waydisplay.LogProbe", "wd-activated-stderr"):
        if (marker in output) != verbose:
            raise RuntimeError(f"unexpected visibility of {marker} with verbose={verbose}")


def private_bus():
    host = bus_id(os.environ["DBUS_SESSION_BUS_ADDRESS"])
    services = Path("dbus-1/services")
    services.mkdir(parents=True)
    (services / "org.waydisplay.LogProbe.service").write_text(
        "[D-BUS Service]\nName=org.waydisplay.LogProbe\nExec=/bin/sh -c 'echo wd-activated-stderr >&2; exit 1'\n")
    launch = 'echo wd-app-stderr >&2; printf "%s\\n" "$DBUS_SESSION_BUS_ADDRESS" > "$PROBE"; exec sleep 60'
    a, b = Path("a"), Path("b")
    with running(Path("first.log"), server(5500, launch, verbose=False),
                 XDG_DATA_HOME=str(Path.cwd()), PROBE=str(a.absolute())) as first:
        wait_for(lambda: a.exists() and a.stat().st_size, "first application")
        address = a.read_text().strip()
        one = bus_id(address)
        check_bus_logging(address, Path("first.log"), verbose=False)
        with running(Path("second.log"), server(5501, launch),
                     XDG_DATA_HOME=str(Path.cwd()), PROBE=str(b.absolute())) as second:
            wait_for(lambda: b.exists() and b.stat().st_size, "second application")
            other = b.read_text().strip()
            two = bus_id(other)
            if not all([one, two, host]) or len({one, two, host}) != 3:
                raise RuntimeError("session buses missing or shared")
            check_bus_logging(other, Path("second.log"), verbose=True)
        if second.returncode or bus_id(other) or bus_id(address) != one:
            raise RuntimeError("second session shutdown leaked or affected first session")
    if first.returncode or bus_id(address) or bus_id(os.environ["DBUS_SESSION_BUS_ADDRESS"]) != host:
        raise RuntimeError("first session shutdown leaked or affected parent bus")
    with running(Path("host.log"), server(5502, launch), PROBE=str(Path("host").absolute()),
                 WAYDISPLAY_SESSION_BUS="host"):
        wait_for(lambda: Path("host").exists() and Path("host").stat().st_size, "host application")
        if bus_id(Path("host").read_text().strip()) != host:
            raise RuntimeError("explicit host session not respected")
    return dict(distinct_buses=3, private_buses_stopped=2, host_opt_in=True, bus_logging_modes=["quiet", "verbose"])


def taskbar():
    log, events = Path("server.log"), Path("events")
    source, target = Path("source.bin").absolute(), Path("target.bin").absolute()
    source.write_bytes(bytes(range(256)) * 805)
    partial = target.with_suffix(".bin.waydisplay-part")
    partial.touch(mode=0o600)
    partial.write_bytes(source.read_bytes()[:47113])
    client = ["waydisplay-client", "localhost", "5500", "--send-file", str(source), "--display-size", "800x600", "--no-audio",
              "--tile-transport", "tcp", "--video-mode", "off", "-v"]
    def seen(token, count=1, file=events):
        wait_for(lambda: file.exists() and file.read_text(errors="replace").count(token) >= count, token)

    def xdo(*args):
        return sp.check_output(["xdotool", *args], text=True, timeout=4).strip()

    def click(x, y):
        xdo("mousemove", "--window", win, str(x), str(y), "click", "1")

    def verify_strip(index, visible=True):
        def sample():
            result = sp.run(["desktop-window", win, str(90 + 212 * index)], timeout=3)
            return result.returncode == (0 if visible else 1)
        wait_for(sample, "rendered taskbar indicator")

    def menu(row):
        xdo("mousemove", "--window", win, "50", "50", "keydown", "ctrl", "keydown", "alt",
            "click", "3", "keyup", "alt", "keyup", "ctrl")
        click(112, 50 + 7 + row * 20 + 10)

    keys = []
    def check_key(index):
        xdo("key", "space")
        keys.append(index)
        seen("key" + str(index), keys.count(index))
        if [int(x[3:]) for x in events.read_text().splitlines() if x.startswith("key")] != keys:
            raise RuntimeError("keyboard focus went to the wrong application")

    command = server(5500, "exec desktop-window") + ["--receive-file", str(target), "--keyboard-layout", "us,de"]
    with running(log, command, TEST_XWAYLAND="1") as srv:
        seen("app0 ")
        with running(Path("client.log"), client, SDL_VIDEO_DRIVER="x11"):
            win = xdo("search", "--sync", "--onlyvisible", "--name", "WayDisplay Client").splitlines()[0]
            xdo("windowfocus", win)
            seen("client connected;", file=log)
            seen("Receiving file from offset 47113", file=log)
            wait_for(target.exists, "completed file")
            if source.read_bytes() != target.read_bytes() or partial.exists():
                raise RuntimeError("resumed file differed from original")
            check_key(0)
            menu(1)
            wait_for(lambda: sp.run(["desktop-window", "--overlay", win], timeout=3).returncode == 0, "statistics overlay")
            menu(1)
            wait_for(lambda: sp.run(["desktop-window", "--overlay", win], timeout=3).returncode == 1, "hidden overlay")
            menu(0)
            xdo("type", "vfive")
            xdo("key", "Return")
            seen("compose-ok")
            xdo("key", "F8")
            seen("png-offered")
            wait_for(lambda: sp.run(["desktop-window", "--read-png"], timeout=3,
                                    env=dict(os.environ, SDL_VIDEO_DRIVER="x11")).returncode == 0, "remote PNG")
            for i in [1, 2]:
                menu(2)  # Launch default
                seen(f"app{i} ")
                seen(f"focus{i}")
                check_key(i)
            drivers = [s.split()[1] for s in events.read_text().splitlines() if s.startswith("app")]
            if drivers != ["wayland", "x11", "wayland"]:
                raise RuntimeError(f"unexpected desktop fixture drivers {drivers}")
            verify_strip(2)
            addresses = {s.split()[2] for s in events.read_text().splitlines() if s.startswith("app")}
            if len(addresses) != 1 or not bus_id(addresses.pop()):
                raise RuntimeError("menu launches must reuse the startup application's private bus")
            click(40, 581)
            seen("action=focus", file=log)
            check_key(0)
            click(40, 581)
            seen("action=minimize", file=log)
            check_key(2)
            click(40, 581)
            seen("action=restore", file=log)
            check_key(0)
            verify_strip(0)
            menu(4)  # Toggle taskbar
            seen("visibility=hidden", file=log)
            verify_strip(0, False)
            check_key(0)
            xdo("keydown", "alt", "key", "Tab")
            seen("direction=forward", file=log)
            check_key(2)
            xdo("key", "Tab")
            seen("direction=forward", 2, log)
            check_key(1)
            xdo("keydown", "shift", "key", "Tab", "keyup", "shift", "keyup", "alt")
            seen("direction=reverse", file=log)
            check_key(2)
            menu(4)
            seen("visibility=shown", file=log)
            verify_strip(2)
            click(245, 581)
            seen("action=focus", 2, log)
            check_key(1)
            verify_strip(1)
            click(245, 581)
            seen("action=minimize", 2, log)
            check_key(2)
            menu(5)
            seen("direction=forward", 3, log)
            check_key(1)
            verify_strip(1)
            if "unexpected-tab" in events.read_text():
                raise RuntimeError("Alt+Tab leaked into the application")
    if srv.returncode:
        raise RuntimeError("server failed during shutdown")
    return dict(windows=3, drivers=drivers, stats_toggle=True, composed_paste=True,
                file_resume=True, png_clipboard=True, rendered_strip_checks=6, shared_private_bus=True, keyboard_targets=keys,
                minimize_restore=True, visibility_toggles=2, forward=2, reverse=1, menu_switch=True)


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("case", choices=["private-bus", "taskbar"])
    args = parser.parse_args()
    with tempfile.TemporaryDirectory() as root:
        os.chdir(root)
        os.environ.update(XDG_RUNTIME_DIR=root, WAYDISPLAY_SESSION_BUS="private")
        print(json.dumps(private_bus() if args.case == "private-bus" else taskbar()))
