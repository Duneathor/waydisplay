#!/usr/bin/env bash
set -euo pipefail
root=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/../.." && pwd)
export WAYDISPLAY_RPM_TOPDIR="${WAYDISPLAY_RPM_TOPDIR:-$root/out/rocky9}"
exec bash "$root/packaging/el9/build-rpm.sh" "$@"
