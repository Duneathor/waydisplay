#!/usr/bin/env bash
# Run in a fresh EL9 runtime image after installing the final RPM. This is a
# headless loader/codec smoke test, not a test of GPU, audio or io_uring policy.
set -euo pipefail
unset LD_LIBRARY_PATH LD_PRELOAD LD_AUDIT
export LC_ALL=C
client=/opt/waydisplay/bin/waydisplay-client
private=/opt/waydisplay/lib64
fixture_dir=/tmp/waydisplay-tests
rpm -q waydisplay-client
rpm -V waydisplay-client
test "$(readlink -f /usr/bin/waydisplay-client)" = "$client"
test ! -e /opt/waydisplay/bin/waydisplay-server
# A custom runtime image must not hide missing RPM requirements using EPEL or
# RPM Fusion packages. Their libraries should exist only inside our RPM.
if rpm -qa --qf '%{VENDOR}\n' | grep -Ex 'RPM Fusion|Fedora Project'; then
    echo 'Unexpected third-party system packages in clean runtime' >&2
    exit 1
fi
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
for name in libSDL3 libavcodec libavutil libswscale; do
    ldd "$client" | grep -F "$private/$name.so."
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
WAYDISPLAY_TEST_FIXTURE_DIR="$fixture_dir/fixtures" "$fixture_dir/waydisplay_test_video_decoder" --require-h264-hevc
"$fixture_dir/waydisplay_test_sdl_direct_tile_upload_runtime"
# Check every private DSO, including indirect codec dependencies.
for library in "$private"/*; do
    [[ -L $library ]] && continue
    LD_LIBRARY_PATH="$private" check_resolution "$library"
done
# Exercise package removal, without changing the host's live sysctl policy.
rpm -e waydisplay-client
test ! -e /usr/bin/waydisplay-client
test ! -e "$client"
test ! -e /usr/bin/waydisplay-security
test ! -e /opt/waydisplay/bin/waydisplay-security
test ! -e /usr/lib/sysctl.d/60-waydisplay-io-uring.conf
echo 'Clean EL9 RPM install, private-library resolution, codec fixtures, SDL pixel fixture and removal passed.'
