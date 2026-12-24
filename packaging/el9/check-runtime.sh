#!/usr/bin/env bash
# Run in a fresh EL9 runtime image after installing the final RPM. This is a
# headless loader/codec smoke test, not a test of GPU, audio or io_uring policy.
set -euo pipefail
unset LD_LIBRARY_PATH LD_PRELOAD LD_AUDIT
export LC_ALL=C
client=/opt/waydisplay/bin/waydisplay-client
private=/opt/waydisplay/lib64
fixture_dir=/tmp/waydisplay-tests
rpm -q waydisplay
rpm -V waydisplay
test -s /usr/share/icons/hicolor/scalable/apps/waydisplay-client.svg
test -s /usr/share/applications/waydisplay-client.desktop
test "$(readlink -f /usr/bin/waydisplay-client)" = "$client"
test "$(readlink -f /usr/bin/waydisplay-server)" = /opt/waydisplay/bin/waydisplay-server
check_resolution() {
    local output soname arrow path rest
    output=$(ldd "$1")
    printf '%s\n' "$output"
    if grep -F 'not found' <<< "$output"; then return 1; fi
    while read -r soname arrow path rest; do
        if [[ $arrow == '=>' && -e "$private/$soname" ]]; then
            [[ $(realpath "$path") == "$(realpath "$private/$soname")" ]] || return 1
        fi
    done <<< "$output"
}
check_resolution "$client"
check_resolution /opt/waydisplay/bin/waydisplay-server
/usr/bin/waydisplay-server --help
require_private_library() {
    local output soname arrow path rest required="$2"
    output=$(ldd "$1") || return 1
    while read -r soname arrow path rest; do
        if [[ $soname == "$required" && $arrow == '=>' ]]; then
            [[ -e "$path" && -e "$private/$required" ]] && \
                [[ $(realpath -e "$path") == "$(realpath -e "$private/$required")" ]]
            return $?
        fi
    done <<< "$output"
    echo "Required private library missing: $required" >&2
    return 1
}
require_private_library /opt/waydisplay/bin/waydisplay-server libwlroots-0.20.so
require_private_library /opt/waydisplay/bin/waydisplay-server libxkbcommon.so.0
# --help never initializes the keyboard. Run the installed server without
# builder paths, user keymaps, a GPU, or access to an external interface.
check_server_startup() (
    set -eu
    unset XKB_CONFIG_ROOT XKB_CONFIG_EXTRA_PATH XKB_DEFAULT_RULES XKB_DEFAULT_MODEL
    unset XKB_DEFAULT_LAYOUT XKB_DEFAULT_VARIANT XKB_DEFAULT_OPTIONS XDG_CONFIG_HOME
    export XDG_RUNTIME_DIR
    XDG_RUNTIME_DIR=$(mktemp -d)
    trap 'rm -rf -- "$XDG_RUNTIME_DIR"' EXIT
    export HOME="$XDG_RUNTIME_DIR"
    log="$XDG_RUNTIME_DIR/server.log"
    if ! timeout --preserve-status --kill-after=5s 10s /usr/bin/waydisplay-server \
        --listen-ipv4 127.0.0.1 --compositor-renderer pixman --video-encoder off \
        --security off --launch-command '/usr/bin/sleep 30' -v >"$log" 2>&1 ||
       ! grep -Fq 'server ready:' "$log" || ! grep -Fq 'server stopped' "$log"; then
        cat "$log" >&2
        exit 1
    fi
    grep -E 'server ready:|server stopped' "$log"
)
check_server_startup
for name in libSDL3.so.0 libavcodec.so.61 libavutil.so.59 libswscale.so.8; do
    require_private_library "$client" "$name"
done
/usr/bin/waydisplay-client --help
case ${WAYDISPLAY_ENABLE_SECURITY:-ON} in
    ON)
        test "$(readlink -f /usr/bin/waydisplay-security)" = /opt/waydisplay/bin/waydisplay-security
        check_resolution /opt/waydisplay/bin/waydisplay-security
        /usr/bin/waydisplay-security --help
        check_resolution "$fixture_dir/waydisplay_test_security_backend"
        "$fixture_dir/waydisplay_test_security_backend"
        ;;
    OFF) test ! -e /usr/bin/waydisplay-security ;;
    *) exit 2 ;;
esac
# Execute the existing fixtures against the installed private libraries, not
# copies of builder libraries. The test executables have an explicit RPATH.
check_resolution "$fixture_dir/waydisplay_test_video_decoder"
check_resolution "$fixture_dir/waydisplay_test_sdl_direct_tile_upload_runtime"
export WAYDISPLAY_TEST_FIXTURE_DIR="$fixture_dir/fixtures"
"$fixture_dir/waydisplay_test_video_decoder" --require-h264-hevc
"$fixture_dir/waydisplay_test_sdl_direct_tile_upload_runtime"
codecs=(h264 hevc)
case ${WAYDISPLAY_ENABLE_AV1_ENCODER:-OFF} in
    ON) codecs+=(av1) ;;
    OFF) ;;
    *) exit 2 ;;
esac
for codec in "${codecs[@]}"; do
    "$fixture_dir/waydisplay_test_video_encoder" "$codec"
    "$fixture_dir/waydisplay_test_video_codec_roundtrip" "$codec"
done
# Check every private DSO, including indirect codec dependencies.
for library in "$private"/*; do
    [[ -L $library ]] && continue
    LD_LIBRARY_PATH="$private" check_resolution "$library"
done
# Exercise package removal, without changing the host's live sysctl policy.
rpm -e waydisplay
test ! -e /usr/bin/waydisplay-server
test ! -e /opt/waydisplay/bin/waydisplay-server
test ! -e /usr/bin/waydisplay-client
test ! -e "$client"
test ! -e /usr/bin/waydisplay-security
test ! -e /opt/waydisplay/bin/waydisplay-security
test ! -e /usr/lib/sysctl.d/60-waydisplay-io-uring.conf
echo 'Clean EL9 RPM install, headless server startup and shutdown, client/server library resolution, codec fixtures, SDL pixel fixture and removal passed.'
