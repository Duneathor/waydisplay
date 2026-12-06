#!/usr/bin/env bash
set -euo pipefail
modules=(liburing libzstd sdl3 wlroots-0.20 wayland-server wayland-protocols xkbcommon pixman-1 libdrm libavcodec libavutil libswscale libva libpipewire-0.3 opus)
if [[ ${WAYDISPLAY_ENABLE_SECURITY:-OFF} == ON ]]; then
  modules+=(openssl)
  pkg-config --atleast-version=3.5 openssl || { echo "Security requires OpenSSL >= 3.5" >&2; exit 1; }
fi
for mod in "${modules[@]}"; do
  pkg-config --print-errors --exists "$mod" || { echo "Missing: $mod" >&2; exit 1; }
  printf '%-24s %s\n' "$mod" "$(pkg-config --modversion "$mod")"
done
pkg-config --atleast-version=0.20.0 wlroots-0.20
pkg-config --atleast-version=0.3.50 libpipewire-0.3
command -v wayland-scanner
command -v Xwayland
