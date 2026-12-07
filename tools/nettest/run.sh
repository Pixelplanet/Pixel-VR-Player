#!/usr/bin/env bash
# One command for the network tests: installs what is missing, builds net_test, starts the private
# servers, makes the test tree, runs net_test and stops the servers again.
#   tools/nettest/run.sh [--keep] [--no-build] [net_test options]
#     --keep       leave the servers running afterwards (to poke at them: servers.sh status)
#     --no-build   do not run cmake (use the net_test that is already built)
#   net_test options (see net_test.cpp): --only login,list,sort,play,download,robust,delete,logs
#                                        --targets smb-guest,smb-secure,smb-locked,sftp,dav
# Exit code: 0 = no check failed; otherwise the number of failed checks (2 = could not run at all).
set -uo pipefail
source "$(dirname "$0")/common.sh"
HERE="$NT_ROOT/tools/nettest"

keep=0; build=1; pass=()
for a in "$@"; do
  case "$a" in
    --keep) keep=1 ;;
    --no-build) build=0 ;;
    *) pass+=("$a") ;;
  esac
done

start=$SECONDS
step() { printf '\n[nettest] == %s ==\n' "$*"; }

step "setup"
# The player's own build dependencies first (cmake, ninja, libsmbclient-dev, libssh-dev, FFmpeg dev ...).
if ! command -v cmake >/dev/null || ! command -v ninja >/dev/null || ! pkg-config --exists smbclient libssh 2>/dev/null; then
  "$NT_ROOT/tools/pool/setup.sh" || { echo "[nettest] tools/pool/setup.sh failed" >&2; exit 2; }
fi
"$HERE/setup.sh" || { echo "[nettest] setup failed" >&2; exit 2; }

if ((build)); then
  step "build"
  if [[ -f "$NT_BUILD/CMakeCache.txt" ]]; then
    cmake -S "$NT_ROOT" -B "$NT_BUILD" -DPIXELVR_BUILD_TOOLS=ON >/dev/null &&
      cmake --build "$NT_BUILD" --target net_test || { echo "[nettest] build failed" >&2; exit 2; }
  else
    "$NT_ROOT/tools/pool/build.sh" || { echo "[nettest] build failed" >&2; exit 2; }
  fi
fi
[[ -x "$NT_BUILD/bin/net_test" ]] || { echo "[nettest] $NT_BUILD/bin/net_test is missing" >&2; exit 2; }

cleanup() { if ((keep)); then nt_log "servers left running (servers.sh stop to end them)"; else "$HERE/servers.sh" stop || true; fi; }
trap cleanup EXIT

step "servers and test tree"
"$HERE/servers.sh" start || { echo "[nettest] servers did not start" >&2; exit 2; }
"$HERE/make_tree.sh" || { echo "[nettest] test tree failed" >&2; exit 2; }

step "net_test"
# (A hang anywhere ends the run after NT_TIMEOUT seconds: exit code 124.)
timeout "${NT_TIMEOUT:-1800}" "$NT_BUILD/bin/net_test" --conf "$NT_DIR/conf/nettest.conf" "${pass[@]}"
rc=$?
echo
echo "[nettest] done in $((SECONDS - start)) s, exit code $rc (player log of the run: $NT_DIR/player-default.log)"
exit $rc
