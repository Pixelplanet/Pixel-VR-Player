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

# (Noise for sound and one subtitle line per second: frame_step_test --resume finds its place in both.)
for i in $(seq 0 19); do printf '%d\n00:00:%02d,000 --> 00:00:%02d,990\nline %d\n\n' $((i + 1)) "$i" "$i" "$i"; done >"$work/lines.srt"
clip() {
    local out="$1"; shift
    env -u LD_LIBRARY_PATH ffmpeg -nostdin -v error -y -f lavfi -i testsrc2=size=640x352:rate=30 \
        -f lavfi -i anoisesrc=color=pink:sample_rate=48000:amplitude=0.4:seed=5 -i "$work/lines.srt" -t 12 -pix_fmt yuv420p \
        "$@" -c:a aac -b:a 192k -c:s mov_text "$work/$out" || exit 1
}
clip h264.mp4 -c:v libx264 -preset ultrafast -crf 28 -g 60 -bf 3 -sc_threshold 0 -threads 2
clip hevc_cra.mp4 -c:v libx265 -preset ultrafast \
    -x265-params keyint=60:min-keyint=60:open-gop=1:bframes=4:scenecut=0:pools=2:log-level=error
clip long_av.mp4 -t 19.5 -c:v libx264 -preset ultrafast -crf 28 -g 300 -bf 3 -sc_threshold 0 -threads 2
env -u LD_LIBRARY_PATH ffmpeg -nostdin -v error -y -i "$work/h264.mp4" -an -c copy "$work/silent.mp4" || exit 1
# (Without B-frames: a back step over a keyframe ends right before it, with that keyframe in the session already.)
clip nob.mp4 -c:v libx264 -preset ultrafast -crf 28 -g 60 -bf 0 -sc_threshold 0 -threads 2
env -u LD_LIBRARY_PATH ffmpeg -nostdin -v error -y -f lavfi -i testsrc2=size=640x352:rate=30 -t 8 -pix_fmt yuv420p \
    -c:v libx264 -preset ultrafast -crf 28 -g 1000 -bf 2 -sc_threshold 0 -threads 2 "$work/onekey.mp4" || exit 1

env -u LD_LIBRARY_PATH ffmpeg -nostdin -v error -y -f lavfi -i testsrc2=size=640x352:rate=30 -t 24 -pix_fmt yuv420p \
    -c:v libx264 -preset ultrafast -crf 28 -g 330 -bf 3 -sc_threshold 0 -threads 2 "$work/long.mp4" || exit 1

# Interlaced H.264 in both field orders, the same picture progressive, and one interlaced file above
# 1920x1088: the decoder choice over the fake device, checked with decoder_policy_test at the end.
env -u LD_LIBRARY_PATH ffmpeg -nostdin -v error -y -f lavfi -i testsrc2=size=640x352:rate=25 -t 4 \
    -vf tinterlace=interleave_top,format=yuv420p -c:v libx264 -preset ultrafast -crf 23 -g 25 \
    -x264-params tff=1 "$work/interlaced_tff.mp4" || exit 1
env -u LD_LIBRARY_PATH ffmpeg -nostdin -v error -y -f lavfi -i testsrc2=size=640x352:rate=25 -t 4 \
    -vf tinterlace=interleave_bottom,format=yuv420p -c:v libx264 -preset ultrafast -crf 23 -g 25 \
    -x264-params bff=1 "$work/interlaced_bff.mp4" || exit 1
env -u LD_LIBRARY_PATH ffmpeg -nostdin -v error -y -f lavfi -i testsrc2=size=640x352:rate=25 -t 4 \
    -pix_fmt yuv420p -c:v libx264 -preset ultrafast -crf 23 -g 25 "$work/progressive.mp4" || exit 1
