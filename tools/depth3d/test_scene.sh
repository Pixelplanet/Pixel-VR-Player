#!/bin/sh
# Render a self-authored synthetic 3D scene, encode/decode it, then run ncnn + warp.
set -eu

if [ "$#" -lt 1 ]; then
    echo "usage: $0 <model.ncnn.param> [output-dir] [depth3d_test-bin] [depth3d_test-options...]" >&2
    exit 2
fi
repo=$(CDPATH= cd -- "$(dirname -- "$0")/../.." && pwd)
model=$1
out=${2:-/tmp/pixelvr-depth3d-test}
test_bin=${3:-"$repo/build/bin/depth3d_test"}
if [ "$#" -ge 3 ]; then shift 3; else shift "$#"; fi
python=${PYTHON:-python3}
mkdir -p "$out/rendered"
"$python" "$repo/tools/depth3d/render_test_scene.py" "$out/rendered" 1920 1080
ffmpeg -y -hide_banner -loglevel error -framerate 4 -i "$out/rendered/render_%02d.ppm" \
    -c:v libx264 -pix_fmt yuv420p -t 3 "$out/scene.mp4"
ffmpeg -y -hide_banner -loglevel error -i "$out/scene.mp4" -vf fps=1 -vsync 0 \
    "$out/decoded_%02d.ppm"
"$test_bin" "$model" "$out/decoded_01.ppm" "$out/results" 1.0 \
    "$out/decoded_02.ppm" "$out/decoded_03.ppm" "$@"
echo "Input clip and decoded frames: $out"
echo "Stereo and depth PPMs: $out/results"
