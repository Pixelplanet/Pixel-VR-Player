#!/usr/bin/env bash
# Assemble the Steam Frame release tarball for a finished ARM64 build.
#
# Contents (extracted to ~/PixelVRPlayer):
#   PixelVRPlayer/pixelvr          self-contained binary (static OpenXR loader)
#   PixelVRPlayer/run.sh           launcher (logs to PixelVRPlayer/logs/run.log)
#   PixelVRPlayer/install.sh       one-command installer / Steam registration
#   PixelVRPlayer/shaders/*.spv    SPIR-V shaders
#   PixelVRPlayer/depth3d/         the 2D-to-3D depth model (when converted, see below)
#   PixelVRPlayer/VERSION          release tag (when given)
#
#   ./tools/package-release.sh [build-dir] [out-tar] [version]
#
# Defaults: build -> pixelvr-linux-arm64.tar.gz
# The model comes from <build-dir>/depth3d, written by
#   tools/depth3d/prepare_zipdepth_model.sh <build-dir>/depth3d
set -euo pipefail

cd "$(dirname "$0")/.."

BUILD_DIR="${1:-build}"
OUT_TAR="${2:-pixelvr-linux-arm64.tar.gz}"
VERSION="${3:-}"

bin="${BUILD_DIR}/bin/pixelvr"
if [[ ! -f "${bin}" ]]; then
    echo "error: ${bin} not found. Build first: ./tools/build.sh" >&2
    exit 1
fi
if [[ -z "$(find "${BUILD_DIR}/shaders" -maxdepth 1 -name '*.spv' -print -quit)" ]]; then
    echo "error: no shaders in ${BUILD_DIR}/shaders" >&2
    exit 1
fi

stage="$(mktemp -d)"
trap 'rm -rf "${stage}"' EXIT

mkdir -p "${stage}/PixelVRPlayer/shaders"
cp "${bin}" "${stage}/PixelVRPlayer/pixelvr"
cp "${BUILD_DIR}/shaders/"*.spv "${stage}/PixelVRPlayer/shaders/"
if compgen -G "${BUILD_DIR}/fonts/*.ttf" >/dev/null; then
    mkdir -p "${stage}/PixelVRPlayer/fonts"
    cp "${BUILD_DIR}/fonts/"*.ttf "${stage}/PixelVRPlayer/fonts/"
    cp assets/fonts/Inter-LICENSE.txt "${stage}/PixelVRPlayer/fonts/" 2>/dev/null || true
fi
# The 2D-to-3D model; the player finds it next to its binary (src/media/depth3d.cpp).
model="${BUILD_DIR}/depth3d/zipdepth-512x288.ncnn"
if [[ -f "${model}.param" && -f "${model}.bin" ]]; then
    mkdir -p "${stage}/PixelVRPlayer/depth3d"
    cp "${model}.param" "${model}.bin" "${BUILD_DIR}/depth3d/ZipDepth-LICENSE.txt" "${stage}/PixelVRPlayer/depth3d/"
else
    echo "warning: no 2D-to-3D model in ${BUILD_DIR}/depth3d, packaging without it" >&2
fi
# LGPL: the player embeds a patched FFmpeg; ship how to rebuild / replace it.
mkdir -p "${stage}/PixelVRPlayer/ffmpeg-source"
cp third_party/ffmpeg/README.txt third_party/ffmpeg/build.sh third_party/ffmpeg/*.patch \
   "${stage}/PixelVRPlayer/ffmpeg-source/"
cp tools/run.sh "${stage}/PixelVRPlayer/run.sh"
cp tools/install.sh "${stage}/PixelVRPlayer/install.sh"
if [[ -f "tools/update.sh" ]]; then
    cp tools/update.sh "${stage}/PixelVRPlayer/update.sh"
fi
cp tools/uninstall.sh "${stage}/PixelVRPlayer/uninstall.sh"
if [[ -f "tools/Install Pixel VR Player.desktop" ]]; then
    cp "tools/Install Pixel VR Player.desktop" "${stage}/PixelVRPlayer/Install Pixel VR Player.desktop"
fi
if [[ -f "LICENSE" ]]; then
    cp "LICENSE" "${stage}/PixelVRPlayer/LICENSE"
fi
cp "TRADEMARKS.md" "${stage}/PixelVRPlayer/TRADEMARKS.md"
if [[ -f "THIRD_PARTY_LICENSES.md" ]]; then
    cp "THIRD_PARTY_LICENSES.md" "${stage}/PixelVRPlayer/THIRD_PARTY_LICENSES.md"
fi
# (at the path THIRD_PARTY_LICENSES.md links to)
mkdir -p "${stage}/PixelVRPlayer/third_party/licenses"
cp third_party/licenses/*.txt "${stage}/PixelVRPlayer/third_party/licenses/"
for asset in icon.png hero.png capsule.png header.png logo.png; do
    if [[ -f "assets/${asset}" ]]; then
        cp "assets/${asset}" "${stage}/PixelVRPlayer/${asset}"
    fi
done
# Steam wants a small shortcut icon: ship the 256x256 version as icon.png.
if [[ -f "assets/icon-256.png" ]]; then
    cp "assets/icon-256.png" "${stage}/PixelVRPlayer/icon.png"
fi
if [[ -n "${VERSION}" ]]; then
    printf '%s\n' "${VERSION}" > "${stage}/PixelVRPlayer/VERSION"
fi
chmod +x "${stage}/PixelVRPlayer/pixelvr" \
         "${stage}/PixelVRPlayer/run.sh" \
         "${stage}/PixelVRPlayer/install.sh" \
         "${stage}/PixelVRPlayer/uninstall.sh"
if [[ -f "${stage}/PixelVRPlayer/update.sh" ]]; then
    chmod +x "${stage}/PixelVRPlayer/update.sh"
fi
if [[ -f "${stage}/PixelVRPlayer/Install Pixel VR Player.desktop" ]]; then
    chmod +x "${stage}/PixelVRPlayer/Install Pixel VR Player.desktop"
fi

rm -f "${OUT_TAR}"
tar -C "${stage}" -czf "${OUT_TAR}" PixelVRPlayer

echo "Packaged ${OUT_TAR} ($(du -h "${OUT_TAR}" | cut -f1)):"
tar -tzf "${OUT_TAR}"
