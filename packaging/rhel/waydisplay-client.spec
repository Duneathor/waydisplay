%bcond_without security
%global sdl_version 3.4.2
# Upstream release asset SHA-256: https://github.com/libsdl-org/SDL/releases/expanded_assets/release-3.4.2
%global sdl_sha256 ef39a2e3f9a8a78296c40da701967dd1b0d0d6e267e483863ce70f8a03b4050c
%global opt_prefix /opt/waydisplay
%global private_libdir %{opt_prefix}/lib64
%global _build_id_links none
%global __provides_exclude_from ^%{private_libdir}/.*$
%global __requires_exclude ^(libSDL3[.]so[.].*|@BUNDLE_REQUIRES@)$

Name:           waydisplay-client
Version:        0.1.0
Release:        9%{?dist}
Summary:        Low-latency remote Wayland display client
License:        AGPL-3.0-only AND Zlib AND @BUNDLE_LICENSES@
URL:            https://github.com/Duneathor/waydisplay
Source0:        waydisplay-%{version}.tar.gz
Source1:        https://github.com/libsdl-org/SDL/releases/download/release-%{sdl_version}/SDL3-%{sdl_version}.tar.gz
Source2:        ffmpeg-runtime.tar.gz
ExclusiveArch:  x86_64

BuildRequires:  gcc, gcc-c++, cmake >= 3.20, make, pkgconf-pkg-config
BuildRequires:  binutils, patchelf, tar, gzip
BuildRequires:  liburing-devel, libzstd-devel, opus-devel
%if %{with security}
BuildRequires:  openssl-devel >= 3.5
Requires:       openssl-libs >= 3.5
%endif
# Select RPM Fusion explicitly: EPEL ffmpeg-free may omit H.264/HEVC.
BuildRequires:  ffmpeg-devel >= 7.1, ffmpeg-devel < 8
# FFmpeg links against the OpenH264 ABI, but uses native H.264 decoding here.
BuildRequires:  noopenh264
BuildRequires:  pkgconfig(libavcodec) >= 61, pkgconfig(libavutil) >= 59, pkgconfig(libswscale) >= 8
BuildRequires:  alsa-lib-devel, pulseaudio-libs-devel
BuildRequires:  libX11-devel, libXext-devel, libXcursor-devel, libXi-devel
BuildRequires:  libXrandr-devel, libXfixes-devel, libXScrnSaver-devel, libXinerama-devel
BuildRequires:  libXtst-devel
BuildRequires:  libxkbcommon-devel, libglvnd-devel
BuildRequires:  vulkan-headers, vulkan-loader-devel
BuildRequires:  systemd-devel, dbus-devel
# SDL can load these at runtime; ELF dependency generation cannot detect dlopen.
Requires:       libX11, libXext, libXcursor, libXi, libXfixes, libXrandr
Requires:       libXrender, libXScrnSaver, libXtst, alsa-lib, pulseaudio-libs
Requires:       vulkan-loader
Requires:       (xorg-x11-server-Xwayland if gnome-shell)
Requires(post): systemd
Recommends:     mesa-vulkan-drivers
Provides:       bundled(SDL3) = %{sdl_version}

%description
WayDisplay SDL3 client with tile streaming and Opus audio. SDL3 is bundled
privately under /opt/waydisplay, along with FFmpeg runtime libraries copied
from EL9 RPMs. Software video decoding is enabled; available
codecs are negotiated at runtime. Optional security uses system OpenSSL
when enabled at build time; plaintext remains the default at runtime. The
compositor, encoders and VAAPI client hardware decoding are not built.

%prep
echo "%{sdl_sha256}  %{SOURCE1}" | sha256sum -c -
%setup -q -n waydisplay-%{version} -a 1 -a 2
(cd ffmpeg-runtime && sha256sum -c libraries.sha256)

%build
export CC=gcc CXX=g++
export CFLAGS="%{optflags}" CXXFLAGS="%{optflags}"
export LDFLAGS="%{?build_ldflags} -Wl,--disable-new-dtags"
deps="$PWD/.client-deps"
cmake -S SDL3-%{sdl_version} -B sdl-build \
    -DCMAKE_BUILD_TYPE=Release -DCMAKE_INSTALL_PREFIX="$deps" \
    -DCMAKE_INSTALL_LIBDIR=lib \
    -DSDL_SHARED=ON -DSDL_STATIC=OFF -DSDL_TEST_LIBRARY=OFF -DSDL_TESTS=OFF \
    -DSDL_X11=ON -DSDL_WAYLAND=OFF -DSDL_VULKAN=ON -DSDL_RENDER_VULKAN=ON \
    -DSDL_X11_SHARED=OFF -DSDL_ALSA_SHARED=OFF -DSDL_PULSEAUDIO_SHARED=OFF \
    -DSDL_PIPEWIRE=OFF
