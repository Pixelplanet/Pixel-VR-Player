#!/usr/bin/env bash
# The 2D-to-3D files through package-release.sh, install.sh (new install, update of an install without them,
# downgrade, failed copy) and uninstall. Uses fake files in a temporary HOME; no network, no Steam. ~2 s.
set -euo pipefail
cd "$(dirname "$0")/../.."
T=$(mktemp -d)
trap 'chmod -R u+w "$T"; rm -rf "$T"' EXIT
export HOME="$T/home" TMPDIR="$T"
unset PIXELVR_INSTALL_DIR DISPLAY WAYLAND_DISPLAY || true
app="$HOME/PixelVRPlayer"
model=zipdepth-512x288.ncnn
fail() { echo "FAIL  $*" >&2; exit 1; }
ok() { echo "ok    $*"; }

mkdir -p "$HOME" "$T/build/bin" "$T/build/shaders" "$T/build/depth3d"
printf '#!/bin/sh\nexit 0\n' > "$T/build/bin/pixelvr"
: > "$T/build/shaders/a.spv"
pack() {  # name, version: unpacks the package to $T/<name>/PixelVRPlayer
    tools/package-release.sh "$T/build" "$T/$1.tar.gz" "$2" > "$T/pack.log" 2>&1 || { cat "$T/pack.log"; fail "package $1"; }
    mkdir "$T/$1"
    tar -xzf "$T/$1.tar.gz" -C "$T/$1"
}
install() { sh "$T/$1/PixelVRPlayer/install.sh" --force --no-steam > "$T/out.log" 2>&1 || { cat "$T/out.log"; fail "install $1"; }; }

pack old v1
[ ! -e "$T/old/PixelVRPlayer/depth3d" ] || fail "model folder in a package without a model"
grep -q 'no 2D-to-3D model' "$T/pack.log" || fail "no warning about the missing model"
echo one > "$T/build/depth3d/$model.param"; echo weights1 > "$T/build/depth3d/$model.bin"
echo MIT > "$T/build/depth3d/ZipDepth-LICENSE.txt"
pack new v2
for f in "$model.param" "$model.bin" ZipDepth-LICENSE.txt; do [ -s "$T/new/PixelVRPlayer/depth3d/$f" ] || fail "package lacks $f"; done
for f in LICENSE TRADEMARKS.md THIRD_PARTY_LICENSES.md third_party/licenses/ncnn-LICENSE.txt; do [ -s "$T/new/PixelVRPlayer/$f" ] || fail "package lacks $f"; done
ok "package with and without the model"

install new
cmp -s "$app/depth3d/$model.bin" "$T/build/depth3d/$model.bin" || fail "new install: model"
[ -s "$app/third_party/licenses/ncnn-LICENSE.txt" ] && [ -s "$app/THIRD_PARTY_LICENSES.md" ] && [ -s "$app/LICENSE" ] && [ -s "$app/TRADEMARKS.md" ] || fail "new install: licences"
ok "new install"

rm -rf "$app"
install old
[ ! -e "$app/depth3d" ] || fail "old install has a model"
mkdir -p "$HOME/.local/share/pixelvr/depth3d" "$app/Funscripts"
echo mine > "$HOME/.local/share/pixelvr/depth3d/$model.param"; echo x > "$app/Funscripts/a.funscript"
install new
[ "$(cat "$app/depth3d/$model.param")" = one ] || fail "update: model missing"
[ "$(cat "$app/VERSION")" = v2 ] || fail "update: version"
[ ! -e "$app/depth3d.new" ] || fail "update left depth3d.new"
ok "update of an install without the model"

echo two > "$T/new/PixelVRPlayer/depth3d/$model.param"
install new
[ "$(cat "$app/depth3d/$model.param")" = two ] && [ ! -e "$app/depth3d/depth3d" ] || fail "second update: model not replaced"
ok "update replaces the model"

if [ "$(id -u)" -ne 0 ]; then
    chmod 000 "$T/new/PixelVRPlayer/depth3d/$model.bin"
    install new
    [ -s "$app/depth3d/$model.bin" ] && [ ! -e "$app/depth3d.new" ] || fail "failed copy: old model lost"
    grep -q 'could not copy the 2D-to-3D model' "$T/out.log" || fail "failed copy: no warning"
    ok "a copy that fails keeps the old model"
fi

install old
[ ! -e "$app/depth3d" ] || fail "downgrade leaves the model"
ok "going back to a release without the model"

chmod 644 "$T/new/PixelVRPlayer/depth3d/$model.bin"
install new
sh "$app/uninstall.sh" --yes --no-steam > "$T/out.log" 2>&1 || { cat "$T/out.log"; fail "uninstall"; }
[ "$(ls -A "$app")" = Funscripts ] || fail "uninstall left: $(ls -A "$app")"
[ -s "$HOME/.local/share/pixelvr/depth3d/$model.param" ] || fail "uninstall removed the user's own model"
grep -q '.local/share/pixelvr/depth3d' "$T/out.log" || fail "uninstall does not mention the user's model"
ok "uninstall (keeps the user's own model)"
