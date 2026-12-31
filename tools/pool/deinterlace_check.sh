#!/usr/bin/env bash
# Generates interlaced and progressive test material with the ffmpeg CLI (no network, scratch dir only)
# and runs build-pool/bin/deinterlace_test over it: comb lines before / after, still parts sharp,
# progressive pictures untouched, the decoder choice, playback and seeking through the MediaEngine.
# Then build-pool/bin/deinterlace_exact_test: the row loops against the plain version, bit for bit.
#
#   tools/pool/deinterlace_check.sh [work dir]   # default: a fresh temp dir, removed on exit
#   PIXELVR_DEINT_KEEP=1 tools/pool/deinterlace_check.sh [work dir]
#                                                 # keep the dir; the before/after pictures are
#                                                 # converted to PNG there for looking at
#
# The material (all made here, none downloaded):
#   h264_1080i50_tff.mp4 / _bff.mp4   1080i H.264, both field orders, moving picture + sine audio
#   h264_1080i50_tff.ts               the same in a transport stream
#   h264_1080i50_tff.h264             the same as a raw elementary stream (no extradata)
#   h264_1080i50_10bit.mp4            1080i H.264, 10 bit
#   h264_midchange.ts                 4 s interlaced then 4 s progressive in one stream
#   h264_still_then_moving.mp4        interlaced: 4 s still, then moving, a keyframe every second
#   h264_384x216i_lines.mp4           thin still lines beside a moving box
#   h264_256x144i.mp4                 small interlaced file at the scrub preview's exact size
#   h264_384x216i.mp4                 small interlaced file at the thumbnail card's exact size
#   mpeg2_576i50_tff.mpg              DVD-style MPEG-2, top field first
#   mpeg2_480i60_bff.mpg              NTSC-style MPEG-2, bottom field first
#   dv_pal_576i50.dv / dv_ntsc_480i60.dv   camcorder DV (4:2:0 and 4:1:1)
#   prog_marked_mpeg2.mpg             progressive picture, coded as interlaced MPEG-2 (wrongly marked)
#   h264_prog_marked.mp4              progressive picture, coded as interlaced H.264 (wrongly marked)
#   prog_h264.mp4 / prog_1080p50.mp4  ordinary progressive H.264 (controls)
#   h264_pan100_mandel.mp4            slow natural pan (100 px/s): the comb is only as wide as the
#                                     motion between the fields - a coarse column sampling misses it
#   h264_pan100_testsrc2.mp4          slow pan (100 px/s) of sharp content: clear comb before, clean
#                                     after
#   h264_bar60x300_s200.mp4           small bright bar moving over a still background: the comb covers
#                                     a few tiles only - a frame mean dilutes it away
#   h264_box40_s600.mp4               low contrast: a grey box (luma step ~40 of 255) on grey, moving
#                                     600 px/s - no single sample reaches the check's high bar
#   h264_pan600_q25.mp4              low contrast: the sharp pan at quarter contrast
#   h264_progmark_q25.mp4            the same low contrast as progressive picture, wrongly marked
#   mpeg2_noise48_marked.mpg         progressive picture with heavy full-contrast noise, wrongly
#                                     marked: diffuse noise must not read as comb lines either
#   mpeg2_grain16_marked.mpg         progressive picture with heavy grain, wrongly marked: diffuse
#                                     noise must not read as comb lines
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
    # -threads 2: this job costs one core in the pool runner (tools/pool/test.sh), so the encoders must
    # not take all of them from the programs that run next to it.
    if ffmpeg -loglevel error -y "$@" -threads 2 "$W/$name" 2>"$W/$name.err"; then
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
# A slow natural pan (100 px/s, 2 px per field): the comb lines are only as wide as the motion
# between the fields, so a check that samples every fourth column hits or misses them by position.
# Every column must be sampled. (mandelbrot has no duration option: -t limits the output.)
gen h264_pan100_mandel.mp4 -f lavfi -i "mandelbrot=size=3840x1080:rate=50,crop=1920:576:x='mod(t*100\,1920)':y=0,tinterlace=interleave_top,format=yuv420p" -t 4 \
    -c:v libx264 -preset veryfast -crf 18 -x264-params tff=1
# The same slow-motion case on sharp synthetic content (100 px/s): clear comb lines before, clean
# after - the comb reduction is measurable here, where the natural pan's soft content keeps a subtle
# remainder by design (still samples stay woven).
gen h264_pan100_testsrc2.mp4 -f lavfi -i "testsrc2=size=3840x1080:rate=50:duration=8,crop=1920:1080:x='mod(t*100\,1920)':y=0,drawgrid=w=64:h=64:t=1:c=0x303030,tinterlace=interleave_top,format=yuv420p" \
    -c:v libx264 -preset veryfast -crf 18 -x264-params tff=1
