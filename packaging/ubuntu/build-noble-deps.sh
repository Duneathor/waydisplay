#!/usr/bin/env bash
set -euo pipefail
prefix=/opt/waydisplay-deps
wlroots_ref=${1:-0.20.2}
mkdir -p /src
cd /src
meson_build() {
 local name=$1 url=$2 ref=$3 requirement=$4; shift 4
 if pkg-config --exists "$requirement"; then echo "APT satisfies $requirement"; return; fi
 git clone --depth 1 --branch "$ref" "$url" "$name"
 meson setup "$name/build" "$name" --prefix="$prefix" --libdir=lib/x86_64-linux-gnu --buildtype=release "$@"
 ninja -C "$name/build" -j "$(nproc)"
 ninja -C "$name/build" install
}
# Only build components that fail the specified version/ABI check.
meson_build wayland https://gitlab.freedesktop.org/wayland/wayland.git 1.24.0 'wayland-server >= 1.24.0' -Ddocumentation=false -Dtests=false
meson_build wayland-protocols https://gitlab.freedesktop.org/wayland/wayland-protocols.git 1.47 'wayland-protocols >= 1.47' -Dtests=false
meson_build pixman https://gitlab.freedesktop.org/pixman/pixman.git pixman-0.46.4 'pixman-1 >= 0.44.0' -Dtests=disabled
meson_build libdisplay-info https://gitlab.freedesktop.org/emersion/libdisplay-info.git 0.3.0 'libdisplay-info >= 0.3.0'
# XCB-errors is required by wlroots 0.20 and may be absent in Noble.
if ! pkg-config --exists 'xcb-errors >= 1.0.1'; then
  archive=/tmp/xcb-util-errors-1.0.1.tar.xz
  curl --fail --location --retry 3 \
    https://xcb.freedesktop.org/dist/xcb-util-errors-1.0.1.tar.xz \
    --output "$archive"
  echo '5628c87b984259ad927bacd8a42958319c36bdf4b065887803c9d820fb80f357  /tmp/xcb-util-errors-1.0.1.tar.xz' | sha256sum -c -
  mkdir -p /src/xcb-util-errors
  tar -xJf "$archive" -C /src/xcb-util-errors --strip-components=1
  (cd /src/xcb-util-errors && \
    ./configure --prefix="$prefix" --libdir="$prefix/lib/x86_64-linux-gnu" && \
    make -j "$(nproc)" && make install)
fi
# SDL3: Noble does not normally provide libsdl3-dev.
if ! pkg-config --exists 'sdl3 >= 3.2.0'; then
 git clone --depth 1 --branch release-3.4.2 https://github.com/libsdl-org/SDL.git SDL
 cmake -S SDL -B SDL/build -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_INSTALL_PREFIX="$prefix" -DSDL_TEST_LIBRARY=OFF -DSDL_TESTS=OFF
 cmake --build SDL/build --parallel "$(nproc)"
 cmake --install SDL/build
fi
# FFmpeg 8 is needed when the current WayDisplay checkout requires libavcodec 62.
# Noble's FFmpeg 6 libraries remain APT-managed; this is a private, distinct ABI.
if ! pkg-config --exists 'libavcodec >= 62.0.0'; then
 git clone --depth 1 --branch n8.0.1 https://github.com/FFmpeg/FFmpeg.git FFmpeg
 (cd FFmpeg && ./configure --prefix="$prefix" --libdir="$prefix/lib/x86_64-linux-gnu" \
   --enable-shared --disable-static --disable-doc --disable-programs \
   --enable-gpl --enable-libx264 --enable-libx265 --enable-libaom --enable-libdav1d \
   --enable-vaapi --enable-vulkan --enable-pic && \
   make -j "$(nproc)" && make install)
fi
# wlroots 0.20: only source-build when Noble cannot supply the exact ABI.
meson_build wlroots https://gitlab.freedesktop.org/wlroots/wlroots.git "$wlroots_ref" 'wlroots-0.20 >= 0.20.0' -Dexamples=false -Dxwayland=enabled
