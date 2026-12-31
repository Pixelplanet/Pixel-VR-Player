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
# under a fresh run dir (never the real ones) and PULSE_SERVER=unix:/nonexistent. Independent programs
# run in parallel, never more than the cores and memory allow: a program costs 1 core, a program that
# renders with software Vulkan (music_shimmer_test, slide_change_test) costs 2, and each program also
# carries its measured peak memory, which may not exceed three quarters of the machine's RAM in total.
#
# Lanes: "solo" programs (music_test, picture_test) contain wall-clock checks ("... are cheap", under
# 1 ms; "returns at once", under 50 ms) that must not see a loaded machine. A solo program never runs
# next to a rendering (cost 2) program - while any solo job runs, the pool starts no rendering program
# and keeps one core of headroom. Solo jobs may share the lane with each other when they fit with that
# headroom (the old hand-run script ran music_test and picture_test in the same wave); light pool
# programs may join them within the headroom. Everything else is "pool".
#
# Ctrl-C / SIGTERM also stops the running programs (each is killed with its whole process tree) and
# keeps the run dir for inspection; the exit code is 130 then.
#
# The exit code is not 0 if any program failed, crashed, timed out, ran 0 checks, or skipped
# something it does not skip in this sandbox today (the "skips" column below).
#
# What runs only in --full (not in --quick): the music_shimmer_test modes except --pictures,
# slide_change_test, and music_test's real-time gapless splice (music_test --quick skips that one
# section; the pure-logic gapless plan checks still run). See tools/pool/README.md for when to use which.
set -u
cd "$(dirname "$0")/../.."
REPO=$PWD
BIN=${PIXELVR_TEST_BIN:-$REPO/build-pool/bin}
export PIXELVR_TEST_BIN="$BIN"