# A small bright bar (60x300) moving over a still background at 200 px/s: the comb sits only at the
# bar's edges, a few tiles of the whole picture, so a frame mean dilutes it away - the score is the
# hottest tile's share, not the mean.
gen h264_bar60x300_s200.mp4 \
    -f lavfi -i "color=c=0x909090:size=1920x1080:rate=50:duration=8,drawgrid=w=64:h=64:t=1:c=0x707070" \
    -f lavfi -i "color=c=white:size=60x300:rate=50:duration=8" \
    -filter_complex "[0:v][1:v]overlay=x='mod(t*200\,1920)':y=390:eval=frame,tinterlace=interleave_top,format=yuv420p[out]" \
    -map "[out]" -c:v libx264 -preset veryfast -crf 18 -x264-params tff=1
# Low-contrast interlaced material (night scenes, dim camcorder footage): the moving edge's luma step
# stays under the check's high sample bar, so no single sample ever reaches it - a block must count
# because the comb zone covers several neighbouring samples over the low bar. A grey box (luma step
# ~40 of 255) on grey, moving 600 px/s (12 px per field):
gen h264_box40_s600.mp4 \
    -f lavfi -i "color=c=0x808080:size=1920x1080:rate=50:duration=8" \
    -f lavfi -i "color=c=0xAFAFAF:size=400x600:rate=50:duration=8" \
    -filter_complex "[0:v][1:v]overlay=x='mod(t*600\,1920)':y=240:eval=frame,tinterlace=interleave_top,format=yuv420p[out]" \
    -map "[out]" -c:v libx264 -preset veryfast -crf 18 -x264-params tff=1
# The sharp pan at quarter contrast (the whole luma range compressed to ~55 of 255), 600 px/s:
gen h264_pan600_q25.mp4 -f lavfi -i "testsrc2=size=3840x1080:rate=50:duration=8,crop=1920:1080:x='mod(t*600\,1920)':y=0,drawgrid=w=64:h=64:t=1:c=0x303030,format=yuv420p,lutyuv=y='val*0.25+96':u='val*0.25+96':v='val*0.25+96',tinterlace=interleave_top,format=yuv420p" \
    -c:v libx264 -preset veryfast -crf 18 -x264-params tff=1
# Controls at the same low contrast and with heavy full-contrast noise, both progressive pictures
# wrongly marked interlaced: the low rule must not read either of them as comb lines.
gen h264_progmark_q25.mp4 -f lavfi -i "testsrc2=size=3840x1080:rate=25:duration=8,crop=1920:1080:x='mod(t*300\,1920)':y=0,drawgrid=w=64:h=64:t=1:c=0x303030,format=yuv420p,lutyuv=y='val*0.25+96':u='val*0.25+96':v='val*0.25+96'" \
    -c:v libx264 -preset veryfast -crf 18 -x264-params tff=1
gen mpeg2_noise48_marked.mpg -f lavfi -i "testsrc2=size=1440x576:rate=25:duration=8,crop=720:576:x='mod(t*150\,720)':y=0,noise=alls=48:allf=t+u,format=yuv420p" \
    -c:v mpeg2video -flags +ilme+ildct -field_order tt -b:v 8M -pix_fmt yuv420p
# Progressive picture with heavy grain, coded as interlaced MPEG-2 (wrongly marked): the grain must
# not read as comb lines - diffuse noise never concentrates in one tile.
gen mpeg2_grain16_marked.mpg -f lavfi -i "testsrc2=size=1440x576:rate=25:duration=8,crop=720:576:x='mod(t*150\,720)':y=0,noise=alls=16:allf=t+u,format=yuv420p" \
    -c:v mpeg2video -flags +ilme+ildct -field_order tt -b:v 8M -pix_fmt yuv420p
# A raw Annex B elementary stream: no container, no extradata, so the engine must read the sequence
# parameters from the first packets before it opens a decoder.
gen h264_1080i50_tff.h264 -f lavfi -i "$TFF1080" \
    -c:v libx264 -preset veryfast -crf 18 -x264-params tff=1 -f h264
# Small interlaced files at exactly the scrub preview's size (256x144) and the thumbnail card's
# size (384x216): panning vertical stripes, so edges (and comb lines) are everywhere in every frame
# and no scaling blurs them away - the preview's and the card's pictures can be checked.
gen h264_256x144i.mp4 -f lavfi -i "color=c=black:size=512x144:rate=50:duration=8,drawgrid=w=16:h=9999:t=8:c=white,crop=256:144:x='mod(t*600\,256)':y=0,tinterlace=interleave_top,format=yuv420p" \
    -c:v libx264 -preset veryfast -crf 18 -g 25 -x264-params tff=1
# The same at exactly the thumbnail card's size (384x216), so the card shows it without scaling.
gen h264_384x216i.mp4 -f lavfi -i "color=c=black:size=768x216:rate=50:duration=8,drawgrid=w=16:h=9999:t=8:c=white,crop=384:216:x='mod(t*600\,384)':y=0,tinterlace=interleave_top,format=yuv420p" \
    -c:v libx264 -preset veryfast -crf 18 -g 25 -x264-params tff=1
