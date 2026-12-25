#!/usr/bin/env bash
# Shared by the Linux cross build and the Windows MSYS2 build. Keep FFmpeg
# replaceable, with no muxers, network protocols, encoders or GPU dependencies.
set -euo pipefail
out=${1:?destination}
jobs=${JOBS:-4}
mkdir -p "$out"
out=$(cd "$out" && pwd)
fetch() {
    if [[ ! -f $1 ]]; then curl -fsSL --retry 3 "$2" -o "$1"; fi
    echo "$3  $1" | sha256sum -c -
    tar -xJf "$1"
}
fetch dav1d.tar.xz https://download.videolan.org/pub/videolan/dav1d/1.5.3/dav1d-1.5.3.tar.xz 732010aa5ef461fa93355ed2c6c5fedb48ddc4b74e697eaabe8907eaeb943011
fetch ffmpeg.tar.xz https://ffmpeg.org/releases/ffmpeg-8.1.4.tar.xz 8155bdaf6640bfcec206d543a152832d1737a225eb64edf7d9e4f912f0f04bac
cross=()
toolchain=()
if [[ $(uname -s) == Linux ]]; then
    cat > mingw.ini <<'CROSS'
[binaries]
c = 'x86_64-w64-mingw32-gcc'
ar = 'x86_64-w64-mingw32-ar'
strip = 'x86_64-w64-mingw32-strip'
windres = 'x86_64-w64-mingw32-windres'
[host_machine]
system = 'windows'
cpu_family = 'x86_64'
cpu = 'x86_64'
endian = 'little'
CROSS
    cross=(--cross-file mingw.ini)
    toolchain=(--enable-cross-compile --cross-prefix=x86_64-w64-mingw32- --target-os=mingw32 --arch=x86_64)
fi
meson setup davbuild dav1d-1.5.3 "${cross[@]}" --prefix="$out/dav" --libdir=lib --buildtype=release \
    -Ddefault_library=static -Denable_tools=false -Denable_tests=false
meson compile -C davbuild -j "$jobs"
meson install -C davbuild
export PKG_CONFIG_PATH="$out/dav/lib/pkgconfig"
cd ffmpeg-8.1.4
./configure --prefix="$out" "${toolchain[@]}" --pkg-config=pkg-config --pkg-config-flags=--static \
    --disable-everything --disable-autodetect --disable-programs --disable-doc --disable-network \
    --disable-avdevice --disable-avfilter --disable-avformat --disable-swresample --disable-static --enable-shared \
    --enable-libdav1d --enable-decoder=h264,hevc,libdav1d --enable-parser=h264,hevc,av1 \
    --extra-ldflags='-static-libgcc -static'
make -j"$jobs"
make install
cp COPYING.LGPLv2.1 "$out/FFmpeg-LICENSE.txt"
cp ../dav1d-1.5.3/COPYING "$out/dav1d-LICENSE.txt"
for lib in avcodec avutil swscale; do
    cp lib$lib/$lib*.def "$out/lib/$lib.def"
done
# Ship corresponding source and the exact build recipe with the shared libraries.
mkdir -p "$out/sources"
cp ../ffmpeg.tar.xz ../dav1d.tar.xz "$out/sources/"
