#!/bin/sh
set -eu

out=${1:-"${HOME}/.local/share/pixelvr/depth3d"}
mkdir -p "$out"
file="$out/zipdepth_base_npu.pth"
tmp="$file.part"
url="https://github.com/fabiotosi92/ZipDepth/raw/v1.0/checkpoints/zipdepth_base_npu.pth"
sha256="18a6dac8bc247d1bced110c27180d09bf85a908c9068894016de56dca21d432e"

if [ -f "$file" ] && echo "$sha256  $file" | sha256sum -c - >/dev/null 2>&1; then
    echo "Verified ZipDepth checkpoint already exists: $file"
    exit 0
fi
rm -f "$tmp"
curl -fL --retry 2 -o "$tmp" "$url"
echo "$sha256  $tmp" | sha256sum -c -
mv "$tmp" "$file"
echo "ZipDepth v1.0 NPU checkpoint downloaded to: $file"
echo "License: MIT (Fabio Tosi); convert with the upstream export.py --npu before ncnn/pnnx use."
