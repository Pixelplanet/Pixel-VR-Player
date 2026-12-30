#!/usr/bin/env bash
# Generates interlaced and progressive test material with the ffmpeg CLI (no network, scratch dir only)
# and runs build-pool/bin/deinterlace_test over it: comb lines before / after, still parts sharp,
# progressive pictures untouched, the decoder choice, playback and seeking through the MediaEngine.
#
#   tools/pool/deinterlace_check.sh [work dir]   # default: a fresh temp dir, removed on exit
#   PIXELVR_DEINT_KEEP=1 tools/pool/deinterlace_check.sh [work dir]
#                                                 # keep the dir; the before/after pictures are
#                                                 # converted to PNG there for looking at
#
# The material (all made here, none downloaded):
#   h264_1080i50_tff.mp4 / _bff.mp4   1080i H.264, both field orders, moving picture + sine audio
#   h264_1080i50_tff.ts               the same in a transport stream (SPS in band, no extradata)
#   h264_1080i50_10bit.mp4            1080i H.264, 10 bit
#   mpeg2_576i50_tff.mpg              DVD-style MPEG-2, top field first
#   mpeg2_480i60_bff.mpg              NTSC-style MPEG-2, bottom field first
#   dv_pal_576i50.dv / dv_ntsc_480i60.dv   camcorder DV (4:2:0 and 4:1:1)
#   prog_marked_mpeg2.mpg             progressive picture, coded as interlaced MPEG-2 (wrongly marked)
#   h264_prog_marked.mp4              progressive picture, coded as interlaced H.264 (wrongly marked)
#   prog_h264.mp4 / prog_1080p50.mp4  ordinary progressive H.264 (controls)
set -u
cd "$(dirname "$0")/../.."
BIN=${PIXELVR_TEST_BIN:-build-pool/bin}/deinterlace_test
[ -x "$BIN" ] || { echo "build first: tools/pool/setup.sh && tools/pool/build.sh" >&2; exit 2; }
command -v ffmpeg >/dev/null || { echo "needs ffmpeg: sudo apt-get install -y ffmpeg" >&2; exit 2; }
command -v ffprobe >/dev/null || { echo "needs ffprobe" >&2; exit 2; }

