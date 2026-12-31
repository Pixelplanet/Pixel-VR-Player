#!/usr/bin/env bash
# One command for the network tests: installs what is missing, builds net_test, starts the private
# servers, makes the test tree, runs net_test and stops the servers again.
#   tools/nettest/run.sh [--keep] [--no-build] [net_test options]
#     --keep       leave the servers running afterwards (to poke at them: servers.sh status)
#     --no-build   do not run cmake (use the net_test that is already built)
#     --asan       build (build-pool-asan, first time ~3 min) and run with AddressSanitizer + UBSan
#     --tsan       the same with ThreadSanitizer (build-pool-tsan; 5-10 times slower)
#   net_test options (see net_test.cpp): --only login,list,sort,play,download,dlfiles,robust,thumbs,pictures,movies,turn,links,delete,logs
#                                        --targets smb-guest,smb-secure,smb-locked,sftp,dav
# Exit code: 0 = no check failed; otherwise the number of failed checks (2 = could not run at all).
set -uo pipefail
source "$(dirname "$0")/common.sh"
HERE="$NT_ROOT/tools/nettest"

keep=0; build=1; san=""; pass=()
for a in "$@"; do
  case "$a" in
    --keep) keep=1 ;;
    --no-build) build=0 ;;
    --asan) san=asan ;;
    --tsan) san=tsan ;;
    *) pass+=("$a") ;;
  esac
done
sanflags=""
case "$san" in
  asan) sanflags="-fsanitize=address,undefined"
        # (Samba and FFmpeg leave things allocated at exit: leak reports are not about the player.)
        export ASAN_OPTIONS="${ASAN_OPTIONS:-detect_leaks=0}" UBSAN_OPTIONS="${UBSAN_OPTIONS:-print_stacktrace=1}" ;;
  tsan) sanflags="-fsanitize=thread"
        export TSAN_OPTIONS="${TSAN_OPTIONS:-second_deadlock_stack=1 suppressions=$NT_ROOT/tools/nettest/tsan.supp}" ;;
esac
[[ -n "$san" ]] && NT_BUILD="$NT_ROOT/build-pool-$san"

start=$SECONDS
step() { printf '\n[nettest] == %s ==\n' "$*"; }

step "setup"
# The player's own build dependencies first (cmake, ninja, libsmbclient-dev, libssh-dev, FFmpeg dev ...).
if ! command -v cmake >/dev/null || ! command -v ninja >/dev/null || ! pkg-config --exists smbclient libssh 2>/dev/null; then
  "$NT_ROOT/tools/pool/setup.sh" || { echo "[nettest] tools/pool/setup.sh failed" >&2; exit 100; }
fi
"$HERE/setup.sh" || { echo "[nettest] setup failed" >&2; exit 100; }

if ((build)); then
  step "build"
  if [[ -n "$san" ]]; then
    [[ -f "$NT_BUILD/CMakeCache.txt" ]] || cmake -S "$NT_ROOT" -B "$NT_BUILD" -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo \
      -DPIXELVR_BUILD_TOOLS=ON -DCMAKE_CXX_FLAGS="$sanflags -fno-omit-frame-pointer" -DCMAKE_EXE_LINKER_FLAGS="$sanflags" >/dev/null &&
      cmake --build "$NT_BUILD" --target net_test || { echo "[nettest] sanitizer build failed" >&2; exit 100; }
  elif [[ -f "$NT_BUILD/CMakeCache.txt" ]]; then
    cmake -S "$NT_ROOT" -B "$NT_BUILD" -DPIXELVR_BUILD_TOOLS=ON >/dev/null &&
      cmake --build "$NT_BUILD" --target net_test || { echo "[nettest] build failed" >&2; exit 100; }
  else
    "$NT_ROOT/tools/pool/build.sh" || { echo "[nettest] build failed" >&2; exit 100; }
  fi
fi
[[ -x "$NT_BUILD/bin/net_test" ]] || { echo "[nettest] $NT_BUILD/bin/net_test is missing" >&2; exit 100; }

cleanup() { if ((keep)); then nt_log "servers left running (servers.sh stop to end them)"; else "$HERE/servers.sh" stop || true; fi; }
trap cleanup EXIT

step "servers and test tree"
"$HERE/servers.sh" start || { echo "[nettest] servers did not start" >&2; exit 100; }
"$HERE/make_tree.sh" || { echo "[nettest] test tree failed" >&2; exit 100; }

step "net_test"
# (A hang anywhere ends the run after NT_TIMEOUT seconds: exit code 124.)
timeout "${NT_TIMEOUT:-1800}" "$NT_BUILD/bin/net_test" --conf "$NT_DIR/conf/nettest.conf" "${pass[@]}"
rc=$?
# A crash or sanitizer stop ends net_test before its summary: show what the player's log says.
if ((rc != 0)) && grep -q -E "Sanitizer|runtime error:" "$NT_DIR/player-default.log" 2>/dev/null; then
  echo "[nettest] sanitizer report in the player log:"
  grep -m1 -A25 -E "Sanitizer|runtime error:" "$NT_DIR/player-default.log"
fi
echo
echo "[nettest] done in $((SECONDS - start)) s, exit code $rc (player log of the run: $NT_DIR/player-default.log)"
exit $rc
