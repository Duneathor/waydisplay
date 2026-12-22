#!/usr/bin/env bash
# Regenerate the checked-in resources with Inkscape and ImageMagick 7.
set -euo pipefail
cd "$(dirname "$0")"
temp=$(mktemp -d)
trap 'rm -rf "$temp"' EXIT
frames=()
for size in 16 20 24 32 40 48 64 96 128 256; do
    png="$temp/$size.png"
    inkscape waydisplay.svg --export-width="$size" --export-filename="$png"
    frames+=("$png")
done
magick "${frames[@]}" -strip -depth 8 waydisplay.ico
# SDL 3.2 ships a BMP loader. Keep the alpha mask for the rounded corners.
magick "$temp/64.png" -strip -depth 8 -type TrueColorAlpha waydisplay.bmp
