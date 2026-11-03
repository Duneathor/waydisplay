#!/usr/bin/env bash
set -euo pipefail
root=/export/waydisplay
mkdir -p "$root/bin" "$root/lib" "$root/reports"
mapfile -t binaries < <(find /src/waydisplay/build -type f \( -name waydisplay-server -o -name waydisplay-client \) -executable)
[[ ${#binaries[@]} == 2 ]] || { echo 'Expected exactly two executables' >&2; exit 1; }
for f in "${binaries[@]}"; do cp -L "$f" "$root/bin/$(basename "$f")"; done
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
