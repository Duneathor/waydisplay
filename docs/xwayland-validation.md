# Xwayland runtime validation

Run this on the **server** inside WayDisplay (e.g. from its launched Konsole).
The test requires Xlib development headers (`libx11-dev` on Ubuntu,
`libx11` on Arch), but does not add a WayDisplay build or runtime dependency.
Use a matching WayDisplay client and initially disable encoded video with
`--video-mode off` to isolate compositor/input behavior.

```sh
cc -std=c11 -Wall -Wextra -Werror tests/xwayland_popup_smoke.c \
    $(pkg-config --cflags --libs x11) -o /tmp/wd-xwayland-smoke
```

## Software renderer policy

Start the server with `-v --compositor-renderer pixman`. The startup message
reports the requested policy; the ready message reports the server environment
again after each lazy start or restart. Neither message asserts that glamor
was actually disabled. From its launched terminal:

```sh
Xwayland -version
/tmp/wd-xwayland-smoke --check-software
```

The probe prints the X display, vendor, release and whether the actual X
server advertises DRI3. It fails if DRI3 is advertised under expected software
mode. Absence of DRI3 alone is not proof of the absence of glamor; inspect
Xwayland's startup stderr for the software backend and any EGL/glamor attempts.
Repeat after an Xwayland restart (use a disposable session; all existing X11
clients can be lost). If the server still probes EGL, the installed Xwayland
also supports the explicit `-shm` argument on Ubuntu 24.04. A diagnostic
launcher selected through wlroots' `WLR_XWAYLAND` can add it:

```sh
launcher_dir=$(mktemp -d)
cat >"$launcher_dir/Xwayland-shm" <<'SH'
#!/bin/sh
exec /usr/bin/Xwayland -shm "$@"
SH
chmod 700 "$launcher_dir/Xwayland-shm"
WLR_XWAYLAND="$launcher_dir/Xwayland-shm" waydisplay-server -v --compositor-renderer pixman
rm -r -- "$launcher_dir"
```

Use a private, user-owned path for the launcher on shared hosts. This is an
opt-in diagnostic, not an automatic replacement of the system Xwayland.

## Popup and focus integration

```sh
/tmp/wd-xwayland-smoke
```

Use real clicks in the **remote client**, not XTest or synthetic X11 events.
The fixture creates two managed windows and nested, override-redirect transient
windows, draws distinctive backgrounds and text, and prints input/focus events.

1. Click the popup owner, then the amber popup. It moves and opens a green
   submenu overlapping it. Click the green submenu. Expect a `PASS cycle` line
   (both press and release reached the submenu, keyboard focus was on the
   owner at release and both popups were destroyed).
2. Click the other window, return to the owner, and repeat several cycles.
3. With both popups open, click the other window, then refocus the owner using
   an uncovered area. The submenu must still be above the owner and clickable.
4. Repeat after resizing the remote output using the client's Ctrl+Alt+right-click
   menu. Check that both managed windows and popups still have their colors and
   text, and that the next click cycle succeeds. Verify actual Vivado menus and
   xeyes separately; this fixture does not exercise Java or GTK internals.
5. Run the same popup sequence with GLES2 or Vulkan on a hardware host. Do not
   require the software-mode DRI3 check on hardware.

If a click is lost entirely, the interactive fixture cannot infer that action:
compare its event log and the displayed windows. A successful X11 probe or a
fixture compilation is not a substitute for the interactive compositor test.