env -u LD_LIBRARY_PATH ffmpeg -nostdin -v error -y -f lavfi -i testsrc2=size=2560x1440:rate=25 -t 3 \
    -vf tinterlace=interleave_top,format=yuv420p -c:v libx264 -preset ultrafast -crf 23 -g 25 \
    -x264-params tff=1 "$work/interlaced_big.mp4" || exit 1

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
# Play after steps on the same session: next picture, sound, subtitles; and the seek it replaces.
start resume 0 "" "A=1" "$work/h264.mp4" 6 8 --resume --hw --checksum
start resume_zerocopy 0 "" "PIXELVR_DRM_PRIME=1" "$work/h264.mp4" 6 8 --resume --hw
start resume_off 0 "" "PIXELVR_STEP_RESUME=0" "$work/h264.mp4" 6 8 --resume --hw --checksum --expect-seek
finish
# The same over GOPs of 300 pictures, also with a stock so small that it is refilled all the time.
start resume_long 0 "" "A=1" "$work/long_av.mp4" 12 8 --resume --hw --checksum
start resume_long_small 0 "" "PIXELVR_STEP_STOCK_MB=9" "$work/long_av.mp4" 12 8 --resume --hw --checksum
finish
# The stock over GOPs of 330 pictures: copied by the CPU; with room for as many as an 8K clip has (24); off (nothing
# but the capture buffers, so steps wait). FAKE_VULKAN=1 (mesa-vulkan-drivers and an FFmpeg with the dma-buf patch
# are there): zero-copy, its copies made by a software Vulkan device.
start stock 0 "" "A=1" "$work/long.mp4" 21 120 --stock 51 --hw --checksum
start stock_small 0 "" "PIXELVR_STEP_STOCK_MB=9" "$work/long.mp4" 21 120 --stock 52 --hw --checksum
start stock_off 0 "" "PIXELVR_STEP_STOCK_MB=0" "$work/long.mp4" 21 40 --stock 53 --hw --checksum --max-wait 5000
start stock_buffers 0 "" "PIXELVR_DRM_PRIME=1 PIXELVR_STEP_COPY=0" "$work/long.mp4" 21 40 --stock 54 --hw --checksum --map --max-wait 5000
finish
# Two paused screens with memory for one stock.
start two 0 "" "PIXELVR_STEP_STOCK_MB=9" "$work/long.mp4" 21 60 --two --hw --checksum
finish
# Rests after steps over a keyframe, Play and Pause at once with a stock, and a step over a Play that is still starting.
start park 0 "" "A=1" "$work/nob.mp4" 0 1 --park --hw --checksum
start park_latency 0 "" "FAKE_V4L2_LATENCY_MS=8" "$work/nob.mp4" 0 1 --park --hw --checksum
start park_latency_b 0 "" "FAKE_V4L2_LATENCY_MS=8" "$work/h264.mp4" 0 1 --park --hw --checksum
start park_mp4 0 "" "A=1" "$work/h264.mp4" 0 1 --park --hw --checksum
start pause_over_zerocopy 0 "*:stall@1" "FAKE_V4L2_STALL_MS=150 PIXELVR_V4L2_MAX_WAIT=10 PIXELVR_DRM_PRIME=1 PIXELVR_STEP_COPY=0" "$work/h264.mp4" 0 1 --pause-over --hw
start pause_over 0 "*:stall@1" "FAKE_V4L2_STALL_MS=150 PIXELVR_V4L2_MAX_WAIT=10" "$work/h264.mp4" 0 1 --pause-over --hw
finish
# The dock's other buttons over a running step or refill.
start dock 0 "" "A=1" "$work/long.mp4" 0 40 --dock 61 --hw --checksum
start dock_small 0 "" "PIXELVR_STEP_STOCK_MB=9" "$work/long.mp4" 0 40 --dock 62 --hw --checksum
finish
if [[ -n "${FAKE_VULKAN:-}" ]]; then
    start stock_copies 0 "" "FAKE_UDMABUF=1 PIXELVR_DRM_PRIME=1 PIXELVR_STEP_COPY=software PIXELVR_STEP_STOCK_MB=9" "$work/long.mp4" 21 120 --stock 55 --hw --checksum --map --copies
    start two_copies 0 "" "FAKE_UDMABUF=1 PIXELVR_DRM_PRIME=1 PIXELVR_STEP_COPY=software PIXELVR_STEP_STOCK_MB=9" "$work/long.mp4" 21 60 --two --hw --checksum --map --copies
    start park_copies 0 "" "FAKE_UDMABUF=1 PIXELVR_DRM_PRIME=1 PIXELVR_STEP_COPY=software" "$work/nob.mp4" 0 1 --park --hw --checksum --map --copies
    start resume_copies 0 "" "FAKE_UDMABUF=1 PIXELVR_DRM_PRIME=1 PIXELVR_STEP_COPY=software PIXELVR_STEP_STOCK_MB=9" "$work/long_av.mp4" 12 8 --resume --hw
    finish
