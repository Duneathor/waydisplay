#!/usr/bin/env bash
set -euo pipefail
useradd -m builder
install -d -o builder -g builder /work /results
cp -R /source/. /work/
chown -R builder:builder /work
cd /work/packaging/arch

# Evaluate the local recipe as the package builder. CTest runs at container
# startup, so install check dependencies even when makepkg defers check().
runuser -u builder -- makepkg --printsrcinfo > /tmp/waydisplay.srcinfo
mapfile -t packages < <(awk '$1 ~ /^(depends|makedepends|checkdepends)$/ {print $3}' /tmp/waydisplay.srcinfo)
test "${#packages[@]}" -gt 0
pacman -Syu --noconfirm --needed "${packages[@]}" wine ttf-dejavu xorg-server-xvfb xorg-xauth xdotool iproute2 mesa vulkan-swrast libva-utils intel-media-driver x264 x265
pacman -Scc --noconfirm

runuser -u builder -- env WAYDISPLAY_PACKAGE_REGRESSION=1 WAYDISPLAY_PACKAGE_LOG_LEVEL=DEBUG \
    CMAKE_BUILD_PARALLEL_LEVEL="${JOBS:-4}" makepkg --noconfirm --nocheck
pacman -U --noconfirm waydisplay-[0-9]*-x86_64.pkg.tar.zst
cc -O2 tests/regression/desktop_window.c -o /usr/local/bin/desktop-window $(pkg-config --cflags --libs sdl3 x11)
pacman -Q > /work/packages.txt
for name in waydisplay-client waydisplay-server waydisplay-security; do
    test -x "/usr/bin/$name"
done
