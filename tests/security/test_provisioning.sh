#!/usr/bin/env bash
set -euo pipefail
case $# in 1) ;; *) exit 2 ;; esac
tool=$1
root=$(mktemp -d)
trap 'rm -rf -- "$root"' EXIT
export XDG_CONFIG_HOME="$root/config"
export HOME="$root"
endpoint=192.0.2.1:5000
fail() {
    if "$@" >"$root/out" 2>"$root/err"; then
        echo 'unexpected provisioning success' >&2
        exit 1
    fi
}
fail "$tool" check-server
fail "$tool" check-client "$endpoint"
test ! -e "$XDG_CONFIG_HOME"
"$tool" init
fail "$tool" check-server
printf '%s' 'synthetic-test-password' | "$tool" set-password --password-fd 0
"$tool" check-server | grep -F 'Local provisioning valid'
pin=$("$tool" fingerprint)
fail "$tool" init
grep -F 'Server identity files already exist' "$root/err"
test "$("$tool" fingerprint)" = "$pin"
fail "$tool" trust "$endpoint" FINGERPRINT
grep -F 'Use the complete value' "$root/err"
fail "$tool" check-client "$endpoint"
"$tool" trust "$endpoint" "$pin"
"$tool" check-client "$endpoint" | grep -F 'Local provisioning valid'
fail "$tool" check-client 192.0.2.1:5001
fail "$tool" check-client 'invalid'
fail "$tool" check-server extra
# Permission errors must not be silently repaired by a read-only check.
key="$XDG_CONFIG_HOME/waydisplay/security/identity/server-key.pem"
chmod 0644 "$key"
fail "$tool" check-server
test "$(stat -c %a "$key")" = 644
chmod 0600 "$key"
"$tool" check-server
