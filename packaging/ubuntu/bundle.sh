#!/usr/bin/env bash
set -euo pipefail
root=/export/waydisplay
mkdir -p "$root/bin" "$root/lib" "$root/reports"
icons=/src/waydisplay/src/client/icons
install -Dm644 "$icons/waydisplay.svg" "$root/share/icons/hicolor/scalable/apps/waydisplay-client.svg"
install -Dm644 "$icons/waydisplay-client.desktop" "$root/share/applications/waydisplay-client.desktop"
apps=(waydisplay-server waydisplay-client)
if [[ ${WAYDISPLAY_ENABLE_SECURITY:-OFF} == ON ]]; then
 apps+=(waydisplay-security)
fi
for app in "${apps[@]}"; do
 mapfile -t binaries < <(find /src/waydisplay/build -type f -name "$app" -executable)
 [[ ${#binaries[@]} == 1 ]] || { echo "Expected exactly one $app executable" >&2; exit 1; }
 cp -L "${binaries[0]}" "$root/bin/$app"
 if [[ ${WAYDISPLAY_ENABLE_SECURITY:-OFF} == ON && -n ${WAYDISPLAY_PRIVATE_OPENSSL:-} ]]; then
  if readelf -d "$root/bin/$app" | grep -E '\(NEEDED\).*lib(ssl|crypto)\.so'; then
   echo "Unexpected direct shared OpenSSL dependency: $app" >&2; exit 1
  fi
 fi
done
if [[ ${WAYDISPLAY_ENABLE_SECURITY:-OFF} == ON && -n ${WAYDISPLAY_PRIVATE_OPENSSL:-} ]]; then
 mkdir -p "$root/licenses"
 cp "$WAYDISPLAY_PRIVATE_OPENSSL/LICENSE.txt" "$root/licenses/OpenSSL.txt"
fi
# ONLY copy ELF libraries installed by the source-build stage, not Ubuntu libraries.
if [[ -d /opt/waydisplay-deps ]]; then
 while IFS= read -r -d '' f; do
  if file -Lb "$f" | grep -q 'ELF .*shared object'; then
   soname=$(readelf -d "$f" | sed -nE 's/.*\(SONAME\).*\[(.*)\].*/\1/p' | head -1)
   [[ -n "$soname" ]] || { echo "Missing SONAME: $f" >&2; exit 1; }
   if [[ -e "$root/lib/$soname" ]]; then
     cmp -s "$f" "$root/lib/$soname" || { echo "SONAME collision: $soname" >&2; exit 1; }
   else
     cp -L "$f" "$root/lib/$soname"
   fi
  fi
 done < <(find /opt/waydisplay-deps -type f -print0)
fi
for f in "$root/bin/"*; do patchelf --set-rpath '$ORIGIN/../lib' "$f"; done
for f in "$root/lib/"*; do [[ -f "$f" ]] && patchelf --set-rpath '$ORIGIN' "$f"; done
# Resolve in the build container, and fail on missing dependencies.
for f in "$root/bin/"* "$root/lib/"*; do
 [[ -f "$f" ]] || continue
 LD_LIBRARY_PATH="$root/lib" ldd "$f"
done > "$root/reports/ldd-build.txt"
if grep -q 'not found' "$root/reports/ldd-build.txt"; then cat "$root/reports/ldd-build.txt" >&2; exit 1; fi
find "$root" -type f -print | sort > "$root/reports/manifest.txt"
