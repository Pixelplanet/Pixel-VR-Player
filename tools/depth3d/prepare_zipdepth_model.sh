#!/bin/sh
# Export the MIT ZipDepth checkpoint and convert it to ncnn for Pixel VR Player.
set -eu

repo_root=$(CDPATH= cd -- "$(dirname -- "$0")/../.." && pwd)
out=${1:-"${HOME}/.local/share/pixelvr/depth3d"}
python=${PYTHON:-python3}
pnnx_bin=${PNNX:-pnnx}
mkdir -p "$out"

if ! command -v "$python" >/dev/null 2>&1; then echo "python is required" >&2; exit 2; fi
for mod in torch onnx; do
    if ! "$python" -c "import $mod" >/dev/null 2>&1; then
        echo "Missing $mod. Install ZipDepth export dependencies, including torch, torchvision, onnx, onnxscript, and onnxsim." >&2
        exit 2
    fi
done
if ! command -v "$pnnx_bin" >/dev/null 2>&1; then
    echo "pnnx not found. Install the matching ncnn converter (for example: python3 -m pip install pnnx)." >&2
    exit 2
fi

param="$out/zipdepth-512x288.ncnn.param"
bin="$out/zipdepth-512x288.ncnn.bin"
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT HUP INT TERM
weights="$work/weights"
mkdir -p "$weights"
"$repo_root/tools/depth3d/download_zipdepth_weights.sh" "$weights"
ckpt="$weights/zipdepth_base_npu.pth"
onnx="$work/zipdepth-512x288.onnx"
git clone --quiet --depth 1 --branch v1.0 https://github.com/fabiotosi92/ZipDepth.git "$work/ZipDepth"
OMP_NUM_THREADS=${OMP_NUM_THREADS:-4} "$python" "$work/ZipDepth/scripts/export.py" \
    --ckpt "$ckpt" --format onnx --height 288 --width 512 --npu --output "$onnx"
"$pnnx_bin" "$onnx" inputshape=[1,3,288,512] \
    ncnnparam="$param" ncnnbin="$bin" fp16=1
test -s "$param"
test -s "$bin"
(
    cd "$out"
    sha256sum "$(basename "$param")" "$(basename "$bin")" > zipdepth-512x288.ncnn.sha256
    sha256sum -c zipdepth-512x288.ncnn.sha256
)
echo "ncnn model installed at $param and $bin"
echo "The verified MIT ZipDepth checkpoint and ONNX intermediates were removed from the temporary work directory."
