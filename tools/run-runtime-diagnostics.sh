#!/usr/bin/env bash
# Run on a graphical Linux desktop, with the loopback ports free.
set -euo pipefail
if [[ $# != 3 ]]; then
    echo "Usage: $0 NORMAL_BUILD SANITIZER_BUILD RESULTS_DIRECTORY" >&2
    exit 2
fi
normal=$(realpath "$1")
sanitized=$(realpath "$2")
out=$(realpath "$3")
runner=$(dirname "$(realpath "$0")")/performance/live_runner.py
mkdir -p "$out"
printf 'Runtime diagnostic logs: %s\n' "$out"
status=0
udp=()
if [[ -n ${WAYDISPLAY_DIAGNOSTIC_UDP_PORT:-} ]]; then
    udp=(--udp-port "$WAYDISPLAY_DIAGNOSTIC_UDP_PORT")
fi
renderer=()
if [[ -n ${WAYDISPLAY_DIAGNOSTIC_RENDERER:-} ]]; then
    renderer=(--compositor-renderer "$WAYDISPLAY_DIAGNOSTIC_RENDERER")
fi
for diagnostic in memcheck sanitizers; do
    build=$normal
    [[ $diagnostic != sanitizers ]] || build=$sanitized
    for scenario in tiles h264 h265 av1; do
        video=(--video-mode off)
        if [[ $scenario != tiles ]]; then
            video=(--video-mode force --video-codec "$scenario" --require-video --software-video)
        fi
        for profile in ${WAYDISPLAY_DIAGNOSTIC_PROFILES:-plaintext}; do
            case $profile in plaintext|lite|full) ;; *) echo "Invalid profile: $profile" >&2; exit 2;; esac
            extra=()
            if [[ $profile != plaintext ]]; then
                extra+=(--provision-security)
            fi
            if [[ ${WAYDISPLAY_DIAGNOSTIC_INTERACTIVE:-0} == 1 ]]; then
                extra+=(--interactive --reconnect --audio)
            fi
            python3 "$runner" "${extra[@]}" "--$profile" "$build" --diagnostics "$diagnostic" \
                --workload "$normal/waydisplay_perf_live_workload" \
                --out "$out/$diagnostic-$scenario-$profile" \
                --repeats 1 --display-size 640x480 --session-fps 15 --warmup 2 --duration 15 \
                --startup-timeout 180 --shutdown-timeout 90 \
                --tcp-port "${WAYDISPLAY_DIAGNOSTIC_TCP_PORT:-5000}" \
                "${udp[@]}" \
                "${renderer[@]}" "${video[@]}" || status=1
        done
    done
done
exit "$status"
