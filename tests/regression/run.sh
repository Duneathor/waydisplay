#!/usr/bin/env bash
# From any directory, build and run a fresh, isolated regression container.
set -euo pipefail
cd "$(dirname "$0")/../.."
out=${RESULTS_DIR:-out/regression/$(date -u +%Y%m%dT%H%M%SZ)}
image=${IMAGE:-waydisplay-regression:local}
revision=${GITHUB_SHA:-$(git rev-parse --verify HEAD 2>/dev/null || echo local)}
docker_args=()
suite_args=()
uring=0
node=
while (($#)); do
    case "$1" in
        --io-uring) uring=1 ;;
        --vaapi)
            node=${2:-}
            if [[ ! $node =~ ^/dev/dri/renderD[0-9]+$ || ! -c $node || -L $node ]]; then
                echo "Use --vaapi /dev/dri/renderD<number> with a local DRM render device" >&2
                exit 2
            fi
            shift ;;
        *) suite_args+=("$1") ;;
    esac
    shift
done
mkdir -p "$(dirname "$out")"
mkdir "$out"
echo "Results in $out"
if ((uring)); then
    python3 tests/regression/seccomp_profile.py "$out/seccomp.json"
    docker_args+=(--security-opt "seccomp=$out/seccomp.json")
    suite_args+=(--require-io-uring)
fi
if [[ -n $node ]]; then
    docker_args+=(--device "$node:$node:rw" --group-add "$(stat -c %g "$node")")
    suite_args+=(--render-node "$node")
fi
docker build --build-arg "JOBS=${JOBS:-4}" -t "$image" -f tests/regression/Dockerfile . 2>&1 | tee "$out/build.log"
id=$(docker create --init --network none --shm-size=256m -e "REVISION=$revision" \
    "${docker_args[@]}" "$image" "${suite_args[@]}")
trap 'docker rm -f "$id" >/dev/null' EXIT
status=0
docker start -a "$id" 2>&1 | tee "$out/run.log" || status=$?
# Preserve artifacts even if a test fails. Avoid UID-sensitive bind mounts.
docker cp "$id:/results/." "$out/"
test -s "$out/report.json"
if ((status == 0)); then
    status=$(docker wait "$id")
fi
exit "$status"
