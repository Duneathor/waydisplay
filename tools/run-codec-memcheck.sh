#!/usr/bin/env bash
# Run every software codec in a fresh process; preserve all diagnostics.
set -eu
build_dir=${1:?usage: run-codec-memcheck.sh BUILD_DIR}
status=0
for fixture in video_encoder video_codec_roundtrip; do
    binary="$build_dir/waydisplay_test_$fixture"
    ldd "$binary" >&2
    for codec in h264 hevc av1; do
        printf '\n=== Memcheck: %s %s ===\n' "$fixture" "$codec" >&2
        rc=0
        valgrind --tool=memcheck --track-origins=yes --num-callers=30 \
            --vex-guest-max-insns=16 --vex-iropt-level=0 \
            --error-exitcode=99 "$binary" "$codec" || rc=$?
        if [[ $rc != 0 && $rc != 77 ]]; then
            status=1
        fi
    done
done
exit "$status"
