# Sourced by run.sh. Probe with the built image and the same unprivileged
# container user as the benchmarks. Never expose the whole /dev/dri directory.
valid_render_node() {
    [[ $1 =~ ^/dev/dri/renderD[0-9]+$ && -c $1 && ! -L $1 ]]
}

render_vendor() {
    cat "/sys/class/drm/${1##*/}/device/vendor" 2>/dev/null || true
}

nvidia_uuid() {
    local pci uuid
    pci=$(readlink -f "/sys/class/drm/${1##*/}/device") || return 1
    pci=${pci##*/}
    [[ $pci =~ ^[[:xdigit:]]+:[[:xdigit:]]{2}:[[:xdigit:]]{2}\.[0-7]$ ]] || return 1
    uuid=$(timeout 10 nvidia-smi -i "$pci" --query-gpu=uuid --format=csv,noheader) || return 1
    [[ $uuid =~ ^GPU-[a-fA-F0-9-]+$ ]] || return 1
    printf '%s\n' "$uuid"
}

# The caller supplies the destination array by name.
add_device() {
    local -n dest=$1
    local path=$2 gid
    gid=$(stat -c %g "$path") || return 1
    dest+=(--device "$path:$path:rw" --group-add "$gid")
}

add_nvidia() {
    local -n dest=$1
    dest+=(--gpus "device=$2" -e NVIDIA_DRIVER_CAPABILITIES=compute,video,graphics,utility)
}

gpu_note() {
    echo "$1" | tee -a "$out/gpu-discovery.log"
    suite_args+=(--gpu-note "$1")
}

discover_gpus() {
    local path vendor backend uuid log result score details codec
    local va_score=0 nv_score=0
    local -a devices filters
    for path in "$@"; do
        valid_render_node "$path" || continue
        vendor=$(render_vendor "$path")
        backend=vaapi
        uuid=
        devices=()
        filters=()
        log="$out/probe-${path##*/}.log"
        if ! add_device devices "$path"; then
            gpu_note "$path skipped (device no longer available)"
            continue
        fi
        if [[ ${vendor,,} == 0x10de ]]; then
            backend=nvenc
            if ! uuid=$(nvidia_uuid "$path" 2>"$log"); then
                gpu_note "$path NVENC skipped (NVIDIA UUID unavailable, see ${log##*/})"
                continue
            fi
            add_nvidia devices "$uuid"
            for codec in "${requested_codecs[@]}"; do
                filters+=(--codec "$codec")
            done
        fi
        if ! result=$(docker run --rm --init --network none "${devices[@]}" --entrypoint python3 \
                "$image" /work/tests/regression/gpu_probe.py "$backend" "$path" "${filters[@]}" 2>>"$log"); then
            gpu_note "$path $backend skipped (probe failed, see ${log##*/})"
            continue
        fi
        read -r score details <<< "$result" || true
        if [[ ! $score =~ ^[1-9][0-9]?$ || -z $details ]]; then
            gpu_note "$path $backend skipped (invalid probe output)"
            continue
        fi
        gpu_note "$path $backend available ($details)"
        if [[ $backend == nvenc ]] && ((score > nv_score)); then
            nv_score=$score
            nvnode=$path
            nvuuid=$uuid
            read -ra nvcodecs <<< "$details"
        elif [[ $backend == vaapi ]] && ((score > va_score)); then
            va_score=$score
            node=$path
        fi
    done
    if [[ -z $node && -z $nvnode ]]; then
        gpu_note "No usable GPU detected, running the CPU matrix"
    fi
}
