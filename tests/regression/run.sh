#!/usr/bin/env bash
# From any directory, build and run a fresh, isolated regression container.
set -euo pipefail
cd "$(dirname "$0")/../.."
out=${RESULTS_DIR:-out/regression/$(date -u +%Y%m%dT%H%M%SZ)}
image=${IMAGE:-waydisplay-regression:local}
revision=${GITHUB_SHA:-$(git rev-parse --verify HEAD 2>/dev/null || echo local)}
source tests/regression/gpu.sh
docker_args=()
requested_codecs=()
nvcodecs=()
nvuuid=
mode=auto
suite_args=()
uring=0
matrix=0
wan=0
node=
nvnode=
while (($#)); do
    case "$1" in
        --cpu-only|--no-gpu) mode=cpu ;;
        --nvenc-codec)
            [[ ${2:-} =~ ^(h264|h265|av1)$ ]] || { echo "Expected --nvenc-codec h264, h265 or av1" >&2; exit 2; }
            requested_codecs+=("$2")
            shift ;;
        --io-uring) uring=1 ;;
        --linux-matrix) matrix=1 ;;
        --wan) matrix=1; wan=1 ;;
        --nvenc)
            nvnode=${2:-}
            if ! valid_render_node "$nvnode"; then
                echo "Use --nvenc /dev/dri/renderD<number> with a local NVIDIA DRM render device" >&2
                exit 2
            fi
            shift ;;
        --vaapi)
            node=${2:-}
            if ! valid_render_node "$node"; then
                echo "Use --vaapi /dev/dri/renderD<number> with a local DRM render device" >&2
                exit 2
            fi
            shift ;;
        *) suite_args+=("$1") ;;
    esac
    shift
done
if [[ $mode == cpu && ( -n $node || -n $nvnode || ${#requested_codecs[@]} -gt 0 ) ]]; then
    echo "--cpu-only cannot be combined with hardware requests" >&2
    exit 2
fi
if [[ -n $node || -n $nvnode ]]; then
    mode=manual
    nvcodecs=("${requested_codecs[@]}")
fi
mkdir -p "$(dirname "$out")"
mkdir "$out"
echo "Results in $out"
if ((uring)); then
    python3 tests/regression/seccomp_profile.py "$out/seccomp.json"
    docker_args+=(--security-opt "seccomp=$out/seccomp.json")
    suite_args+=(--require-io-uring)
fi
if ((matrix)); then
    docker build --build-arg "JOBS=${JOBS:-4}" -t "$image" -f tests/regression/Dockerfile . 2>&1 | tee "$out/build.log"
    for env_name in WAYDISPLAY_UDP_RX WAYDISPLAY_UDP_GRO WAYDISPLAY_UDP_GSO WAYDISPLAY_CPU_PLACEMENT WAYDISPLAY_MEMORY; do
        docker_args+=(-e "$env_name")
    done
    if ((wan)); then
        # Only the network setup runs as root in a fresh, disconnected namespace.
        docker_args+=(--user 0 --cap-add NET_ADMIN -e WAYDISPLAY_NETEM=1)
        suite_args+=(--wan)
    fi
    id=$(docker create --init --network none --shm-size=512m -e "REVISION=$revision" \
        "${docker_args[@]}" "$image" --linux-matrix "${suite_args[@]}")
    trap 'docker rm -f "$id" >/dev/null' EXIT
    status=0
    docker start -a "$id" 2>&1 | tee "$out/run.log" || status=$?
    docker cp "$id:/results/." "$out/"
    test -s "$out/report.json"
    if ((status == 0)); then status=$(docker wait "$id"); fi
    exit "$status"
fi
docker_args+=(-e WAYDISPLAY_DMABUF -e WAYDISPLAY_VIDEO_SEND_ZC)
win=$(mktemp -d)
trap 'rm -rf "$win"' EXIT
docker buildx build -f packaging/windows/Dockerfile.mingw --target artifacts \
    --output "type=local,dest=$win" . 2>&1 | tee "$out/windows-build.log"
chmod 755 "$win"
docker build --build-arg "JOBS=${JOBS:-4}" -t "$image" -f tests/regression/Dockerfile . 2>&1 | tee "$out/build.log"
if [[ $mode == auto ]]; then
    discover_gpus /dev/dri/renderD*
fi
if ((${#requested_codecs[@]})) && [[ -z $nvnode ]]; then
    echo "No NVIDIA device available for the requested codecs" >&2
    exit 2
fi
suite_args+=(--gpu-mode "$mode")
if [[ -n $node ]]; then
    add_device docker_args "$node"
    suite_args+=(--render-node "$node")
    gpu_note "VAAPI selected $node"
fi
if [[ -n $nvnode ]]; then
    if [[ -z $nvuuid ]]; then
        nvuuid=$(nvidia_uuid "$nvnode") || { echo "Cannot identify NVIDIA GPU for $nvnode" >&2; exit 2; }
    fi
    add_nvidia docker_args "$nvuuid"
    if [[ $nvnode != "$node" ]]; then
        add_device docker_args "$nvnode"
    fi
    suite_args+=(--nvenc-node "$nvnode")
    for codec in "${nvcodecs[@]}"; do
        suite_args+=(--nvenc-codec "$codec")
    done
    gpu_note "NVENC selected $nvnode"
fi
id=$(docker create --init --network none --shm-size=256m -e "REVISION=$revision" \
    "${docker_args[@]}" "$image" "${suite_args[@]}")
trap 'docker rm -f "$id" >/dev/null; rm -rf "$win"' EXIT
docker cp "$win" "$id:/work/windows"
status=0
docker start -a "$id" 2>&1 | tee "$out/run.log" || status=$?
# Preserve artifacts even if a test fails. Avoid UID-sensitive bind mounts.
docker cp "$id:/results/." "$out/"
test -s "$out/report.json"
if ((status == 0)); then
    status=$(docker wait "$id")
fi
exit "$status"