W=${1:-$(mktemp -d /tmp/deint-material.XXXXXX)}
KEEP=${PIXELVR_DEINT_KEEP:-0}
if [[ $# -eq 0 && $KEEP == 0 ]]; then trap 'rm -rf "$W"' EXIT; fi
D=$W/dumps
mkdir -p "$D"

# A wide test picture panned through by an animated crop: everything moves sideways at a steady
# speed (sharp vertical edges -> clear comb lines when two fields from different instants are woven),
# and a static fine grid is drawn on top (still parts that must keep their full detail).
SRC1080="testsrc2=size=3840x1080:rate=50:duration=8,crop=1920:1080:x='mod(t*600\,1920)':y=0,drawgrid=w=64:h=64:t=1:c=0x303030"
SRC576="testsrc2=size=1440x576:rate=50:duration=8,crop=720:576:x='mod(t*300\,720)':y=0,drawgrid=w=36:h=36:t=1:c=0x303030"
SRC480="testsrc2=size=1440x480:rate=60000/1001:duration=8,crop=720:480:x='mod(t*300\,720)':y=0,drawgrid=w=30:h=30:t=1:c=0x303030"
# The same pans at half the rate: progressive pictures (no tinterlace) for the wrongly-marked files.
SRC1080P="testsrc2=size=3840x1080:rate=25:duration=8,crop=1920:1080:x='mod(t*300\,1920)':y=0,drawgrid=w=64:h=64:t=1:c=0x303030"
SRC576P="testsrc2=size=1440x576:rate=25:duration=8,crop=720:576:x='mod(t*150\,720)':y=0,drawgrid=w=36:h=36:t=1:c=0x303030"

TFF1080="$SRC1080,tinterlace=interleave_top,format=yuv420p"
BFF1080="$SRC1080,tinterlace=interleave_bottom,format=yuv420p"
TFF576="$SRC576,tinterlace=interleave_top,format=yuv420p"
BFF480="$SRC480,tinterlace=interleave_bottom,format=yuv420p"

gen() {  # name, then the ffmpeg arguments
    local name=$1; shift
    if ffmpeg -loglevel error -y "$@" "$W/$name" 2>"$W/$name.err"; then
        echo "made  $name"
    else
        echo "FAIL  $name"; sed 's/^/        /' "$W/$name.err"; exit 2
    fi
}

gen h264_1080i50_tff.mp4 -f lavfi -i "$TFF1080" -f lavfi -i "sine=frequency=440:duration=8" \
    -c:v libx264 -preset veryfast -crf 18 -x264-params tff=1 -c:a aac -shortest
gen h264_1080i50_bff.mp4 -f lavfi -i "$BFF1080" \
    -c:v libx264 -preset veryfast -crf 18 -x264-params bff=1
gen h264_1080i50_tff.ts -f lavfi -i "$TFF1080" -f lavfi -i "sine=frequency=440:duration=8" \
    -c:v libx264 -preset veryfast -crf 18 -x264-params tff=1 -c:a aac -shortest -f mpegts
gen h264_1080i50_10bit.mp4 -f lavfi -i "$SRC1080,tinterlace=interleave_top,format=yuv420p10le" \
    -c:v libx264 -preset veryfast -crf 18 -pix_fmt yuv420p10le -x264-params tff=1
gen mpeg2_576i50_tff.mpg -f lavfi -i "$TFF576" \
    -c:v mpeg2video -flags +ilme+ildct -field_order tt -b:v 8M -pix_fmt yuv420p
gen mpeg2_480i60_bff.mpg -f lavfi -i "$BFF480" \
    -c:v mpeg2video -flags +ilme+ildct -field_order bb -b:v 8M -pix_fmt yuv420p
gen dv_pal_576i50.dv -f lavfi -i "$TFF576" -c:v dvvideo -field_order tt -pix_fmt yuv420p
gen dv_ntsc_480i60.dv -f lavfi -i "$SRC480,tinterlace=interleave_bottom,format=yuv411p" \
    -c:v dvvideo -field_order bb -pix_fmt yuv411p
gen prog_marked_mpeg2.mpg -f lavfi -i "$SRC576P,format=yuv420p" \
    -c:v mpeg2video -flags +ilme+ildct -field_order tt -b:v 8M -pix_fmt yuv420p
gen h264_prog_marked.mp4 -f lavfi -i "$SRC1080P,format=yuv420p" \
    -c:v libx264 -preset veryfast -crf 18 -x264-params tff=1
gen prog_h264.mp4 -f lavfi -i "$SRC1080P,format=yuv420p" -f lavfi -i "sine=frequency=440:duration=8" \
    -c:v libx264 -preset veryfast -crf 18 -c:a aac -shortest
gen prog_1080p50.mp4 -f lavfi -i "$SRC1080,format=yuv420p" -c:v libx264 -preset veryfast -crf 18

# What the decoder says about the first pictures (the test checks this itself; this is for the eye).
echo "-- decoder marks (interlaced,top_field_first) of the first pictures:"
for f in "$W"/*.mp4 "$W"/*.mpg "$W"/*.ts "$W"/*.dv; do
    printf '  %-28s %s\n' "$(basename "$f")" \
        "$(ffprobe -v error -select_streams v:0 -show_entries frame=interlaced_frame,top_field_first \
           -of csv=p=0 -read_intervals '%+#3' "$f" 2>/dev/null | tr '\n' ' ')"
done

"$BIN" "$W" "$D"
rc=$?

if [[ $KEEP != 0 || $# -gt 0 ]]; then
    for p in "$D"/*.ppm; do
        [[ -e $p ]] || continue
        ffmpeg -loglevel error -y -i "$p" "${p%.ppm}.png"
    done
    echo "material and pictures kept in $W"
fi
exit $rc