# Started as a background job, a shell inherits SIGINT/SIGQUIT ignored, and POSIX forbids trapping
# a signal that was ignored at shell entry - the trap below could then never fire. Re-exec once
# with the default dispositions restored, so both a terminal Ctrl-C and "kill -INT <pid>" work.
if [[ ${PIXELVR_TEST_REEXEC:-0} == 0 ]] && env --default-signal=INT true 2>/dev/null; then
  sigign=$(awk '/^SigIgn/{print $2}' /proc/self/status)
  if (( (16#$sigign & 0x6) != 0 )); then
    PIXELVR_TEST_REEXEC=1 exec env --default-signal=INT --default-signal=QUIT "$0" "$@"
  fi
fi

QUICK=0; ONLY=(); JOBS=$(nproc); DO_BUILD=0; KEEP=0; BAD=0
while [[ $# -gt 0 ]]; do
  case $1 in
    --quick) QUICK=1;;
    --full) QUICK=0;;
    --only) shift; n0=${#ONLY[@]}
            while [[ $# -gt 0 && $1 != --* ]]; do ONLY+=("$1"); shift; done
            [[ ${#ONLY[@]} -gt $n0 ]] || { echo "test.sh: --only needs at least one program name" >&2; exit 2; }
            continue;;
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

trim() { local s=$1; s="${s#"${s%%[![:space:]]*}"}"; s="${s%"${s##*[![:space:]]}"}"; echo "$s"; }

# name | lane | quick | hint s | timeout s | cost in cores | peak mem MB | min checks | skips expected here | command ({W} = its scratch work dir)
# lane: pool = runs with the others; solo = wall-clock checks inside, see the header: never next to
#       a cost-2 program, one core of headroom kept while one runs.
# hint: expected seconds, only used to start the long jobs first (solo jobs always go first).
# mem: measured peak RSS in this sandbox, rounded up; the sum over running programs may not exceed
#      three quarters of the RAM (see MEM_BUDGET below).
MUSIC_CMD="$BIN/music_test {W}"
MUSIC_SKIPS=1
[[ $QUICK == 1 ]] && MUSIC_CMD="$BIN/music_test {W} --quick" && MUSIC_SKIPS=2
JOBS_TABLE=$(cat <<EOF
index    | pool | 1 | 7   | 300  | 1 | 100 | 1 | 1 | $BIN/music_index_test {W}
policy   | pool | 1 | 1   | 120  | 1 | 50 | 1 | 0 | $BIN/decoder_policy_test
deint    | pool | 0 | 140 | 420  | 1 | 1000 | 300 | 0 | command -v ffmpeg >/dev/null || exit 77; tools/pool/deinterlace_check.sh {W}
repeat   | pool | 1 | 1   | 120  | 1 | 50 | 1 | 0 | $BIN/frame_step_repeat_test
color    | pool | 1 | 2   | 120  | 1 | 100 | 1 | 0 | $BIN/ui_color_test
hdr      | pool | 1 | 4   | 120  | 1 | 200 | 300 | 0 | $BIN/hdr_test {W}
hdrrender| pool | 0 | 10  | 600  | 2 | 400 | 15 | 0 | $BIN/hdr_render_test {W}
pass     | pool | 1 | 1   | 120  | 1 | 50 | 1 | 0 | $BIN/passthrough_test
redact   | pool | 1 | 1   | 120  | 1 | 50 | 1 | 0 | $BIN/log_redact_test
depth    | pool | 1 | 3   | 300  | 1 | 100 | 1 | 0 | $BIN/depth3d_test --self-test
subs     | pool | 1 | 1   | 120  | 1 | 50 | 1 | 0 | $BIN/subtitle_pick_test
login    | pool | 1 | 1   | 120  | 1 | 50 | 1 | 0 | $BIN/smb_login_test {W} write && $BIN/smb_login_test {W} read
mdns     | pool | 1 | 1   | 120  | 1 | 50 | 1 | 0 | $BIN/mdns_test
power    | pool | 1 | 6   | 120  | 1 | 50 | 1 | 0 | $BIN/power_monitor_test
readahead| pool | 1 | 35  | 300  | 1 | 600 | 40 | 0 | $BIN/read_ahead_test
fileops  | pool | 1 | 2   | 120  | 1 | 100 | 39 | 0 | $BIN/fileops_test {W}
folderprefs| pool | 1 | 3 | 120  | 1 | 100 | 40 | 0 | $BIN/folder_prefs_test {W} write && $BIN/folder_prefs_test {W} read && $BIN/folder_prefs_test {W}/main
vault    | pool | 1 | 3   | 300  | 1 | 100 | 16 | 0 | command -v ffmpeg >/dev/null || exit 77; ffmpeg -loglevel error -y -f lavfi -i testsrc=size=320x180:rate=24:duration=5 -f lavfi -i sine=duration=5 -c:v libx264 -c:a aac {W}/clip.mp4 && $BIN/vault_crypto_test {W}/clip.mp4 {W}
subsrc   | pool | 1 | 2   | 300  | 1 | 150 | 8 | 0 | command -v ffmpeg >/dev/null || exit 77; tools/pool/subtitle_check.sh
music    | solo | 1 | 66  | 900  | 1 | 150 | 1 | $MUSIC_SKIPS | $MUSIC_CMD
library  | pool | 1 | 12  | 600  | 1 | 100 | 1 | 0 | $BIN/music_library_test {W}
picture  | solo | 1 | 29  | 900  | 1 | 400 | 1 | 0 | $BIN/picture_test {W}
shimpics | pool | 1 | 14  | 900  | 2 | 1200 | 1 | 0 | $BIN/music_shimmer_test --pictures {W}
shimstats| pool | 0 | 18  | 900  | 2 | 650 | 27 | 0 | $BIN/music_shimmer_test --stats {W}
shimcheck| pool | 0 | 50  | 900  | 2 | 950 | 1 | 0 | $BIN/music_shimmer_test --check
shimbar  | pool | 0 | 40  | 900  | 2 | 550 | 1 | 0 | $BIN/music_shimmer_test --bar {W}
shimdock | pool | 0 | 40  | 900  | 2 | 900 | 1 | 0 | $BIN/music_shimmer_test --dock {W}
shimhub  | pool | 0 | 30  | 900  | 2 | 650 | 1 | 0 | $BIN/music_shimmer_test --hub {W}
shimhead | pool | 0 | 62  | 900  | 2 | 850 | 18 | 0 | $BIN/music_shimmer_test --headers {W}
shimlook | pool | 0 | 48  | 900  | 2 | 1300 | 73 | 0 | $BIN/music_shimmer_test --lookaround {W}
shimset  | pool | 0 | 40  | 900  | 2 | 650 | 48 | 0 | $BIN/music_shimmer_test --settings {W}
shimdl   | pool | 1 | 10  | 300  | 1 | 650 | 7 | 0 | $BIN/music_shimmer_test --downloads {W}
slide    | pool | 0 | 95  | 1500 | 2 | 800 | 1 | 0 | $BIN/slide_change_test {W}
shimlib  | pool | 0 | 70  | 900  | 2 | 650 | 1 | 0 | $BIN/music_shimmer_test --library {W}
shimfish | pool | 0 | 300 | 1500 | 2 | 900 | 100 | 0 | $BIN/music_shimmer_test --fisheye {W}
EOF
)

# ---- select jobs -------------------------------------------------------------------
SELECT=()
while IFS='|' read -r name lane quick hint timeout cost mem minchecks skips cmd; do
  name=$(trim "$name"); [[ -z $name ]] && continue
  lane=$(trim "$lane"); quick=$(trim "$quick"); hint=$(trim "$hint"); timeout=$(trim "$timeout")
  cost=$(trim "$cost"); mem=$(trim "$mem"); minchecks=$(trim "$minchecks"); skips=$(trim "$skips"); cmd=$(trim "$cmd")
  [[ $QUICK == 1 && $quick == 0 ]] && continue
  if [[ ${#ONLY[@]} -gt 0 ]]; then
    found=0
    for o in "${ONLY[@]}"; do [[ $o == "$name" ]] && found=1; done
    [[ $found == 0 ]] && continue
  fi
  SELECT+=("$name|$lane|$hint|$timeout|$cost|$mem|$minchecks|$skips|$cmd")
done <<< "$JOBS_TABLE"
for o in ${ONLY[@]+"${ONLY[@]}"}; do
  grep -qE "^$o *\|" <<< "$JOBS_TABLE" || { echo "test.sh: no such program: $o" >&2; exit 2; }
done
[[ ${#SELECT[@]} -gt 0 ]] || { echo "test.sh: no programs selected" >&2; exit 2; }

# ---- run dir, traps ------------------------------------------------------------------
RUN=$(mktemp -d "${TMPDIR:-/tmp}/pixelvr-tests.XXXXXX")
cleanup() { [[ $KEEP == 0 && $BAD == 0 ]] && rm -rf "$RUN"; }
trap cleanup EXIT

CHILD_PIDS=()
descendants() { # pid: echo all descendant pids, deepest first
  local p=$1 c
  for c in $(ps -o pid= --ppid "$p" 2>/dev/null); do
    descendants "$c"
    echo "$c"
  done
}
interrupt() {
  trap - INT TERM EXIT
  echo "test.sh: interrupted; killing the running test programs (scratch kept in $RUN)" >&2
  local pids="" p
  # snapshot first: once a parent dies its children are reparented and a later tree walk
  # would not find them any more
  for p in ${CHILD_PIDS[@]+"${CHILD_PIDS[@]}"}; do pids="$pids $(descendants "$p") $p"; done
  [[ -n ${pids// /} ]] && kill -TERM $pids 2>/dev/null
  sleep 2
  kill -KILL $pids 2>/dev/null
  exit 130
}
trap interrupt INT TERM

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

# ---- schedule: work-conserving, core + memory costs, solo lane kept away from load ----
declare -A RUNNING=() LANE=() COST=() MEM=()
solo_running=0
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
mem_used()  { local s=0 n; for n in "${!RUNNING[@]}"; do s=$((s + MEM[$n])); done; echo $s; }

MEM_TOTAL_MB=$(( $(grep MemTotal /proc/meminfo | awk '{print $2}') / 1024 ))
MEM_BUDGET=$(( MEM_TOTAL_MB * 3 / 4 ))   # leave a quarter of the RAM to the OS and this script

can_start() { # lane cost mem
  local lane=$1 cost=$2 mem=$3 n heavy=0 budget used
  [[ $(( $(mem_used) + mem )) -le $MEM_BUDGET ]] || return 1
  used=$(( $(pool_used) + $(solo_used) ))
  if [[ $lane == solo ]]; then
    for n in "${!RUNNING[@]}"; do [[ ${LANE[$n]} == pool && ${COST[$n]} -ge 2 ]] && heavy=1; done
    [[ $heavy == 0 ]] || return 1                       # never next to a rendering program
    [[ $used -le $((JOBS - cost - 1)) ]] || return 1     # fits with one core of headroom
  else
    [[ $solo_running == 0 || $cost -lt 2 ]] || return 1  # no rendering program next to a solo one
    budget=$((JOBS - $(solo_used) - (solo_running > 0 ? 1 : 0)))
    [[ $(pool_used) -le $((budget - cost)) ]] || return 1
  fi
  return 0
}

start_job() { # entry
  local e=$1 name lane hint timeout cost mem minchecks skips cmd
  IFS='|' read -r name lane hint timeout cost mem minchecks skips cmd <<< "$e"
  LANE[$name]=$lane; COST[$name]=$cost; MEM[$name]=$mem
  run_job "$name" "$timeout" "$cmd" &
  CHILD_PIDS+=($!)
  RUNNING[$name]=$cost
  [[ $lane == solo ]] && solo_running=$((solo_running + 1))
}

# solo jobs first, then longest hint first, so the long rendering jobs start early and the
# short ones fill the gaps
mapfile -t ORDER < <(printf '%s\n' "${SELECT[@]}" | sort -t'|' -k2,2r -k3,3nr -k1,1)
PENDING=("${ORDER[@]}")
while [[ ${#PENDING[@]} -gt 0 ]]; do
  reap
  started=0; LEFT=()
  for e in "${PENDING[@]}"; do
    IFS='|' read -r name lane hint timeout cost mem minchecks skips cmd <<< "$e"
    if can_start "$lane" "$cost" "$mem"; then start_job "$e"; started=1; else LEFT+=("$e"); fi
  done
  PENDING=("${LEFT[@]}")
  [[ ${#PENDING[@]} -eq 0 ]] && break
  if [[ $started == 0 && ${#RUNNING[@]} -eq 0 ]]; then
    # nothing fits (a program costs more than --jobs gives): run the first one alone, not a deadlock
    start_job "${PENDING[0]}"
    PENDING=("${PENDING[@]:1}")
    continue
  fi
  wait -n 2>/dev/null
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
  # no summary line: count the ok-lines of the program's own format (its own final
  # "ALL PASSED (n failures)" line is not a check)
  checks=$(grep -acE '^ok |^  \[ok\]|^PASS |^SELFTEST .*OK' "$log")
  failed=$(grep -avE '^(ALL PASSED|FAILED) \(' "$log" | grep -acE '(^|[^A-Za-z])FAIL(ED|URES)?([^A-Za-z]|$)')
  echo "$checks $failed 0"
}

printf '%-10s %4s %8s %8s %7s %8s\n' program exit seconds checks failed skipped
for e in "${SELECT[@]}"; do
  IFS='|' read -r name lane hint timeout cost mem minchecks skips cmd <<< "$e"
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
