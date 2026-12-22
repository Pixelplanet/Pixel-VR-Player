#!/bin/sh
# Export the MIT ZipDepth checkpoint and convert it to ncnn for Pixel VR Player.
#   prepare_zipdepth_model.sh [output folder]     (default: ~/.local/share/pixelvr/depth3d)
# Needs git, curl and the Python packages of tools/depth3d/requirements.txt (PYTHON and PNNX name the
# programs, e.g. from a venv). The release workflow runs it and ships the output folder as depth3d/.
set -eu

repo_root=$(CDPATH= cd -- "$(dirname -- "$0")/../.." && pwd)
out=${1:-"${HOME}/.local/share/pixelvr/depth3d"}
python=${PYTHON:-python3}
pnnx_bin=${PNNX:-pnnx}
zipdepth_commit=5d908fb5df03ef05999d84507dbe188f4d317bc6  # v1.0
mkdir -p "$out"
out=$(CDPATH= cd -- "$out" && pwd)

if ! command -v "$python" >/dev/null 2>&1; then echo "python is required" >&2; exit 2; fi
for mod in torch onnx onnxsim; do
    if ! "$python" -c "import $mod" >/dev/null 2>&1; then
        echo "Missing $mod: pip install --require-hashes --only-binary :all: -r tools/depth3d/requirements.txt" >&2
        exit 2
    fi
done
if ! command -v "$pnnx_bin" >/dev/null 2>&1; then
    echo "pnnx not found (it is in tools/depth3d/requirements.txt too)." >&2
    exit 2
fi

name=zipdepth-512x288.ncnn
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
trap 'exit 130' HUP INT TERM

"$repo_root/tools/depth3d/download_zipdepth_weights.sh" "$work"
# Fetched by commit, not by tag: a tag can be moved.
git init --quiet "$work/ZipDepth"
git -C "$work/ZipDepth" fetch --quiet --depth 1 https://github.com/fabiotosi92/ZipDepth.git "$zipdepth_commit"
git -C "$work/ZipDepth" checkout --quiet FETCH_HEAD
test "$(git -C "$work/ZipDepth" rev-parse HEAD)" = "$zipdepth_commit"

OMP_NUM_THREADS=${OMP_NUM_THREADS:-4} "$python" "$work/ZipDepth/scripts/export.py" \
    --ckpt "$work/zipdepth_base_npu.pth" --format onnx --height 288 --width 512 --npu --output "$work/z.onnx"
"$pnnx_bin" "$work/z.onnx" 'inputshape=[1,3,288,512]' \
    ncnnparam="$work/$name.param" ncnnbin="$work/$name.bin" fp16=1
test -s "$work/$name.param"
test -s "$work/$name.bin"

# The same inputs gave these files before (on aarch64). Another CPU may round a weight differently, so a
# difference is only reported: tools/depth3d/check_model.py decides whether the model is good.
if ! (cd "$work" && sha256sum -c "$repo_root/tools/depth3d/$name.sha256"); then
    echo "warning: the converted model differs from the one recorded in tools/depth3d/$name.sha256" >&2
fi

# Only a finished conversion replaces an existing model; the .param, which the player looks for first, goes last.
cp "$work/ZipDepth/LICENSE" "$out/ZipDepth-LICENSE.txt"
for f in "$name.bin" "$name.param"; do
    cp "$work/$f" "$out/$f.new"
    mv -f "$out/$f.new" "$out/$f"
done
(cd "$out" && sha256sum "$name.param" "$name.bin" > "$name.sha256")
echo "ncnn model written to $out:"
ls -l "$out"