fi
# Open-GOP HEVC (CRA keyframes): jumps behind an end-of-sequence unit, without the RASL pictures.
start cra 0 "" "PIXELVR_STEP_HW_CRA=1" "$work/hevc_cra.mp4" 8 8 --hw --checksum --edges --mixed 21
start cra_resume 0 "" "PIXELVR_STEP_HW_CRA=1" "$work/hevc_cra.mp4" 6 8 --resume --hw --checksum
start cra_zerocopy 0 "" "PIXELVR_STEP_HW_CRA=1 PIXELVR_DRM_PRIME=1" "$work/hevc_cra.mp4" 8 8 --hw --edges --mixed 22
start cra_cancel 0 "" "PIXELVR_STEP_HW_CRA=1" "$work/hevc_cra.mp4" 0 40 --cancel 31 --hw --checksum --loose-seek
start cra_off 0 "" "PIXELVR_STEP_HW_CRA=0" "$work/hevc_cra.mp4" 8 8 --checksum --edges --mixed 23
finish
# Play (or Play and Pause at once) over a running backward scan: every picture after it, whatever was read and not sent at that moment.
start over 0 "" "A=1" "$work/h264.mp4" 0 20 --play-over 41 --checksum
start over_stall 0 "*:stall@45" "PIXELVR_V4L2_MAX_WAIT=10" "$work/h264.mp4" 0 24 --play-over 42 --checksum
start over_stall2 0 "*:stall@40" "PIXELVR_V4L2_MAX_WAIT=10" "$work/h264.mp4" 0 24 --play-over 43 --checksum
start over_stall_zerocopy 0 "*:stall@45" "PIXELVR_V4L2_MAX_WAIT=10 PIXELVR_DRM_PRIME=1" "$work/h264.mp4" 0 24 --play-over 44
start cancel_stall 0 "*:stall@30" "PIXELVR_V4L2_MAX_WAIT=10" "$work/h264.mp4" 0 40 --cancel 45 --checksum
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

# The decoder choice over the fake device (decoder_policy.hpp section 8): interlaced H.264 up to
# 1920x1088 goes to the software decoder, decided from the sequence parameters when the file is opened,
# so the hardware decoder is never opened for it - not even once to find out. decoder_policy_test prints
# the decoder that took the file and how often the hardware was opened. The progressive control and the
# interlaced file above 1920x1088 do open the fake device, which proves it was there to be opened.
policy_bin="$build/bin/decoder_policy_test"
if [[ -x "$policy_bin" ]]; then
    policy() {  # name, file, wanted decoder text, wanted hardware opens ("0" or "many")
        local name="$1" file="$2" want_codec="$3" want_opens="$4" rc=0 out="" opens="" ok=0
        out=$(env FAKE_V4L2_LOG=1 LD_PRELOAD="$fake" timeout 90 "$policy_bin" "$file" "$want_codec" 2>&1) || rc=$?
        opens=$(printf '%s\n' "$out" | sed -n 's/.*hardware opens \([0-9][0-9]*\).*/\1/p')
        if [[ $rc -eq 0 && -n "$opens" ]]; then
            [[ "$want_opens" == "0" && "$opens" == "0" ]] && ok=1
            [[ "$want_opens" == "many" && "$opens" -gt 0 ]] && ok=1
        fi
        if [[ $ok -eq 1 ]]; then
            echo "ok    $name (hardware opens $opens)"
        else
            echo "FAIL  $name: exit $rc, hardware opens ${opens:-none}, wanted $want_opens"
            printf '%s\n' "$out" | tail -n 25 | sed 's/^/      /'
            fails=$((fails + 1))
        fi
    }
    policy interlaced_tff "$work/interlaced_tff.mp4" "(sw)" 0
    policy interlaced_bff "$work/interlaced_bff.mp4" "(sw)" 0
    policy progressive_hw "$work/progressive.mp4" "v4l2m2m" many
    policy interlaced_big_hw "$work/interlaced_big.mp4" "v4l2m2m" many
else
    echo "skip  $policy_bin not built: the decoder choice over the fake device is not checked"
fi

# A guard's own reopen keeps the 1.5 s between two hardware opens, and each recovery is one line, no names.
if grep -hE "h264|onekey|silent\.mp4" "$work"/*.log | grep -q "gives no picture"; then
    echo "FAIL  a recovery line names the file"
    fails=$((fails + 1))
fi
echo "recoveries: $(cat "$work"/*.log | grep -c 'gives no picture')," \
     "breaker trips: $(cat "$work"/*.log | grep -c 'video decoder stopped')"
[[ $fails -eq 0 ]] && echo "ALL OK" || echo "$fails FAILED"
exit $((fails > 0))
