#!/usr/bin/env bash
# Runs build-pool/bin/subtitle_sources_test over sidecar variants of one generated clip:
# .srt (LF, CRLF, UTF-8 BOM, BOM+CRLF, non-ASCII text), .vtt, .ass. Needs the ffmpeg CLI. Exit 0 = all pass.
set -u
cd "$(dirname "$0")/../.."
BIN=${PIXELVR_TEST_BIN:-build-pool/bin}/subtitle_sources_test
[ -x "$BIN" ] || { echo "build first: tools/pool/setup.sh && tools/pool/build.sh" >&2; exit 2; }
command -v ffmpeg >/dev/null || { echo "needs ffmpeg: sudo apt-get install -y ffmpeg" >&2; exit 2; }
T=$(mktemp -d)
trap 'rm -rf "$T"' EXIT
ffmpeg -loglevel error -y -f lavfi -i testsrc=size=320x180:rate=24:duration=5 -f lavfi -i sine=duration=5 \
    -c:v libx264 -c:a aac "$T/clip.mp4" || exit 2
srt=$'1\n00:00:01,000 --> 00:00:02,500\nHello world\n\n2\n00:00:03,000 --> 00:00:04,000\nSecond line\n'
fail=0
run() {  # name, extension, expected text; the file content comes on stdin
    local d="$T/$1"
    mkdir -p "$d/work"
    cp "$T/clip.mp4" "$d/"
    cat > "$d/clip.$2"
    if out=$("$BIN" "$d" "$d/work" --expect "$3" 2>/dev/null) && grep -q '^PASS' <<<"$out"; then
        echo "ok    $1: $(grep 'first entry' <<<"$out" | sed 's/.*first entry/first entry/')"
    else
        echo "FAIL  $1"; echo "$out" | sed 's/^/        /'; fail=1
    fi
}
printf '%s' "$srt" | run srt-lf srt "Hello world"
printf '%s' "$srt" | sed 's/$/\r/' | run srt-crlf srt "Hello world"
printf '\xef\xbb\xbf%s' "$srt" | run srt-bom srt "Hello world"
printf '\xef\xbb\xbf%s' "$srt" | sed 's/$/\r/' | run srt-bom-crlf srt "Hello world"
printf '1\n00:00:01,000 --> 00:00:02,500\nGr\xc3\xbc\xc3\x9fe \xe2\x80\x94 \xe6\x97\xa5\xe6\x9c\xac\n' | run srt-utf8 srt "Gr"
printf 'WEBVTT\n\n00:01.000 --> 00:02.500\nHello world\n\n00:03.000 --> 00:04.000\nSecond line\n' | run vtt vtt "Hello world"
printf 'WEBVTT\r\n\r\n00:01.000 --> 00:02.500\r\nHello world\r\n' | run vtt-crlf vtt "Hello world"
printf '[Script Info]\nScriptType: v4.00+\nPlayResX: 320\nPlayResY: 180\n\n[V4+ Styles]\nFormat: Name, Fontname, Fontsize, PrimaryColour, SecondaryColour, OutlineColour, BackColour, Bold, Italic, Underline, StrikeOut, ScaleX, ScaleY, Spacing, Angle, BorderStyle, Outline, Shadow, Alignment, MarginL, MarginR, MarginV, Encoding\nStyle: Default,Arial,20,&H00FFFFFF,&H000000FF,&H00000000,&H00000000,0,0,0,0,100,100,0,0,1,2,0,2,10,10,10,1\n\n[Events]\nFormat: Layer, Start, End, Style, Name, MarginL, MarginR, MarginV, Effect, Text\nDialogue: 0,0:00:01.00,0:00:02.50,Default,,0,0,0,,Hello world\n' | run ass ass "Hello world"
exit $fail
