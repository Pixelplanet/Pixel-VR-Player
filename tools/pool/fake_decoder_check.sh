#!/usr/bin/env bash
# The engine against the stand-in hardware decoder (tools/fake_v4l2_test.sh), on the player's own patched
# FFmpeg 8.0 (third_party/ffmpeg) instead of the distro's. Run tools/pool/setup.sh first. About 6 minutes on
# 4 cores the first time (FFmpeg), then about 3.
#
#   tools/pool/fake_decoder_check.sh [work dir]      (default ~/fake-decoder)
set -euo pipefail
cd "$(dirname "$0")/../.."
work="${1:-$HOME/fake-decoder}"
mkdir -p "$work"
SUDO=""; [[ $EUID -ne 0 ]] && SUDO="sudo"
command -v nasm >/dev/null || $SUDO apt-get install -y nasm >/dev/null

stamp="$(cat third_party/ffmpeg/*-8.0.patch third_party/ffmpeg/build.sh | sha256sum | cut -d' ' -f1)"
if [[ "$(cat "$work/ffmpeg.stamp" 2>/dev/null)" != "$stamp" ]]; then
    JOBS="$(nproc)" bash third_party/ffmpeg/build.sh "$work/ffbuild" >"$work/ffmpeg.log" 2>&1 ||
        { tail -n 40 "$work/ffmpeg.log"; exit 1; }
    echo "$stamp" >"$work/ffmpeg.stamp"
fi
export PKG_CONFIG_PATH="$work/ffbuild/prefix/lib/pkgconfig"
cmake -S . -B build-pool-ff8 -G Ninja -DCMAKE_BUILD_TYPE=Release -DPIXELVR_BUILD_TOOLS=ON >"$work/cmake.log"
cmake --build build-pool-ff8 -j"$(nproc)" --target frame_step_test decoder_policy_test fake_v4l2 | tail -n 3
export LD_LIBRARY_PATH="$work/ffbuild/prefix/lib"
# (The GPU copies of the frame steps' stock run where mesa's software Vulkan is installed: mesa-vulkan-drivers.)
if compgen -G "/usr/share/vulkan/icd.d/lvp_icd*.json" >/dev/null; then export FAKE_VULKAN=1; fi
HAVE_MAX_WAIT=1 bash tools/fake_v4l2_test.sh build-pool-ff8 "$work/run"
