#!/usr/bin/env bash
# Materialize Version before both dnf builddep and rpmbuild. The source RPM
# must retain the literal version when rebuilt outside this checkout.
set -euo pipefail
cd -- "$(dirname -- "${BASH_SOURCE[0]}")/../.."
version=$(<VERSION)
if [[ ! $version =~ ^[0-9]+\.[0-9]+\.[0-9]+$ ]]; then
    echo "VERSION must contain a single X.Y.Z version" >&2
    exit 1
fi
sed "s/@VERSION@/$version/g" packaging/el9/waydisplay.spec
