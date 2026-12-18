#!/usr/bin/env bash
set -euo pipefail
root=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/../.." && pwd)
spec="$root/packaging/el9/waydisplay.spec"
topdir=$(realpath -m "${WAYDISPLAY_RPM_TOPDIR:-$root/out/el9}")
mkdir -p "$topdir"/{BUILD,BUILDROOT,RPMS,SOURCES,SPECS,SRPMS}
feature_args=()
case ${WAYDISPLAY_ENABLE_SECURITY:-ON} in
    ON) ;;
    OFF) feature_args+=(--without security) ;;
    *) echo "WAYDISPLAY_ENABLE_SECURITY must be ON or OFF" >&2; exit 2 ;;
esac
case ${WAYDISPLAY_ENABLE_AV1_ENCODER:-OFF} in
    ON) feature_args+=(--with av1_encoder) ;;
    OFF) ;;
    *) echo "WAYDISPLAY_ENABLE_AV1_ENCODER must be ON or OFF" >&2; exit 2 ;;
esac
expanded=$(rpmspec -P "${feature_args[@]}" "$spec")
version=$(awk '$1 == "Version:" {print $2; exit}' <<< "$expanded")
url=$(awk '$1 == "Source1:" {print $2; exit}' <<< "$expanded")
sdl_sha256=$(awk '$1 == "%global" && $2 == "sdl_sha256" {print $3; exit}' "$spec")
[[ -n $version && $url == https://* && $sdl_sha256 =~ ^[a-f0-9]{64}$ ]]
tar -C "$root" --transform "s,^,waydisplay-$version/," -czf \
    "$topdir/SOURCES/waydisplay-$version.tar.gz" \
    CMakeLists.txt cmake src include tests tools docs LICENSE README.md BUILDING.md SECURITY.md packaging/el9 packaging/rhel packaging/rocky
archive="$topdir/SOURCES/${url##*/}"
if [[ ! -s $archive ]]; then
    curl --fail --location --retry 3 --output "$archive.part" "$url"
    mv -- "$archive.part" "$archive"
fi
# Verify cached downloads as well as fresh ones, before collecting RPM inputs.
printf '%s  %s\n' "$sdl_sha256" "$archive" | sha256sum -c -
# Snapshot the already-installed repository binaries, not an FFmpeg build.
# Record and export their exact corresponding source RPMs for redistribution.
staging=$(mktemp -d)
trap 'rm -rf -- "$staging"' EXIT
PYTHONDONTWRITEBYTECODE=1 python3 "$root/packaging/el9/test-collect-ffmpeg-runtime.py"
python3 "$root/packaging/el9/collect-ffmpeg-runtime.py" "$staging/ffmpeg-runtime"
bundle="$staging/ffmpeg-runtime"
mkdir -p "$topdir/VENDOR-SRPMS"
# Preserve RPM epochs separately from the existing license/notice manifest.
while IFS=$'\t' read -r package source license; do
    rpm -q --qf '%{NAME}-%{EPOCHNUM}:%{VERSION}-%{RELEASE}.%{ARCH}\n' "$package"
done < "$bundle/packages.tsv" > "$bundle/package-epochs.tsv"
mapfile -t packages < "$bundle/package-epochs.tsv"
(cd "$bundle" && find lib -type f -print0 | LC_ALL=C sort -z | xargs -0 sha256sum > libraries.sha256)
dnf -y download --source --disablerepo='epel-cisco-openh264*' --destdir "$topdir/VENDOR-SRPMS" "${packages[@]}"
while IFS=$'\t' read -r package source license; do
    [[ -s "$topdir/VENDOR-SRPMS/$source" ]] || { echo "Missing corresponding source: $source" >&2; exit 1; }
done < "$bundle/packages.tsv"
tar -C "$staging" -czf "$topdir/SOURCES/ffmpeg-runtime.tar.gz" ffmpeg-runtime
# Keep the dependency filter and license expression in the generated SRPM spec
# so rebuilds use the same binary snapshot and do not advertise private SONAMEs.
python3 - "$spec" "$bundle" "$topdir/SPECS/waydisplay.spec" <<'PYTHON'
import pathlib, sys
spec, bundle, output = map(pathlib.Path, sys.argv[1:])
output.write_text(spec.read_text()
    .replace('@BUNDLE_REQUIRES@', (bundle / 'requires.regex').read_text().strip())
    .replace('@BUNDLE_LICENSES@', (bundle / 'license-expression').read_text().strip()))
PYTHON
bash "$root/packaging/el9/fetch-compositor.sh" "$topdir/SOURCES/compositor-sources.tar.gz"
rpmbuild -ba "${feature_args[@]}" --define "_topdir $topdir" "$topdir/SPECS/waydisplay.spec"
# Record actual input versions (including epochs) and artifact digests. These
# identify a build; mutable repository contents are not a reproducible lock.
rpm -qa --qf '%{NAME}\t%{EPOCHNUM}\t%{VERSION}\t%{RELEASE}\t%{ARCH}\n' | LC_ALL=C sort > "$topdir/BUILD-INPUTS.tsv"
(cd "$topdir" && find RPMS SRPMS VENDOR-SRPMS -type f -name '*.rpm' -print0 | LC_ALL=C sort -z | xargs -0 sha256sum > SHA256SUMS)
find "$topdir/RPMS" "$topdir/SRPMS" -type f -name '*.rpm' -print
