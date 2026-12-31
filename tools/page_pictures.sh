#!/usr/bin/env bash
# The pictures of the GitHub page (docs/screenshots/), made from nothing: the sample films, photos and covers are
# computed (tools/page_content.py), the player's own renderer draws the scenes (tools/page_pictures.cpp), and the
# results are saved as JPEG. Run it on a Linux PC from anywhere, after a build of the tools (tools/pool/build.sh):
#
#   tools/page_pictures.sh [--out <folder>] [picture ...]        default: all of them, into docs/screenshots
#
# Needs python3 with numpy and Pillow (Debian: python3-numpy python3-pil) and a Vulkan driver (mesa-vulkan-drivers
# is enough: no graphics card needed). The first run takes some minutes: the sample content is kept in
# <build folder>/page-art and drawn again only when page_content.py changes. The settings pages show the version the
# tools were built with: for a release that has no tag yet, build with PIXELVR_VERSION=v1.31.0 (or what it will be).
#   PAGE_BUILD=<folder>   the build folder (default: build-pool)
#   PAGE_JOBS=<n>         sample scenes drawn at the same time (default 3, up to 2 GB each)
set -euo pipefail
cd "$(dirname "$0")/.."
build=${PAGE_BUILD:-build-pool}
out=docs/screenshots
if [ "${1:-}" = --out ]; then out=$2; shift 2; fi
export PYTHONDONTWRITEBYTECODE=1
bin=$build/bin/page_pictures
[ -x "$bin" ] || { echo "Missing $bin: build the tools first (tools/pool/build.sh)" >&2; exit 1; }
python3 -c 'import numpy, PIL' || { echo "python3 needs numpy and Pillow (python3-numpy python3-pil)" >&2; exit 1; }
art=$build/page-art
now=$(sha256sum < tools/page_content.py)
if [ "$(cat "$art/made-by" 2>/dev/null)" != "$now" ]; then
    python3 tools/page_content.py "$art"
    echo "$now" > "$art/made-by"
fi
raw=$(mktemp -d)
trap 'rm -rf "$raw"' EXIT
"$bin" "$art" "$raw" "$@"
python3 tools/page_content.py --jpeg "$raw" "$out"
