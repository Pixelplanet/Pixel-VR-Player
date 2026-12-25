#!/usr/bin/env bash
# Run the test programs (tools/*_test.cpp) in parallel and print a summary table.
#
#   tools/pool/test.sh                 # --full: every program and mode (the default)
#   tools/pool/test.sh --quick         # the fast subset, for after every small change (under ~60 s on 6 cores, no build)
#   tools/pool/test.sh --only NAME...  # just these programs (names as in the table below)
#   tools/pool/test.sh --jobs N        # cores to use (default: nproc)
#   tools/pool/test.sh --build         # build first (tools/pool/build.sh -DPIXELVR_ENABLE_DEPTH3D=ON)
#   tools/pool/test.sh --keep         # keep the scratch dirs even when everything passed
#
# Every program gets its own empty scratch HOME / XDG_CONFIG_HOME / XDG_CACHE_HOME / XDG_DATA_HOME
# under the run dir (never the real ones) and PULSE_SERVER=unix:/nonexistent. Independent programs
# run in parallel, never more than the cores allow: a program costs 1 core, a program that renders
# with software Vulkan (music_shimmer_test, slide_change_test) costs 2, and music_test runs in its
# own lane with a core of headroom because its timing checks ("... are cheap", under 1 ms) must not
# see a loaded machine.
#
# The exit code is not 0 if any program failed, crashed, timed out, ran 0 checks, or skipped
# something it does not skip in this sandbox today (the "skips" column below).
#
# What runs only in --full (not in --quick): the music_shimmer_test modes except --pictures,
# slide_change_test, and music_test's real-time gapless splice (music_test --quick skips that one
# section; the pure-logic gapless plan checks still run). See tools/pool/README.md for when to use
# which.
set -u
cd "$(dirname "$0")/../.."
REPO=$PWD
BIN=${PIXELVR_TEST_BIN:-$REPO/build-pool/bin}

QUICK=0; ONLY=(); JOBS=$(nproc); DO_BUILD=0; KEEP=0
while [[ $# -gt 0 ]]; do
  case $1 in
    --quick) QUICK=1;;
    --full) QUICK=0;;
    --only) shift; while [[ $# -gt 0 && $1 != --* ]]; do ONLY+=("$1"); shift; done; continue;;
    --jobs) JOBS=$2; shift;;
    --build) DO_BUILD=1;;
    --keep) KEEP=1;;
    *) echo "test.sh: unknown argument $1" >&2; exit 2;;
  esac
  shift
done

if [[ $DO_BUILD == 1 ]]; then
  tools/pool/build.sh -DPIXELVR_ENABLE_DEPTH3D=ON || exit 1
fi
[[ -d $BIN ]] || { echo "test.sh: no $BIN - run tools/pool/build.sh -DPIXELVR_ENABLE_DEPTH3D=ON first" >&2; exit 2; }

RUN=$(mktemp -d "${TMPDIR:-/tmp}/pixelvr-tests.XXXXXX")
cleanup() { [[ $KEEP == 0 && $BAD == 0 ]] && rm -rf "$RUN"; }
trap cleanup EXIT

