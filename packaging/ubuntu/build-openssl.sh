#!/usr/bin/env bash
set -euo pipefail
version=${1:?OpenSSL version required}
prefix=/opt/waydisplay-openssl
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
cd "$work"
archive=openssl-${version}.tar.gz
url=https://github.com/openssl/openssl/releases/download/openssl-${version}
curl --fail --location --retry 3 "$url/$archive" -o "$archive"
curl --fail --location --retry 3 "$url/$archive.sha256" -o "$archive.sha256"
# OpenSSL publishes a SHA256 digest alongside each release archive.
digest=$(awk '{print $1; exit}' "$archive.sha256")
[[ $digest =~ ^[[:xdigit:]]{64}$ ]]
printf '%s  %s\n' "$digest" "$archive" | sha256sum -c -
tar -xzf "$archive"
cd "openssl-${version}"
./Configure --prefix="$prefix" --openssldir="$prefix/ssl" --libdir=lib \
  no-shared no-module no-dso no-tests -fPIC
make -j "$(nproc)"
make install_sw
install -Dm644 LICENSE.txt "$prefix/LICENSE.txt"
test -f "$prefix/lib/libssl.a"
test -f "$prefix/lib/libcrypto.a"
"$prefix/bin/openssl" version
"$prefix/bin/openssl" list -kdf-algorithms | grep -i ARGON2ID