cmake --build sdl-build --parallel %{_smp_build_ncpus}
cmake --install sdl-build
export PKG_CONFIG_PATH="$deps/lib/pkgconfig${PKG_CONFIG_PATH:+:$PKG_CONFIG_PATH}"
export LD_LIBRARY_PATH="$deps/lib${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
for module in sdl3 opus liburing libzstd libavcodec libavutil libswscale; do
    pkg-config --exists "$module" || { echo "Missing $module" >&2; exit 1; }
done
%if %{with security}
pkg-config --atleast-version=3.5 openssl
security=ON
%else
security=OFF
%endif
cmake -S . -B client-build \
    -DWAYDISPLAY_ENABLE_SECURITY="$security" \
    -DCMAKE_BUILD_TYPE=Release -DCMAKE_INSTALL_PREFIX=%{opt_prefix} \
    -DCMAKE_INSTALL_LIBDIR=%{_lib} -DCMAKE_INSTALL_RPATH='$ORIGIN/../lib64' \
    -DWAYDISPLAY_BUILD_CLIENT_SDL=ON -DWAYDISPLAY_BUILD_WLROOTS_SERVER=OFF \
    -DWAYDISPLAY_BUILD_TESTS=ON -DWAYDISPLAY_RUN_TESTS_ON_BUILD=OFF \
    -DWAYDISPLAY_REQUIRE_CODEC_TESTS=ON \
    -DWAYDISPLAY_ENABLE_XWAYLAND=OFF -DWAYDISPLAY_ENABLE_AUDIO=ON \
    -DWAYDISPLAY_ENABLE_H264_SERVER_ENCODER=OFF \
    -DWAYDISPLAY_ENABLE_H265_SERVER_ENCODER=OFF \
    -DWAYDISPLAY_ENABLE_AV1_SERVER_ENCODER=OFF \
    -DWAYDISPLAY_ENABLE_H264_CLIENT_DECODER=ON \
    -DWAYDISPLAY_ENABLE_H265_CLIENT_DECODER=ON \
    -DWAYDISPLAY_ENABLE_AV1_CLIENT_DECODER=ON \
    -DWAYDISPLAY_ENABLE_VAAPI_CLIENT_DECODER=OFF
cmake --build client-build --target waydisplay_client_sdl waydisplay_test_video_decoder waydisplay_test_sdl_direct_tile_upload_runtime --parallel %{_smp_build_ncpus}
%if %{with security}
cmake --build client-build --target waydisplay_security_tool waydisplay_test_security_backend waydisplay_test_security_auth waydisplay_test_security_tls waydisplay_test_security_binding waydisplay_test_security_udp --parallel %{_smp_build_ncpus}
%endif

%install
DESTDIR="%{buildroot}" cmake --install client-build --component Runtime
# EL9 toolchain specs can produce DT_RUNPATH despite --disable-new-dtags.
# Normalize the installed executable before RPM debug/strip processing:
# DT_RPATH is needed for the bundled FFmpeg libraries' indirect dependencies.
patchelf --force-rpath --set-rpath '$ORIGIN/../lib64' \
    "%{buildroot}%{opt_prefix}/bin/waydisplay-client"
install -d "%{buildroot}%{private_libdir}"
cp -a .client-deps/lib/libSDL3.so.* "%{buildroot}%{private_libdir}/"
cp -a ffmpeg-runtime/lib/. "%{buildroot}%{private_libdir}/"
install -d "%{buildroot}%{_bindir}"
ln -s %{opt_prefix}/bin/waydisplay-client "%{buildroot}%{_bindir}/waydisplay-client"
%if %{with security}
ln -s %{opt_prefix}/bin/waydisplay-security "%{buildroot}%{_bindir}/waydisplay-security"
%endif
cp SDL3-%{sdl_version}/LICENSE.txt SDL3-LICENSE.txt
install -D -m 0644 packaging/rhel/waydisplay-io-uring.conf \
    "%{buildroot}%{_prefix}/lib/sysctl.d/60-waydisplay-io-uring.conf"

%check
private="%{buildroot}%{private_libdir}"
unset LD_LIBRARY_PATH
client="%{buildroot}%{opt_prefix}/bin/waydisplay-client"
test -x "$client"
test ! -e "%{buildroot}%{opt_prefix}/bin/waydisplay-server"
test "$(readlink "%{buildroot}%{_bindir}/waydisplay-client")" = %{opt_prefix}/bin/waydisplay-client
readelf -d "$client" > client-dynamic.txt
cat client-dynamic.txt
grep '(RPATH)' client-dynamic.txt | grep -F '[$ORIGIN/../lib64]'
if grep -F '(RUNPATH)' client-dynamic.txt; then
    echo 'Unexpected DT_RUNPATH in installed client' >&2
    exit 1