trim() { local s=$1; s="${s#"${s%%[![:space:]]*}"}"; s="${s%"${s##*[![:space:]]}"}"; echo "$s"; }

# name | lane | quick | hint s | timeout s | cost in cores | min checks | skips expected here | command ({W} = its scratch work dir)
# lane: pool = runs with the others; solo = never two solo jobs at once, and the pool keeps a core
#       of headroom while one runs (its timing checks must not see a loaded machine).
# hint: expected seconds, only used to start the long jobs first.
MUSIC_CMD="$BIN/music_test {W}"
MUSIC_SKIPS=1
[[ $QUICK == 1 ]] && MUSIC_CMD="$BIN/music_test {W} --quick" && MUSIC_SKIPS=2
JOBS_TABLE=$(cat <<EOF
index    | pool | 1 | 7   | 300  | 1 | 1 | 1 | $BIN/music_index_test {W}
policy   | pool | 1 | 1   | 120  | 1 | 1 | 0 | $BIN/decoder_policy_test
repeat   | pool | 1 | 1   | 120  | 1 | 1 | 0 | $BIN/frame_step_repeat_test
color    | pool | 1 | 2   | 120  | 1 | 1 | 0 | $BIN/ui_color_test
pass     | pool | 1 | 1   | 120  | 1 | 1 | 0 | $BIN/passthrough_test
redact   | pool | 1 | 1   | 120  | 1 | 1 | 0 | $BIN/log_redact_test
depth    | pool | 1 | 3   | 300  | 1 | 1 | 0 | $BIN/depth3d_test --self-test
subs     | pool | 1 | 1   | 120  | 1 | 1 | 0 | $BIN/subtitle_pick_test
login    | pool | 1 | 1   | 120  | 1 | 1 | 0 | $BIN/smb_login_test {W} write && $BIN/smb_login_test {W} read
mdns     | pool | 1 | 1   | 120  | 1 | 1 | 0 | $BIN/mdns_test
power    | pool | 1 | 6   | 120  | 1 | 1 | 0 | $BIN/power_monitor_test
music    | solo | 1 | 66  | 900  | 1 | 1 | $MUSIC_SKIPS | $MUSIC_CMD
library  | pool | 1 | 12  | 600  | 1 | 1 | 0 | $BIN/music_library_test {W}
picture  | pool | 1 | 29  | 900  | 1 | 1 | 0 | $BIN/picture_test {W}
shimpics | pool | 1 | 14  | 900  | 2 | 1 | 0 | $BIN/music_shimmer_test --pictures {W}
shimcheck| pool | 0 | 50  | 900  | 2 | 1 | 0 | $BIN/music_shimmer_test --check
shimbar  | pool | 0 | 40  | 900  | 2 | 1 | 0 | $BIN/music_shimmer_test --bar {W}
shimdock | pool | 0 | 40  | 900  | 2 | 1 | 0 | $BIN/music_shimmer_test --dock {W}
shimhub  | pool | 0 | 30  | 900  | 2 | 1 | 0 | $BIN/music_shimmer_test --hub {W}
slide    | pool | 0 | 95  | 1500 | 2 | 1 | 0 | $BIN/slide_change_test {W}
shimlib  | pool | 0 | 70  | 900  | 2 | 1 | 0 | $BIN/music_shimmer_test --library {W}
fileops  | pool | 1 | 2   | 120  | 1 | 39 | 0 | $BIN/fileops_test {W}
vault    | pool | 1 | 3   | 300  | 1 | 16 | 0 | command -v ffmpeg >/dev/null || exit 77; ffmpeg -loglevel error -y -f lavfi -i testsrc=size=320x180:rate=24:duration=5 -f lavfi -i sine=duration=5 -c:v libx264 -c:a aac {W}/clip.mp4 && $BIN/vault_crypto_test {W}/clip.mp4 {W}
subsrc   | pool | 1 | 2   | 300  | 1 | 8 | 0 | command -v ffmpeg >/dev/null || exit 77; tools/pool/subtitle_check.sh
shimstats| pool | 0 | 18  | 900  | 2 | 27 | 0 | $BIN/music_shimmer_test --stats {W}
shimhead | pool | 0 | 62  | 900  | 2 | 18 | 0 | $BIN/music_shimmer_test --headers {W}
shimlook | pool | 0 | 48  | 900  | 2 | 73 | 0 | $BIN/music_shimmer_test --lookaround {W}
EOF
)

# ---- select jobs -------------------------------------------------------------------
SELECT=()
while IFS='|' read -r name lane quick hint timeout cost minchecks skips cmd; do
  name=$(trim "$name"); [[ -z $name ]] && continue
  lane=$(trim "$lane"); quick=$(trim "$quick"); hint=$(trim "$hint"); timeout=$(trim "$timeout")
  cost=$(trim "$cost"); minchecks=$(trim "$minchecks"); skips=$(trim "$skips"); cmd=$(trim "$cmd")
  [[ $QUICK == 1 && $quick == 0 ]] && continue
  if [[ ${#ONLY[@]} -gt 0 ]]; then
    found=0
    for o in "${ONLY[@]}"; do [[ $o == "$name" ]] && found=1; done
    [[ $found == 0 ]] && continue
  fi
  SELECT+=("$name|$lane|$hint|$timeout|$cost|$minchecks|$skips|$cmd")
done <<< "$JOBS_TABLE"
[[ ${#SELECT[@]} -gt 0 ]] || { echo "test.sh: no programs selected" >&2; exit 2; }
for o in ${ONLY[@]+"${ONLY[@]}"}; do
  grep -qE "^$o *\|" <<< "$JOBS_TABLE" || { echo "test.sh: no such program: $o" >&2; exit 2; }
done

# ---- run one job --------------------------------------------------------------------
run_job() { # name timeout cmd
  local name=$1 timeout=$2 cmd=$3
  local d=$RUN/$name
  mkdir -p "$d/home/.config" "$d/home/.cache" "$d/home/.local/share" "$d/w"
  cmd=${cmd//\{W\}/$d/w}
  local t0=$SECONDS
  ( export HOME=$d/home XDG_CONFIG_HOME=$d/home/.config XDG_CACHE_HOME=$d/home/.cache \
           XDG_DATA_HOME=$d/home/.local/share PULSE_SERVER=unix:/nonexistent
    cd "$REPO"
    timeout "$timeout" bash -c "$cmd" > "$d/log" 2>&1
    echo $? > "$d/rc" )
  echo "$((SECONDS - t0))" > "$d/seconds"
}

# ---- schedule: work-conserving pool with core costs; solo jobs never overlap each other ----
declare -A RUNNING=() LANE=() COST=()
solo_running=0
BAD=0
reap() {
  local n
  for n in "${!RUNNING[@]}"; do
    if [[ -f $RUN/$n/rc && -f $RUN/$n/seconds ]]; then
      [[ ${LANE[$n]} == solo ]] && solo_running=$((solo_running - 1))
      unset 'RUNNING[$n]'
    fi
  done
}
pool_used() { local s=0 n; for n in "${!RUNNING[@]}"; do [[ ${LANE[$n]} == pool ]] && s=$((s + COST[$n])); done; echo $s; }
solo_used() { local s=0 n; for n in "${!RUNNING[@]}"; do [[ ${LANE[$n]} == solo ]] && s=$((s + COST[$n])); done; echo $s; }

for e in "${SELECT[@]}"; do
  IFS='|' read -r name lane hint timeout cost minchecks skips cmd <<< "$e"
  LANE[$name]=$lane; COST[$name]=$cost
done

# longest hint first, so the long rendering jobs start early and the short ones fill the gaps
mapfile -t ORDER < <(printf '%s\n' "${SELECT[@]}" | sort -t'|' -k3,3nr -k1,1)
for e in "${ORDER[@]}"; do
  IFS='|' read -r name lane hint timeout cost minchecks skips cmd <<< "$e"
  while :; do
    reap
    if [[ $lane == solo ]]; then
      [[ $solo_running == 0 ]] && break
    else
      # while a solo job runs the pool keeps one core of headroom for its timing checks
      budget=$((JOBS - $(solo_used) - (solo_running > 0 ? 1 : 0)))
      [[ $(pool_used) -le $((budget - cost)) ]] && break
    fi
    [[ ${#RUNNING[@]} -eq 0 ]] && break
    wait -n 2>/dev/null
  done
  run_job "$name" "$timeout" "$cmd" &
  RUNNING[$name]=$cost
  [[ $lane == solo ]] && solo_running=$((solo_running + 1))
done
wait

# ---- parse and report ---------------------------------------------------------------
# echoes "checks failed skipped" for a log
parse_log() { # log
  local log=$1 line checks failed skipped
  line=$(grep -aE '^[0-9]+ checks, [0-9]+ failed' "$log" | tail -n 1)
  if [[ -n $line ]]; then
    checks=$(echo "$line" | sed -E 's/^([0-9]+) checks, ([0-9]+) failed.*/\1/')
    failed=$(echo "$line" | sed -E 's/^([0-9]+) checks, ([0-9]+) failed.*/\2/')
    if [[ $line == *skipped* ]]; then
      skipped=$(echo "$line" | sed -E 's/.*failed, ([0-9]+) skipped.*/\1/')
    else
      skipped=0
    fi
    echo "$checks $failed $skipped"; return
  fi
  # no summary line: count the ok-lines of the program's own format
  checks=$(grep -acE '^ok |^  \[ok\]|^PASS |^SELFTEST .*OK' "$log")
  failed=$(grep -acE '(^|[^A-Za-z])FAIL(ED|URES)?([^A-Za-z]|$)' "$log")
  echo "$checks $failed 0"
}

printf '%-10s %4s %8s %8s %7s %8s\n' program exit seconds checks failed skipped
for e in "${SELECT[@]}"; do
  IFS='|' read -r name lane hint timeout cost minchecks skips cmd <<< "$e"
  d=$RUN/$name
  rc=$(cat "$d/rc" 2>/dev/null || echo 127)
  secs=$(cat "$d/seconds" 2>/dev/null || echo 0)
  read -r checks failed skipped <<< "$(parse_log "$d/log")"
  problem=""
  [[ $rc == 124 ]] && problem="timed out after ${timeout}s"
  [[ $rc == 77 ]] && problem="skipped (no Vulkan device / ffmpeg CLI in this sandbox)"
  [[ $rc != 0 && -z $problem ]] && problem="exit $rc"
  [[ $failed != 0 ]] && problem="$problem; $failed failed check(s)"
  [[ $checks -lt $minchecks ]] && problem="$problem; ran $checks checks"
  [[ $skipped -gt $skips ]] && problem="$problem; $skipped skipped (expected $skips here)"
  printf '%-10s %4s %8s %8s %7s %8s\n' "$name" "$rc" "$secs" "$checks" "$failed" "$skipped"
  if [[ -n $problem ]]; then
    BAD=$((BAD + 1))
    echo "  ^ $name: $problem"
    grep -aE '(^|[^A-Za-z])FAIL(ED|URES)?([^A-Za-z]|$)' "$d/log" | head -8 | cut -c1-200 | sed 's/^/    /'
    tail -n 3 "$d/log" | cut -c1-200 | sed 's/^/    /'
  fi
done
echo
if [[ $BAD == 0 ]]; then
  echo "all ${#SELECT[@]} programs passed"
  [[ $KEEP == 1 ]] && echo "scratch kept in $RUN"
else
  echo "$BAD of ${#SELECT[@]} programs with a problem; logs in $RUN"
fi
exit $((BAD > 0))
