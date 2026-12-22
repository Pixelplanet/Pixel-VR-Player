#!/usr/bin/env bash
# The engine's hardware paths and its recovery from a decoder that stops answering, on tools/fake_v4l2.cpp
# (no headset, no real decoder touched). Needs the ffmpeg CLI and an FFmpeg with third_party/ffmpeg/wait-8.0.patch
# for the "deaf" cases.
#
#   tools/fake_v4l2_test.sh <build dir> [work dir]
#
# The first case is the proof of the hang: PIXELVR_V4L2_MAX_WAIT=0 is stock FFmpeg's unlimited wait, and close()
# must fail to return. It runs only when the FFmpeg in use has the option.
set -uo pipefail

build="$(cd "$1" && pwd)"
work="${2:-$(mktemp -d)}"
mkdir -p "$work"
test_bin="$build/bin/frame_step_test"
fake="$build/bin/libfake_v4l2.so"
fails=0

# On a machine with a real decoder a preload that did not take would open that one again and again.
if [[ ! -f "$fake" || "$(LD_PRELOAD="$fake" ls /dev 2>/dev/null)" != "video0" ]]; then
    echo "FAIL  $fake does not load: nothing run"
    exit 1
fi

env -u LD_LIBRARY_PATH ffmpeg -nostdin -v error -y -f lavfi -i testsrc2=size=640x352:rate=30 -f lavfi -i sine=frequency=440:sample_rate=48000 -t 12 \
    -pix_fmt yuv420p -c:v libx264 -preset ultrafast -crf 28 -g 60 -bf 3 -sc_threshold 0 -threads 2 -c:a aac "$work/h264.mp4" || exit 1
env -u LD_LIBRARY_PATH ffmpeg -nostdin -v error -y -i "$work/h264.mp4" -an -c copy "$work/silent.mp4" || exit 1
env -u LD_LIBRARY_PATH ffmpeg -nostdin -v error -y -f lavfi -i testsrc2=size=640x352:rate=30 -t 8 -pix_fmt yuv420p \
    -c:v libx264 -preset ultrafast -crf 28 -g 1000 -bf 2 -sc_threshold 0 -threads 2 "$work/onekey.mp4" || exit 1

# name, expected exit code, faults, environment, arguments
run() {
    local name="$1" want="$2" faults="$3" env="$4"
    shift 4
    local rc=0
    # shellcheck disable=SC2086
    env $env FAKE_V4L2_LOG=1 FAKE_V4L2_FAULTS="$faults" LD_PRELOAD="$fake" timeout 170 "$test_bin" "$@" >"$work/$name.log" 2>&1 || rc=$?
    if [[ $rc -eq $want ]]; then
        echo "ok    $name (exit $rc)"
    else
        echo "FAIL  $name: exit $rc, wanted $want"
        tail -n 25 "$work/$name.log" | sed 's/^/      /'
        return 1
    fi
}
start() { ( run "$@" ) & pids+=($!); }
finish() {
    for p in "${pids[@]}"; do wait "$p" || fails=$((fails + 1)); done
    pids=()
}
pids=()

# The fake decoder itself: everything exact without faults, copied and zero-copy.
start plain 0 "" "A=1" "$work/h264.mp4" 8 8 --hw --checksum --edges --mixed 11
start zerocopy 0 "" "PIXELVR_DRM_PRIME=1" "$work/h264.mp4" 8 8 --hw --edges --mixed 12
start cancel 0 "" "A=1" "$work/h264.mp4" 0 60 --cancel 1 --checksum
start cancel_zerocopy 0 "" "PIXELVR_DRM_PRIME=1" "$work/h264.mp4" 0 60 --cancel 2
finish
if [[ -n "${HAVE_MAX_WAIT:-}" ]]; then
    # Stock behaviour: the thread never comes back.
    start hang_stock 3 "2:deaf" "PIXELVR_V4L2_MAX_WAIT=0" "$work/h264.mp4" 0 1 --cancel 5 --limit 8000
    # The same with the bounded wait: every 3rd / 4th session dead from the start, or after some packets.
    start deaf 0 "%3:deaf" "A=1" "$work/h264.mp4" 0 8 --cancel 5 --checksum
    start deaf_zerocopy 0 "%3:deaf" "PIXELVR_DRM_PRIME=1" "$work/h264.mp4" 0 8 --cancel 6
    start deaf_later 0 "%4:deaf@9" "A=1" "$work/h264.mp4" 0 8 --cancel 7 --limit 7000
    start nodrain 0 "*:nodrain" "A=1" "$work/onekey.mp4" 0 12 --cancel 8
    finish
fi
# Sessions that take packets and give no picture.
start silent 0 "%3:silent" "A=1" "$work/h264.mp4" 0 10 --cancel 9 --checksum
start silent_zerocopy 0 "%3:silent" "PIXELVR_DRM_PRIME=1" "$work/h264.mp4" 0 10 --cancel 10
start once 0 "%3:once" "A=1" "$work/h264.mp4" 0 10 --cancel 11 --checksum
start mute 0 "%4:mute" "A=1" "$work/h264.mp4" 0 10 --cancel 12 --checksum
finish
start onekey 0 "%3:silent" "A=1" "$work/onekey.mp4" 0 10 --cancel 13
start onekey_once 0 "%3:once" "A=1" "$work/onekey.mp4" 0 10 --cancel 14
start no_audio 0 "%3:silent" "A=1" "$work/silent.mp4" 0 10 --cancel 15
finish

# A guard's own reopen keeps the 1.5 s between two hardware opens, and each recovery is one line, no names.
if grep -hE "h264|onekey|silent\.mp4" "$work"/*.log | grep -q "gives no picture"; then
    echo "FAIL  a recovery line names the file"
    fails=$((fails + 1))
fi
echo "recoveries: $(cat "$work"/*.log | grep -c 'gives no picture')," \
     "breaker trips: $(cat "$work"/*.log | grep -c 'video decoder stopped')"
[[ $fails -eq 0 ]] && echo "ALL OK" || echo "$fails FAILED"
exit $((fails > 0))
