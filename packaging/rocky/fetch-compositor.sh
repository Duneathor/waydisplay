#!/usr/bin/env bash
set -euo pipefail
out=$(realpath -m "$1")
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
mkdir -p "$tmp/compositor-sources"
cd "$tmp/compositor-sources"
fetch() {
    local name=$1 url=$2 ref=$3
    git clone --depth 1 --branch "$ref" "$url" "$name"
    printf '%s\t%s\t%s\t%s\n' "$name" "$url" "$ref" "$(git -C "$name" rev-parse HEAD)" >> revisions.tsv
    rm -rf "$name/.git"
}
fetch meson https://github.com/mesonbuild/meson.git 1.9.2
fetch wayland https://gitlab.freedesktop.org/wayland/wayland.git 1.24.0
fetch wayland-protocols https://gitlab.freedesktop.org/wayland/wayland-protocols.git 1.47
fetch pixman https://gitlab.freedesktop.org/pixman/pixman.git pixman-0.46.4
fetch libdrm https://gitlab.freedesktop.org/mesa/libdrm.git libdrm-2.4.129
fetch xkbcommon https://github.com/xkbcommon/libxkbcommon.git xkbcommon-1.8.0
fetch libdisplay-info https://gitlab.freedesktop.org/emersion/libdisplay-info.git 0.3.0
fetch xcb-proto https://gitlab.freedesktop.org/xorg/proto/xcbproto.git xcb-proto-1.17.0
fetch libxcb https://gitlab.freedesktop.org/xorg/lib/libxcb.git libxcb-1.17.0
curl -fsSL --retry 3 https://xcb.freedesktop.org/dist/xcb-util-errors-1.0.1.tar.xz -o xcb-errors.tar.xz
echo '5628c87b984259ad927bacd8a42958319c36bdf4b065887803c9d820fb80f357  xcb-errors.tar.xz' | sha256sum -c -
mkdir xcb-errors
tar -xJf xcb-errors.tar.xz -C xcb-errors --strip-components=1
rm xcb-errors.tar.xz
fetch wlroots https://gitlab.freedesktop.org/wlroots/wlroots.git 0.20.2
tar -C "$tmp" -czf "$out" compositor-sources
