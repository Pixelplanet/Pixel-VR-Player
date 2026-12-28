#!/usr/bin/env bash
# Install build dependencies for the agent-pool sandbox (Debian/Ubuntu, x86_64).
# Mirrors the CI package list in .github/workflows/release.yml, but uses the
# distro's FFmpeg dev packages instead of building third_party/ffmpeg.
set -euo pipefail

command -v apt-get >/dev/null || { echo "setup.sh: apt-based distro required" >&2; exit 1; }
SUDO=""; [[ $EUID -ne 0 ]] && SUDO="sudo"

pkgs=(
  build-essential cmake ninja-build git ca-certificates pkg-config file
  glslang-tools libvulkan-dev
  libpulse-dev libfreetype-dev libsmbclient-dev libturbojpeg0-dev libass-dev
  libssh-dev libcurl4-openssl-dev libssl-dev
  libdav1d-dev libgnutls28-dev zlib1g-dev curl xz-utils patch
  # Mbed TLS: static TLS for the Watch Together plugin (plugins/watch-together)
  libmbedtls-dev
  libx11-dev libxrandr-dev libxxf86vm-dev libgl-dev
  # heif-enc (libheif-examples) writes the HEIC / AVIF test pictures, but since libheif 1.19
  # Debian ships the encoders as separate plugins: x265 for HEIC, rav1e for AVIF.
  libheif-examples libheif-plugin-x265 libheif-plugin-rav1e
  # distro FFmpeg instead of the bundled 8.0 build
  libavcodec-dev libavformat-dev libavutil-dev libswscale-dev libswresample-dev
  # the ffmpeg CLI: picture_test makes its .webm clips / video fixtures with it and silently skips
  # those checks without it (a bare sandbox would report a false "0 skipped")
  ffmpeg
)

missing=()
for p in "${pkgs[@]}"; do
  dpkg-query -W -f='${Status}' "$p" 2>/dev/null | grep -q "install ok installed" || missing+=("$p")
done
if ((${#missing[@]} == 0)); then
  echo "setup.sh: all dependencies already installed"
  exit 0
fi
echo "setup.sh: installing ${missing[*]}"
$SUDO apt-get update
# (An update of a package with a changed config file must not stop and ask.)
$SUDO env DEBIAN_FRONTEND=noninteractive apt-get install -y --no-install-recommends \
  -o Dpkg::Options::=--force-confdef -o Dpkg::Options::=--force-confold "${missing[@]}"
echo "setup.sh: done"
