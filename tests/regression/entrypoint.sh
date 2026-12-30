#!/usr/bin/env bash
set -euo pipefail
cd /work
if [[ ${1:-} == --linux-matrix && ${WAYDISPLAY_NETEM:-0} == 1 && $EUID == 0 ]]; then
    [[ -f /.dockerenv && $(ls -1 /sys/class/net) == lo ]] || { echo "Expected Docker --network none" >&2; exit 2; }
    # Both directions traverse lo. Small jitter plus explicit reordering preserves a typical 300 ms RTT.
    tc qdisc add dev lo root handle 717: netem limit 16384 delay 150ms 2ms loss 1% reorder 2% 25%
    trap 'tc qdisc del dev lo root handle 717:' EXIT
    runuser -u builder -- bash "$0" "$@"
    exit
fi
export XDG_RUNTIME_DIR
XDG_RUNTIME_DIR=$(mktemp -d)
export LIBGL_ALWAYS_SOFTWARE=1 LP_NUM_THREADS=2
if [[ ${1:-} == --linux-matrix ]]; then
    shift
    exec xvfb-run -a -s '-screen 0 2240x1350x24 -nolisten tcp' python3 tests/regression/linux_matrix.py "$@"
fi
exec xvfb-run -a -s '-screen 0 1600x1000x24 -nolisten tcp' python3 tests/regression/run.py "$@"