# Two thin still lines (one row each, as in "=" or "e") beside a moving box: they comb to a test of
# one picture, and must stay.
gen h264_384x216i_lines.mp4 -f lavfi -i "color=c=0x404040:size=384x216:rate=50:duration=8,drawbox=x=200:y=101:w=100:h=1:color=white:t=fill,drawbox=x=200:y=103:w=100:h=1:color=white:t=fill" \
    -f lavfi -i "color=c=white:size=40x120:rate=50:duration=8" \
    -filter_complex "[0:v][1:v]overlay=x='mod(t*300\,120)':y=50:eval=frame,tinterlace=interleave_top,format=yuv420p[out]" \
    -map "[out]" -c:v libx264 -preset veryfast -crf 18 -g 250 -x264-params tff=1
# Still for 4 s, then panning stripes, a keyframe every second: a paused jump from the start to 5 s
# lands on a moving keyframe, with no pictures before it to learn from.
gen h264_still_then_moving.mp4 -f lavfi -i "color=c=black:size=768x216:rate=50:duration=8,drawgrid=w=16:h=9999:t=8:c=white,crop=384:216:x='if(lt(t\,4)\,0\,mod(t*600\,384))':y=0,tinterlace=interleave_top,format=yuv420p" \
    -c:v libx264 -preset veryfast -crf 18 -g 25 -keyint_min 25 -sc_threshold 0 -x264-params tff=1
# A change in mid-file: 4 s interlaced, then 4 s progressive, in one transport stream (the sequence
# parameters change mid-file).
gen _deint_a.ts -f lavfi -i "$TFF1080" -t 4 \
    -c:v libx264 -preset veryfast -crf 18 -x264-params tff=1 -f mpegts
gen _deint_b.ts -f lavfi -i "$SRC1080P,format=yuv420p" -t 4 \
    -c:v libx264 -preset veryfast -crf 18 -f mpegts
printf "file '%s'\nfile '%s'\n" "$W/_deint_a.ts" "$W/_deint_b.ts" > "$W/_deint_list.txt"
if ffmpeg -loglevel error -y -f concat -safe 0 -i "$W/_deint_list.txt" -c copy "$W/h264_midchange.ts" \
        2>"$W/h264_midchange.ts.err"; then
    echo "made  h264_midchange.ts"
else
    echo "FAIL  h264_midchange.ts"; sed 's/^/        /' "$W/h264_midchange.ts.err"; exit 2
fi
rm -f "$W/_deint_a.ts" "$W/_deint_b.ts" "$W/_deint_list.txt"

# What the decoder says about the first pictures (the test checks this itself; this is for the eye).
echo "-- decoder marks (interlaced,top_field_first) of the first pictures:"
for f in "$W"/*.mp4 "$W"/*.mpg "$W"/*.ts "$W"/*.dv "$W"/*.h264; do
    printf '  %-28s %s\n' "$(basename "$f")" \
        "$(ffprobe -v error -select_streams v:0 -show_entries frame=interlaced_frame,top_field_first \
           -of csv=p=0 -read_intervals '%+#3' "$f" 2>/dev/null | tr '\n' ' ')"
done

"$BIN" "$W" "$D"
rc=$?

# The row loops against the plain version, bit for bit: random pictures, then pictures decoded from
# the material (8 and 10 bit, 4:2:0 and 4:1:1, both field orders).
EXACT=${PIXELVR_TEST_BIN:-build-pool/bin}/deinterlace_exact_test
"$EXACT" || rc=1
while read -r name fmt w h order; do
    if ffmpeg -loglevel error -y -i "$W/$name" -frames:v 12 -pix_fmt "$fmt" -f rawvideo "$W/_raw.yuv"; then
        echo "-- $name"
        "$EXACT" "$W/_raw.yuv" "$w" "$h" "$fmt" "$order" || rc=1
    else
        echo "FAIL  raw pictures of $name"; rc=1
    fi
done <<'LIST'
h264_1080i50_tff.mp4 yuv420p 1920 1080 tff
h264_1080i50_bff.mp4 yuv420p 1920 1080 bff
h264_1080i50_10bit.mp4 yuv420p10le 1920 1080 tff
h264_box40_s600.mp4 yuv420p 1920 1080 tff
mpeg2_480i60_bff.mpg yuv420p 720 480 bff
dv_ntsc_480i60.dv yuv411p 720 480 bff
LIST
rm -f "$W/_raw.yuv"

if [[ $KEEP != 0 || $# -gt 0 ]]; then
    for p in "$D"/*.ppm; do
        [[ -e $p ]] || continue
        ffmpeg -loglevel error -y -i "$p" "${p%.ppm}.png"
    done
    echo "material and pictures kept in $W"
fi
exit $rc
