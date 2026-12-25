#!/usr/bin/env bash
set -euo pipefail
# dpkg-deb rejects world-writable control directories.
umask 022
src=/export/waydisplay
pkg=/tmp/waydisplay-deb
rm -rf "$pkg"
mkdir -p "$pkg/DEBIAN" "$pkg/opt/waydisplay" "$pkg/usr/bin" /export
cp -a "$src/share" "$pkg/usr/"
test -s "$pkg/usr/share/icons/hicolor/scalable/apps/waydisplay-client.svg"
test -s "$pkg/usr/share/applications/waydisplay-client.desktop"
cp -a "$src/bin" "$src/lib" "$src/reports" "$pkg/opt/waydisplay/"
if [[ -d "$src/licenses" ]]; then
 cp -a "$src/licenses" "$pkg/opt/waydisplay/"
fi
for binary in "$src/bin/"*; do
 app=$(basename "$binary")
 cat > "$pkg/usr/bin/$app" <<WRAPPER
#!/bin/sh
exec /opt/waydisplay/bin/$app "\$@"
WRAPPER
 chmod 755 "$pkg/usr/bin/$app"
done
# Derive Ubuntu runtime package dependencies from ELF NEEDED entries.
# Private source-built libraries are resolved through -l and must not be
# mistaken for distro packages; their own Ubuntu dependencies are scanned too.
mapfile -t elfs < <(find "$pkg/opt/waydisplay/bin" "$pkg/opt/waydisplay/lib" -type f)
args=()
for f in "${elfs[@]}"; do args+=("-e$f"); done
mkdir -p /tmp/waydisplay-shlibdeps
cd /tmp/waydisplay-shlibdeps
# dpkg-shlibdeps expects a debian/control in its working tree.
mkdir -p debian
cat > debian/control <<'CONTROL'
Source: waydisplay
Section: x11
Priority: optional
Maintainer: WayDisplay local build <noreply@localhost>
Standards-Version: 4.7.0

Package: waydisplay
Architecture: any
Description: WayDisplay server and client
 WayDisplay with source-built dependencies in a private directory.
CONTROL
dpkg-shlibdeps --ignore-missing-info -O -l"$pkg/opt/waydisplay/lib" "${args[@]}" > /tmp/waydisplay-substvars
# Source-built private libraries intentionally have no Debian shlibs metadata.
# --ignore-missing-info skips only their package mapping; each private ELF is
# still scanned above to collect dependencies on Ubuntu-provided libraries.
runtime_deps=$(sed -n 's/^shlibs:Depends=//p' /tmp/waydisplay-substvars)
[[ -n "$runtime_deps" ]] || { echo 'No runtime dependencies discovered' >&2; exit 1; }
version="${WAYDISPLAY_PACKAGE_VERSION:-$(</src/waydisplay/VERSION)}"
cat > "$pkg/DEBIAN/control" <<CONTROL
Package: waydisplay
Version: $version
Section: x11
Priority: optional
Architecture: $(dpkg --print-architecture)
Maintainer: WayDisplay local build <noreply@localhost>
Depends: dbus-daemon, fonts-dejavu-core, $runtime_deps
Description: WayDisplay server and client, Ubuntu-native runtime dependencies
 Private source-built libraries are installed under /opt/waydisplay/lib.
 Ubuntu-provided libraries are supplied through normal apt dependencies.
CONTROL
cp /tmp/waydisplay-substvars "$pkg/opt/waydisplay/reports/shlibdeps.txt"
chmod -R a+rX "$pkg"
dpkg-deb --build --root-owner-group "$pkg" "/export/waydisplay_${version}_$(dpkg --print-architecture).deb"
dpkg-deb --contents "/export/waydisplay_${version}_$(dpkg --print-architecture).deb" > /export/deb-contents.txt
if grep -E ' \./(usr/lib|lib|lib64)/' /export/deb-contents.txt; then echo 'System library path detected' >&2; exit 1; fi