fi
# Verify the installed client's own RPATH without LD_LIBRARY_PATH masking it.
ldd "$client" > client-ldd.txt
cat client-ldd.txt
check_private_resolution() {
    if grep -F 'not found' "$1"; then exit 1; fi
    while read -r soname arrow path rest; do
        if [ "$arrow" = '=>' ] && [ -e "$private/$soname" ]; then
            test "$(realpath "$path")" = "$(realpath "$private/$soname")" || exit 1
        fi
    done < "$1"
}
check_private_resolution client-ldd.txt
for lib in libavcodec libavutil libswscale libSDL3; do
    grep -F "$lib.so." client-ldd.txt
done
# Verify each private DSO's full dependency closure, including indirect codecs.
for lib in ffmpeg-runtime/lib/*; do
    test -L "$lib" && continue
    LD_LIBRARY_PATH="$private" ldd "$private/$(basename "$lib")" > runtime-ldd.txt
    check_private_resolution runtime-ldd.txt
done
# Run the real software decoder fixture test, not just a library presence
# check. Both H.264 and HEVC must be present and pass their fixtures.
LD_LIBRARY_PATH="$private" client-build/waydisplay_test_video_decoder --require-h264-hevc
# Verify that the production tile texture ignores the XRGB padding byte.
LD_LIBRARY_PATH="$private" client-build/waydisplay_test_sdl_direct_tile_upload_runtime
grep -Fx 'kernel.io_uring_disabled = 0' "%{buildroot}%{_prefix}/lib/sysctl.d/60-waydisplay-io-uring.conf"
"$client" --help
%if %{with security}
"%{buildroot}%{opt_prefix}/bin/waydisplay-security" --help
ctest --test-dir client-build --output-on-failure -R '^waydisplay[.]security_(backend|auth|tls|binding|udp|provisioning)$'
%else
test ! -e "%{buildroot}%{opt_prefix}/bin/waydisplay-security"
%endif
# Export fixtures before rpmbuild cleans the build tree. They are not shipped
# in the runtime RPM, and the clean-runtime stage receives no builder DSOs.
if [ -n "${WAYDISPLAY_RUNTIME_TEST_DIR:-}" ]; then
    install -d "$WAYDISPLAY_RUNTIME_TEST_DIR"
    install -m 0755 client-build/waydisplay_test_video_decoder \
        client-build/waydisplay_test_sdl_direct_tile_upload_runtime "$WAYDISPLAY_RUNTIME_TEST_DIR/"
%if %{with security}
    install -m 0755 client-build/waydisplay_test_security_backend "$WAYDISPLAY_RUNTIME_TEST_DIR/"
%endif
    cp -a tests/fixtures "$WAYDISPLAY_RUNTIME_TEST_DIR/"
    for fixture in "$WAYDISPLAY_RUNTIME_TEST_DIR"/waydisplay_test_*; do
        patchelf --force-rpath --set-rpath '%{private_libdir}' "$fixture"
    done
fi

%post
# Apply only the packaged setting, honoring the normal sysctl.d precedence.
# Chroots/containers may expose a read-only /proc/sys; do not fail the install.
if [ -e /proc/sys/kernel/io_uring_disabled ]; then
    /usr/lib/systemd/systemd-sysctl --prefix=/kernel/io_uring_disabled || \
        echo 'WayDisplay: unable to apply io_uring policy; check host sysctl configuration.' >&2
fi

%files
%license LICENSE SDL3-LICENSE.txt ffmpeg-runtime/licenses/
%doc README.md BUILDING.md SECURITY.md docs/deployment.md packaging/rhel/README.md ffmpeg-runtime/packages.tsv ffmpeg-runtime/notices.tsv
%doc ffmpeg-runtime/package-epochs.tsv ffmpeg-runtime/libraries.sha256
%if %{with security}
%doc docs/security/runtime-configuration.md
%endif
%{_bindir}/waydisplay-client
%if %{with security}
%{_bindir}/waydisplay-security
%{opt_prefix}/bin/waydisplay-security
%endif
%dir %{opt_prefix}
%dir %{opt_prefix}/bin
%{opt_prefix}/bin/waydisplay-client
%dir %{private_libdir}
%{private_libdir}/*
%{_prefix}/lib/sysctl.d/60-waydisplay-io-uring.conf
