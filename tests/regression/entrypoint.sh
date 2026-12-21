#!/usr/bin/env bash
set -euo pipefail
cd /work
export XDG_RUNTIME_DIR
XDG_RUNTIME_DIR=$(mktemp -d)
export LIBGL_ALWAYS_SOFTWARE=1 LP_NUM_THREADS=2
exec xvfb-run -a -s '-screen 0 1600x1000x24 -nolisten tcp' python3 tests/regression/run.py "$@"
