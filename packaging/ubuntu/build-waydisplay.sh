#!/usr/bin/env bash
set -euo pipefail
ref=${1:-main}
# Build the repository checkout supplied as Docker context. No remote checkout
# occurs here; the image corresponds to the local commit and working tree.
cd /src/waydisplay
[[ -f CMakeLists.txt ]] || { echo 'Missing WayDisplay source in Docker context' >&2; exit 1; }
if [[ -d .git ]]; then
  git submodule update --init --recursive
  echo "Building checkout: $(git rev-parse --short HEAD)"
fi
openssl_args=()
if [[ ${WAYDISPLAY_ENABLE_SECURITY:-OFF} == ON && -n ${WAYDISPLAY_PRIVATE_OPENSSL:-} ]]; then
  prefix=$WAYDISPLAY_PRIVATE_OPENSSL
  export PKG_CONFIG_PATH="$prefix/lib/pkgconfig:${PKG_CONFIG_PATH:-}"
  openssl_args=(-DOPENSSL_ROOT_DIR="$prefix" -DOPENSSL_USE_STATIC_LIBS=TRUE
                -DOPENSSL_INCLUDE_DIR="$prefix/include"
                -DOPENSSL_SSL_LIBRARY="$prefix/lib/libssl.a"
                -DOPENSSL_CRYPTO_LIBRARY="$prefix/lib/libcrypto.a"
                "-DCMAKE_EXE_LINKER_FLAGS=-Wl,--exclude-libs,libssl.a:libcrypto.a")
fi
bash /usr/local/bin/verify-waydisplay-deps
cmake -S /src/waydisplay -B /src/waydisplay/build -G Ninja \
 "${openssl_args[@]}" \
 -DCMAKE_BUILD_TYPE=Release -DCMAKE_INSTALL_PREFIX=/opt/waydisplay \
 -DWAYDISPLAY_BUILD_CLIENT_SDL=ON -DWAYDISPLAY_BUILD_WLROOTS_SERVER=ON \
 -DWAYDISPLAY_ENABLE_SECURITY="${WAYDISPLAY_ENABLE_SECURITY:-OFF}" \
 -DWAYDISPLAY_REQUIRE_RUNTIME_TARGETS=ON -DWAYDISPLAY_ENABLE_XWAYLAND=ON \
 -DWAYDISPLAY_ENABLE_AUDIO=ON \
 -DWAYDISPLAY_ENABLE_H264_SERVER_ENCODER=ON -DWAYDISPLAY_ENABLE_H264_CLIENT_DECODER=ON \
 -DWAYDISPLAY_ENABLE_H265_SERVER_ENCODER=ON -DWAYDISPLAY_ENABLE_H265_CLIENT_DECODER=ON \
 -DWAYDISPLAY_ENABLE_AV1_SERVER_ENCODER=OFF -DWAYDISPLAY_ENABLE_AV1_CLIENT_DECODER=OFF \
 -DWAYDISPLAY_ENABLE_VAAPI_CLIENT_DECODER=ON
cmake --build /src/waydisplay/build --parallel "$(nproc)"
