#!/usr/bin/env bash
# Configure + build the player and the development tools into build-pool/.
# Run tools/pool/setup.sh first. Extra args go to the cmake configure step.
set -euo pipefail
cd "$(dirname "$0")/../.."

start=$SECONDS
cmake -S . -B build-pool -G Ninja -DCMAKE_BUILD_TYPE=Release -DPIXELVR_BUILD_TOOLS=ON "$@"
cmake --build build-pool -j"$(nproc)"

echo
echo "== build-pool summary ($((SECONDS - start))s) =="
echo "player : build-pool/bin/pixelvr"
echo "tools  :" $(cd build-pool/bin && ls | grep -v '^pixelvr$' | tr '\n' ' ')
