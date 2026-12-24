#!/usr/bin/env bash
set -euo pipefail
prefix=$(realpath -m "$1")
cd compositor-sources
# Use the pinned Meson source shipped in the SRPM, not EL9 system Meson.
meson() { python3 "$PWD/meson/meson.py" "$@"; }
meson --version
export PKG_CONFIG_PATH="$prefix/lib/pkgconfig:$prefix/share/pkgconfig${PKG_CONFIG_PATH:+:$PKG_CONFIG_PATH}"
export PATH="$prefix/bin:$PATH"
export LD_LIBRARY_PATH="$prefix/lib${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
export PYTHONPATH="$prefix/lib/python3.9/site-packages:$prefix/lib64/python3.9/site-packages${PYTHONPATH:+:$PYTHONPATH}"
meson_build() {
    local name=$1; shift
    meson setup "$name/build" "$name" --prefix="$prefix" --libdir=lib --buildtype=release --wrap-mode=nodownload -Dwerror=false "$@"
    meson compile -C "$name/build" -j "$(nproc)"
    meson install -C "$name/build"
}
meson_build wayland -Ddocumentation=false -Dtests=false
meson_build wayland-protocols -Dtests=false
meson_build pixman -Dtests=disabled
meson_build libdrm -Dtests=false -Dman-pages=disabled
# The private build prefix disappears after rpmbuild. Use EL9's installed
# keyboard layouts and Compose data even without xkeyboard-config.pc.
meson_build xkbcommon -Denable-docs=false -Denable-tools=false -Denable-x11=false -Denable-xkbregistry=false \
    -Dxkb-config-root=/usr/share/X11/xkb -Dxkb-config-extra-path=/etc/xkb -Dx-locale-root=/usr/share/X11/locale
meson_build libdisplay-info
(cd xcb-proto && ./autogen.sh --prefix="$prefix" --libdir="$prefix/lib" && make install)
# xcb-proto installs its Python generator into the selected Python site directory.
while IFS= read -r path; do export PYTHONPATH="$path:$PYTHONPATH"; done < <(find "$prefix" -type d -name site-packages)
(cd libxcb && ./autogen.sh --prefix="$prefix" --libdir="$prefix/lib" && make -j "$(nproc)" && make install)
(cd xcb-errors && ./configure --prefix="$prefix" --libdir="$prefix/lib" && make -j "$(nproc)" && make install)
meson_build wlroots -Dexamples=false -Dxwayland=enabled -Dsession=enabled -Dbackends=drm,libinput,x11 -Drenderers=gles2,vulkan
pkg-config --atleast-version=0.20.2 wlroots-0.20
# Collect upstream notices, including files that are not installed by Meson.
mkdir -p "$prefix/licenses"
for name in wayland wayland-protocols pixman libdrm xkbcommon libdisplay-info xcb-proto libxcb xcb-errors wlroots; do
    mkdir -p "$prefix/licenses/$name"
    find "$name" -maxdepth 1 -type f \( -iname 'copying*' -o -iname 'license*' -o -iname 'copyright*' \) -exec cp -t "$prefix/licenses/$name" {} +
done
