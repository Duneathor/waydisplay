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
"$tool" trust-list >"$root/empty"
test ! -s "$root/empty"
fail "$tool" trust-list extra
fail "$tool" trust-remove "$endpoint"
fail "$tool" check-server
fail "$tool" check-client "$endpoint"
test ! -e "$XDG_CONFIG_HOME"
"$tool" init
fail "$tool" check-server
fail "$tool" set-password --password-fd 0 </dev/null
if "$tool" --help | grep -q -- '--password-fd'; then
    exit 1
fi
# Exercise the same hidden, confirmed terminal login used by unattended runs.
PYTHONDONTWRITEBYTECODE=1 python3 - "$tool" "$root" "$(dirname "$0")/../../tools/performance" <<'ENDPY'
import os
from pathlib import Path
import secrets
import subprocess
import sys

sys.path.insert(0, sys.argv[3])
from live_runner import provision_password

tool = sys.argv[1]
secret = secrets.token_hex(24).encode()
# A pipe without a controlling terminal must never provision a password.
result = subprocess.run([tool, "set-password"], start_new_session=True,
                        input=secret + b"\n" + secret + b"\n", capture_output=True, timeout=5)
if result.returncode == 0 or secret in result.stdout + result.stderr:
    raise SystemExit("unexpected password setup without a terminal")
log = Path(sys.argv[2]) / "provision.log"
provision_password(tool, os.environ, secret, log)
if secret in log.read_bytes():
    raise SystemExit("password appeared in provisioning output")
ENDPY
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
v6='[2001:db8::1]:5000'
other='192.0.2.1:5001'
"$tool" trust "$v6" "$pin"
"$tool" trust "$other" "$pin"
printf '%s\n' "$endpoint" "$other" "$v6" >"$root/expected"
"$tool" trust-list >"$root/list"
cmp "$root/expected" "$root/list"
fail "$tool" trust-remove
fail "$tool" trust-remove "$endpoint" extra
fail "$tool" trust-remove '../identity/server-key.pem'
fail "$tool" trust-remove '192.0.2.1:05000'
"$tool" trust-remove "$other"
fail "$tool" trust-show "$other"
fail "$tool" trust-remove "$other"
test "$("$tool" trust-show "$endpoint")" = "$pin"
test "$("$tool" trust-show "$v6")" = "$pin"
"$tool" trust-remove "$v6"
test "$("$tool" trust-list)" = "$endpoint"
"$tool" trust-remove "$endpoint"
fail "$tool" check-client "$endpoint"
"$tool" trust-list >"$root/empty"
test ! -s "$root/empty"
test "$("$tool" fingerprint)" = "$pin"
# Refuse a symlink even when its name looks like a canonical endpoint.
fake="$XDG_CONFIG_HOME/waydisplay/security/trust-192.0.2.1-5000.pin"
ln -s identity/server-cert.pem "$fake"
fail "$tool" trust-list
test ! -s "$root/out"
fail "$tool" trust-remove "$endpoint"
test -L "$fake"
unlink "$fake"
fail "$tool" check-client 'invalid'
fail "$tool" check-server extra
# Permission errors must not be silently repaired by a read-only check.
key="$XDG_CONFIG_HOME/waydisplay/security/identity/server-key.pem"
chmod 0644 "$key"
fail "$tool" check-server
test "$(stat -c %a "$key")" = 644
chmod 0600 "$key"
"$tool" check-server
