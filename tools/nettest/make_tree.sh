#!/usr/bin/env bash
# Builds the test tree once (master) and puts a fresh copy of it under every server:
#   $NT_DIR/data/{smb-guest,smb-secure,smb-locked,smb-odd,sftp,dav}
# The tests mutate their copy (delete, download), so run.sh calls this before every run.
# Small real videos come from ffmpeg and are cached in $NT_DIR/media between runs.
#
# What is in it (the test program derives every expectation by walking the copy it was given, so
# adding a name here needs no change there):
#   - folders and files with fixed modification dates (touch -d), sizes from 5 bytes up
#   - odd names: space # % ' (1995) & é ü 日本, a leading dot (hidden), a 230-character one
#   - "Many Files": 300 small files (listing speed)
#   - 4 levels of folders, an empty folder, a folder with a "Subs" subfolder
#   - "Link Holder": a symlink to a folder and one to a file (SFTP and SMB only, not WebDAV)
#   - "Locked (root owned)": a folder the test user may read but not delete from
#   - "Movie Shelf": folders holding one movie each (and some that do not) for Play Folder's movie folders
#   - three videos: h264 mp4, hevc mkv, and an mp4 with its index (moov) at the end
#   - "Long Clips": longer, bigger videos (720p h264 / hevc, moov first and last, 4K) to measure what
#     a network thumbnail reads; "Thumb Change": a video the thumbnail test replaces
set -euo pipefail
source "$(dirname "$0")/common.sh"

command -v ffmpeg >/dev/null || nt_die "ffmpeg is needed (tools/nettest/setup.sh)"
id "$NT_USER" >/dev/null 2>&1 || nt_die "unix user $NT_USER is missing: run servers.sh start first"

MEDIA="$NT_DIR/media"
MASTER="$NT_DIR/master"
DATA="$NT_DIR/data"
mkdir -p "$MEDIA" "$DATA"
chmod 755 "$NT_DIR" "$DATA" 2>/dev/null || true

# --- the videos (3 s, 320x240, test pattern + a tone) ---------------------------------------------
mkvid() {  # <out> <ffmpeg args after the inputs>
  local out="$1"; shift
  [[ -s "$out" ]] && return 0
  ffmpeg -v error -y -f lavfi -i "testsrc=duration=3:size=320x240:rate=25" \
         -f lavfi -i "sine=frequency=440:duration=3" -shortest "$@" "$out"
}
mkvid "$MEDIA/h264.mp4" -c:v libx264 -preset ultrafast -pix_fmt yuv420p -g 25 -c:a aac -b:a 48k -movflags +faststart
mkvid "$MEDIA/hevc.mkv" -c:v libx265 -preset ultrafast -pix_fmt yuv420p -g 25 -x265-params log-level=error -c:a aac -b:a 48k
# (ffmpeg's default for mp4: the index comes last, so the reader has to jump to the end first)
mkvid "$MEDIA/moovlast.mp4" -c:v libx264 -preset ultrafast -pix_fmt yuv420p -g 25 -c:a aac -b:a 48k
# Longer ones with a realistic bit rate (noise keeps the encoder from squeezing the test pattern):
# thumbnails read a header and one keyframe ~10% in, so these show what that costs.
mklong() {  # <out> <seconds> <size> <ffmpeg args after the inputs>
  local out="$1" secs="$2" size="$3"; shift 3
  [[ -s "$out" ]] && return 0
  ffmpeg -v error -y -f lavfi -i "testsrc2=duration=$secs:size=$size:rate=25" \
         -f lavfi -i "sine=frequency=440:duration=$secs" -vf "noise=alls=12:allf=t" -shortest "$@" "$out"
}
mklong "$MEDIA/long-h264.mp4" 40 1280x720 -c:v libx264 -preset ultrafast -pix_fmt yuv420p -g 50 -b:v 3M -maxrate 4M -bufsize 6M -c:a aac -b:a 64k -movflags +faststart
mklong "$MEDIA/long-moovlast.mp4" 40 1280x720 -c:v libx264 -preset ultrafast -pix_fmt yuv420p -g 50 -b:v 3M -maxrate 4M -bufsize 6M -c:a aac -b:a 64k
mklong "$MEDIA/long-hevc.mkv" 40 1280x720 -c:v libx265 -preset ultrafast -pix_fmt yuv420p -g 50 -b:v 2M -x265-params log-level=error -c:a aac -b:a 64k
mklong "$MEDIA/long-4k.mp4" 20 3840x2160 -c:v libx264 -preset ultrafast -pix_fmt yuv420p -g 50 -b:v 20M -maxrate 25M -bufsize 40M -c:a aac -b:a 64k -movflags +faststart
# The hevc clip remuxed through a pipe: an mkv without cues (no index) and without a duration in its
# header, as a stream recorder writes it. Seeking in it means reading through it.
if [[ ! -s "$MEDIA/long-nocues.mkv" ]]; then
  ffmpeg -v error -y -i "$MEDIA/long-hevc.mkv" -map 0 -c copy -f matroska pipe:1 > "$MEDIA/long-nocues.mkv.tmp" &&
    mv "$MEDIA/long-nocues.mkv.tmp" "$MEDIA/long-nocues.mkv"
fi

# An H.264 TS cut out of a broadcast-like stream (not in the tree; the thumbnail tests use it locally and
# behind a test server): its I pictures are not IDR and carry no recovery point (SEI removed; open GOPs need B-frames, hence not ultrafast), and it
# starts mid-GOP, so nothing in it counts as a keyframe.
if [[ ! -s "$MEDIA/noidr.ts" ]]; then
  ffmpeg -v error -y -f lavfi -i "testsrc2=duration=20:size=1280x720:rate=25" -vf "noise=alls=12:allf=t" \
         -c:v libx264 -preset veryfast -pix_fmt yuv420p -b:v 3M -maxrate 4M -bufsize 6M \
         -x264-params open-gop=1:keyint=50:min-keyint=50:scenecut=0:repeat-headers=1 \
         -bsf:v filter_units=remove_types=6 -f mpegts "$MEDIA/noidr-full.ts.tmp" &&
    ffmpeg -v fatal -y -ss 1.3 -i "$MEDIA/noidr-full.ts.tmp" -map 0:v -c copy -copyinkf -f mpegts "$MEDIA/noidr.ts.tmp" &&
    mv "$MEDIA/noidr.ts.tmp" "$MEDIA/noidr.ts"
  rm -f "$MEDIA/noidr-full.ts.tmp"
fi

# --- the master tree -----------------------------------------------------------------------------
rm -rf "$MASTER"
mkdir -p "$MASTER"
cd "$MASTER"
H264="$MEDIA/h264.mp4"; HEVC="$MEDIA/hevc.mkv"; MOOV="$MEDIA/moovlast.mp4"

declare -A WHEN   # relative path -> "YYYY-MM-DD HH:MM:SS" (UTC); anything not listed gets a default
when() { WHEN["$1"]="$2"; }
text() { printf '%s\n' "$2" > "$1"; }

# Files at the top
cp "$H264" "plain.mp4";              when "plain.mp4"              "2024-06-01 10:00:00"
cp "$H264" "with space.mp4";         when "with space.mp4"         "2024-05-01 10:00:00"
cp "$H264" "hash#tag.mp4";           when "hash#tag.mp4"           "2024-04-01 10:00:00"
cp "$H264" "percent%20sign.mp4";     when "percent%20sign.mp4"     "2024-03-01 10:00:00"
cp "$H264" "100% done.mp4";          when "100% done.mp4"          "2024-02-01 10:00:00"
cp "$H264" "it's mine.mp4";          when "it's mine.mp4"          "2024-01-01 10:00:00"
cp "$H264" "Movie (1995).mp4";       when "Movie (1995).mp4"       "2023-12-01 10:00:00"
cp "$HEVC" "Tom & Jerry.mkv";        when "Tom & Jerry.mkv"        "2023-11-01 10:00:00"
cp "$H264" "café.mp4";               when "café.mp4"               "2023-10-01 10:00:00"
cp "$HEVC" "über.mkv";               when "über.mkv"               "2023-09-01 10:00:00"
cp "$H264" "日本語.mp4";             when "日本語.mp4"             "2023-08-01 10:00:00"
cp "$H264" ".hidden.mp4";            when ".hidden.mp4"            "2023-07-01 10:00:00"
cp "$MOOV" "moov at end.mp4";        when "moov at end.mp4"        "2023-06-01 10:00:00"
LONG="$(printf 'very long name %.0s' {1..14})"   # 15*14 = 210 characters
# Names that trip up shells, wildcards, command lines and URLs (kept in step with kOddNames in net_test.cpp)
cp "$H264" "semi;colon.mp4";         when "semi;colon.mp4"         "2022-08-01 10:00:00"
cp "$H264" 'say "hi".mp4';           when 'say "hi".mp4'           "2022-07-01 10:00:00"
cp "$H264" '[brackets] {braces} $dollar ~tilde @at `tick`.mp4'; when '[brackets] {braces} $dollar ~tilde @at `tick`.mp4' "2022-06-01 10:00:00"
cp "$H264" "star*question?.mp4";     when "star*question?.mp4"     "2022-05-01 10:00:00"
cp "$H264" "ampersand&plus+equals=.mp4"; when "ampersand&plus+equals=.mp4" "2022-04-01 10:00:00"
cp "$H264" "cafe$(printf '\xcc\x81') decomposed.mp4"; when "cafe$(printf '\xcc\x81') decomposed.mp4" "2022-03-01 10:00:00"   # e + combining accent (macOS style)
cp "$H264" "${LONG}.mp4";            when "${LONG}.mp4"            "2023-05-01 10:00:00"
text "notes.txt" "a small text file"; when "notes.txt"             "2023-04-01 10:00:00"
head -c 5 /dev/zero > "pad-5.bin";       when "pad-5.bin"          "2023-03-01 10:00:00"
head -c 1000 /dev/zero > "pad-1k.bin";   when "pad-1k.bin"         "2023-02-01 10:00:00"
head -c 30000 /dev/zero > "pad-30k.bin"; when "pad-30k.bin"        "2023-01-01 10:00:00"
text "Delete Me.txt" "delete me";        when "Delete Me.txt"      "2022-12-01 10:00:00"
cp "$H264" "Delete Me Too.mp4";          when "Delete Me Too.mp4"  "2022-11-01 10:00:00"
text "Probe Delete Me.txt" "probe";      when "Probe Delete Me.txt" "2022-10-01 10:00:00"

# Folders at the top
mkdir -p "Movies A (1995)/Subs"
cp "$H264" "Movies A (1995)/Film.mp4"
text "Movies A (1995)/Subs/Film.srt" "1
00:00:00,000 --> 00:00:01,000
hello"
when "Movies A (1995)" "2024-03-01 09:00:00"

mkdir -p "Old Stuff";            text "Old Stuff/old notes.txt" "old";            when "Old Stuff" "2019-06-15 09:00:00"
mkdir -p "Newest Dir";           text "Newest Dir/new.txt" "new";                 when "Newest Dir" "2025-11-20 09:00:00"
mkdir -p "Empty Folder";                                                          when "Empty Folder" "2021-01-01 09:00:00"
mkdir -p "Tom & Jerry";          cp "$H264" "Tom & Jerry/ep 1.mp4";               when "Tom & Jerry" "2022-02-02 09:00:00"
mkdir -p "Ünïcode Dir 日本";      text "Ünïcode Dir 日本/ñ.txt" "n";               when "Ünïcode Dir 日本" "2023-05-05 09:00:00"
mkdir -p "Hash # Dir";           text "Hash # Dir/h.txt" "h";                     when "Hash # Dir" "2021-07-07 09:00:00"
mkdir -p "It's a dir";           text "It's a dir/i.txt" "i";                     when "It's a dir" "2021-08-08 09:00:00"
mkdir -p "50% Off";              text "50% Off/p.txt" "p";                        when "50% Off" "2021-09-09 09:00:00"
mkdir -p "deep/a/b/c/d";         cp "$HEVC" "deep/a/b/c/d/leaf.mkv";              when "deep" "2020-10-10 09:00:00"
mkdir -p "Same Day A" "Same Day B"
text "Same Day A/x.txt" "a"; text "Same Day B/x.txt" "b"
when "Same Day A" "2016-06-06 12:00:00"; when "Same Day B" "2016-06-06 12:00:00"

# Delete targets
mkdir -p "Delete Folder/sub one/sub two"
text "Delete Folder/top.txt" "t"; text "Delete Folder/.hidden file" "h"
text "Delete Folder/sub one/ünï.txt" "u"; text "Delete Folder/sub one/.hidden dir file" "h"
mkdir -p "Delete Folder/.hidden dir"; text "Delete Folder/.hidden dir/inside.txt" "h"
text "Delete Folder/sub one/sub two/deepest.txt" "d"
when "Delete Folder" "2018-05-05 09:00:00"

# Download targets
mkdir -p "Download Me/sub one/sub two"
cp "$H264" "Download Me/clip.mp4"
head -c 70000 /dev/urandom > "Download Me/random.bin"
text "Download Me/sub one/a b.txt" "ab"
head -c 30000 /dev/urandom > "Download Me/sub one/sub two/ünï random.bin"
text "Download Me/.dotfile" "dot"
when "Download Me" "2018-06-06 09:00:00"

# Thumbnails of network files: bigger videos (bytes read per thumbnail) and one the test replaces
mkdir -p "Long Clips" "Thumb Change"
cp "$MEDIA/long-h264.mp4" "Long Clips/long h264.mp4"
cp "$MEDIA/long-moovlast.mp4" "Long Clips/long moov at end.mp4"
cp "$MEDIA/long-hevc.mkv" "Long Clips/long hevc.mkv"
cp "$MEDIA/long-4k.mp4" "Long Clips/long 4k.mp4"
mkdir -p "No Cues"
cp "$MEDIA/long-nocues.mkv" "No Cues/no cues.mkv"
when "Long Clips" "2017-01-01 09:00:00"

# "Pictures": a JPEG, the same JPEG tagged EXIF orientation 6 (shown 240x320), a PNG, a 3-frame GIF and a
# 2 s VP8 .webm clip with audio (all 320x240 stored). The clip is a slideshow item (video path) there.
mkdir -p "Pictures"
if [[ ! -s "$MEDIA/pic.jpg" ]]; then
  ffmpeg -v error -y -f lavfi -i "testsrc2=size=320x240:rate=1" -frames:v 1 -q:v 3 "$MEDIA/pic.jpg"
  ffmpeg -v error -y -f lavfi -i "testsrc2=size=320x240:rate=1" -frames:v 1 "$MEDIA/pic.png"
  ffmpeg -v error -y -f lavfi -i "testsrc2=size=320x240:rate=5" -frames:v 3 "$MEDIA/pic.gif"
  ffmpeg -v error -y -f lavfi -i "testsrc2=size=320x240:rate=25" -f lavfi -i "sine=frequency=440:sample_rate=48000" \
    -t 2 -c:v libvpx -b:v 300k -c:a libopus -b:a 32k -shortest "$MEDIA/pic.webm"
  python3 -I - "$MEDIA/pic.jpg" "$MEDIA/pic6.jpg" <<'PY'
import struct, sys
d = open(sys.argv[1], "rb").read()
tiff = b"MM\x00\x2a\x00\x00\x00\x08" + struct.pack(">H", 1) + struct.pack(">HHIHH", 0x0112, 3, 1, 6, 0) + b"\x00\x00" + b"\x00\x00\x00\x00"
app1 = b"Exif\x00\x00" + tiff
seg = b"\xff\xe1" + struct.pack(">H", len(app1) + 2) + app1
open(sys.argv[2], "wb").write(d[:2] + seg + d[2:])
PY
fi
cp "$MEDIA/pic.jpg" "Pictures/plain.jpg"
cp "$MEDIA/pic6.jpg" "Pictures/turned (6).jpg"
cp "$MEDIA/pic.png" "Pictures/shot.png"
cp "$MEDIA/pic.gif" "Pictures/loop.gif"
cp "$MEDIA/pic.webm" "Pictures/clip.webm"
when "Pictures" "2017-02-01 09:00:00"
when "No Cues" "2017-01-02 09:00:00"

# "Music": 3 small tagged tracks, a broken MP3 and a PLS with a missing first track and duplicate rows.
mkdir -p "Music"
if [[ ! -s "$MEDIA/track1.mp3" ]]; then
  ffmpeg -v error -y -f lavfi -i "sine=frequency=440:duration=2" -c:a libmp3lame -b:a 64k \
    -metadata title="Track One" -metadata artist="Share Artist" -metadata album="Share Album" "$MEDIA/track1.mp3"
  ffmpeg -v error -y -f lavfi -i "sine=frequency=523:duration=2" -c:a flac \
    -metadata title="Track Two" -metadata artist="Share Artist" -metadata album="Share Album" "$MEDIA/track2.flac"
  ffmpeg -v error -y -f lavfi -i "sine=frequency=659:duration=2" -c:a libvorbis -q:a 1 \
    -metadata title="Track Three" -metadata artist="Share Artist" -metadata album="Share Album" "$MEDIA/track3.ogg"
fi
cp "$MEDIA/track1.mp3" "Music/01 track.mp3"
cp "$MEDIA/track2.flac" "Music/02 track.flac"
cp "$MEDIA/track3.ogg" "Music/03 track.ogg"
printf 'not an audio file\n' > "Music/broken.mp3"
cat > "Music/queue.pls" <<'EOF'
[Playlist]
file4=03 track.ogg
file3=01 track.mp3
file2=01 track.mp3
title2=First playable track
file1=missing.mp3
NumberOfEntries=4
Version=2
EOF
when "Music" "2017-02-05 09:00:00"
# Folder cards' mosaics: two and three members (the 2x1 and 3-cell layouts; the folder-card test derives
# what it expects from here).
mkdir -p "Mosaic Two" "Mosaic Three"
cp "$MEDIA/h264.mp4" "Mosaic Two/a first.mp4"
cp "$MEDIA/hevc.mkv" "Mosaic Two/b second.mkv"
cp "$MEDIA/h264.mp4" "Mosaic Three/a.mp4"
cp "$MEDIA/hevc.mkv" "Mosaic Three/b.mkv"
cp "$MEDIA/moovlast.mp4" "Mosaic Three/c.mp4"
when "Mosaic Two" "2016-04-04 09:00:00"; when "Mosaic Three" "2016-05-05 09:00:00"
cp "$H264" "Thumb Change/change me.mp4"
when "Thumb Change/change me.mp4" "2020-05-05 10:00:00"; when "Thumb Change" "2017-02-02 09:00:00"

# "Movie Shelf" (Play Folder's movie folders): folders that each hold one movie count as that movie. Four do
# (with a subtitle, an .nfo, a poster, a "Subs" folder; "Gamma 2" sorts before "Gamma" by the browser's label
# "name/" rule), four do not (two videos, a folder of pictures, only a .webm clip, nothing), and two loose
# videos lie next to them. net_test's movieFolderTests derives sizes and dates from the served copy.
MS="Movie Shelf"
mkdir -p "$MS/Alpha (1999)/Subs" "$MS/Beta & Co" "$MS/Gamma" "$MS/Gamma 2" "$MS/Double Feature" "$MS/Poster Wall" "$MS/Clip Box" "$MS/Nothing Here"
cp "$H264" "$MS/Alpha (1999)/Alpha.mp4"; text "$MS/Alpha (1999)/Alpha.srt" "subtitle"; cp "$MEDIA/pic.jpg" "$MS/Alpha (1999)/poster.jpg"
text "$MS/Alpha (1999)/Subs/Alpha.en.srt" "subtitle"
cp "$HEVC" "$MS/Beta & Co/Beta.mkv"; text "$MS/Beta & Co/Beta.nfo" "info"
cp "$MOOV" "$MS/Gamma/gamma.mp4"
cp "$H264" "$MS/Gamma 2/gamma two.mp4"
cp "$H264" "$MS/Double Feature/part 1.mp4"; cp "$HEVC" "$MS/Double Feature/part 2.mkv"
for i in 1 2 3 4 5; do cp "$MEDIA/pic.jpg" "$MS/Poster Wall/p$i.jpg"; done
cp "$MEDIA/pic.webm" "$MS/Clip Box/clip.webm"
cp "$H264" "$MS/loose.mp4"; cp "$HEVC" "$MS/aaa loose.mkv"
when "$MS" "2017-03-01 09:00:00"
when "$MS/Alpha (1999)" "2024-05-01 09:00:00"; when "$MS/Beta & Co" "2023-05-01 09:00:00"
when "$MS/Gamma" "2025-01-01 09:00:00"; when "$MS/Gamma 2" "2022-01-01 09:00:00"
when "$MS/Double Feature" "2021-01-01 09:00:00"; when "$MS/Poster Wall" "2020-01-01 09:00:00"
when "$MS/Clip Box" "2019-01-01 09:00:00"; when "$MS/Nothing Here" "2018-01-01 09:00:00"
when "$MS/loose.mp4" "2024-03-03 10:00:00"; when "$MS/aaa loose.mkv" "2023-03-03 10:00:00"

# A big folder (listing speed)
mkdir -p "Many Files"
for i in $(seq -w 1 300); do printf 'file %s\n' "$i" > "Many Files/file $i.txt"; done
when "Many Files" "2020-02-02 09:00:00"

# Links
mkdir -p "Link Target Dir/inner"
text "Link Target Dir/target1.txt" "1"; text "Link Target Dir/target2.txt" "2"; text "Link Target Dir/inner/inner.txt" "3"
when "Link Target Dir" "2018-01-01 09:00:00"
mkdir -p "Link Holder"
text "Link Holder/real.txt" "real"
ln -s "../Link Target Dir" "Link Holder/link to folder"
ln -s "../notes.txt" "Link Holder/link to file"
when "Link Holder" "2018-03-03 09:00:00"

# The folder the test user may not delete from (made root-owned when copied to a server)
mkdir -p "Locked (root owned)"; cp "$H264" "Locked (root owned)/protected.mp4"; text "Locked (root owned)/p.txt" "p"
when "Locked (root owned)" "2017-07-07 09:00:00"

# --- modification dates: deepest first, so a parent's date is not changed by its children ----------
while IFS= read -r -d '' p; do
  rel="${p#./}"
  if [[ -n "${WHEN[$rel]:-}" ]]; then t="${WHEN[$rel]}"
  elif [[ -d "$p" && ! -L "$p" ]]; then t="2015-01-01 08:00:00"
  else t="2023-01-01 08:00:00"; fi
  touch -h -d "$t UTC" "$p"
done < <(find . -mindepth 1 -depth -print0)

# --- a fresh copy for every server ---------------------------------------------------------------
publish() {  # <name> [nolinks|public]
  local dest="$DATA/$1"
  "${NT_SUDO[@]}" rm -rf "$dest"
  "${NT_SUDO[@]}" mkdir -p "$dest"
  "${NT_SUDO[@]}" cp -a "$MASTER/." "$dest/"
  if [[ "${2:-}" == nolinks ]]; then
    "${NT_SUDO[@]}" find "$dest" -type l -delete
    "${NT_SUDO[@]}" touch -r "$MASTER/Link Holder" "$dest/Link Holder"  # (deleting changed its date)
  fi
  # A public share: anyone may write (Samba checks a guest's rights against the file modes).
  if [[ "${2:-}" == public ]]; then "${NT_SUDO[@]}" chmod -R a+rwX "$dest"; fi
  "${NT_SUDO[@]}" chown -R "$NT_USER:$NT_USER" "$dest"
  # Root-owned and not writable by the test user: a delete in it is "no permission". (chown does
  # not touch modification times.)
  "${NT_SUDO[@]}" chown -R root:root "$dest/Locked (root owned)"
  "${NT_SUDO[@]}" chmod -R go-w "$dest/Locked (root owned)"
  if [[ "${2:-}" == public ]]; then "${NT_SUDO[@]}" chmod 777 "$dest"; else "${NT_SUDO[@]}" chmod 755 "$dest"; fi
}
publish smb-guest public
publish smb-secure
publish smb-locked
publish smb-odd public   # (served as the share "Filme & Mehr ü")
# A share with a hostile name: ';' and a line break, then a line that smbclient would run locally ('!').
# (Not part of the master tree: only the "hostile" share has it. The marker file nt-pwned-marker, in the
# directory net_test runs in, must never appear.)
HOSTILE="$DATA/smb-hostile"
"${NT_SUDO[@]}" rm -rf "$HOSTILE"
"${NT_SUDO[@]}" mkdir -p "$HOSTILE/Folder"
printf 'fine\n' | "${NT_SUDO[@]}" tee "$HOSTILE/Folder/fine.txt" >/dev/null
printf 'fine\n' | "${NT_SUDO[@]}" tee "$HOSTILE/fine.txt" >/dev/null
printf 'evil\n' | "${NT_SUDO[@]}" tee "$HOSTILE/Folder/$(printf 'evil;\n!touch nt-pwned-marker #.txt')" >/dev/null
printf 'evil\n' | "${NT_SUDO[@]}" tee "$HOSTILE/$(printf 'evil;\n!touch nt-pwned-marker #.txt')" >/dev/null
# A '"' (smbclient has no escape for it): 'x" "nt-quote-marker' would make smbclient save the file "x"
# as ./nt-quote-marker (a local name the server chose). A ';' name with a '!' in it, and a ';' name
# whose path is longer than smbclient's 1024-byte stdin line, are refused too.
printf 'quote target\n' | "${NT_SUDO[@]}" tee "$HOSTILE/x" >/dev/null
printf 'quote\n' | "${NT_SUDO[@]}" tee "$HOSTILE/x\" \"nt-quote-marker" >/dev/null
printf 'bang\n' | "${NT_SUDO[@]}" tee "$HOSTILE/semi;bang!.txt" >/dev/null
LONGDIR="$HOSTILE/$(printf 'L%.0s' {1..200})/$(printf 'M%.0s' {1..200})/$(printf 'N%.0s' {1..200})/$(printf 'O%.0s' {1..200})/$(printf 'P%.0s' {1..200})"
"${NT_SUDO[@]}" mkdir -p "$LONGDIR"
printf 'long\n' | "${NT_SUDO[@]}" tee "$LONGDIR/long;name.txt" >/dev/null
"${NT_SUDO[@]}" chmod -R a+rX "$HOSTILE"
# The symlink lab (share "links" and its variants, see servers.sh / README "Symlinks over SMB"): a folder
# with every kind of link, one without, and a hard link pair; "outside" is a folder beside the share.
# link_lab <root> <outside>: plain/, other/far_target/ and withlinks/ (every kind of link; see below).
link_lab() {
  local LAB="$1" OUT="$2"
  "${NT_SUDO[@]}" rm -rf "$LAB" "$OUT"
  "${NT_SUDO[@]}" mkdir -p "$LAB/plain/sub" "$LAB/withlinks/realdir/sub" "$OUT"
  printf 'outside secret\n' | "${NT_SUDO[@]}" tee "$OUT/secret.txt" >/dev/null
  printf 'a\n' | "${NT_SUDO[@]}" tee "$LAB/plain/a.txt" >/dev/null
  printf 'b\n' | "${NT_SUDO[@]}" tee "$LAB/plain/sub/b.txt" >/dev/null
  printf 'real\n' | "${NT_SUDO[@]}" tee "$LAB/withlinks/real.txt" >/dev/null
  printf 'in\n' | "${NT_SUDO[@]}" tee "$LAB/withlinks/realdir/in.txt" >/dev/null
  printf 'deep\n' | "${NT_SUDO[@]}" tee "$LAB/withlinks/realdir/sub/deep.txt" >/dev/null
  "${NT_SUDO[@]}" ln "$LAB/withlinks/real.txt" "$LAB/withlinks/hardlink.txt"
  "${NT_SUDO[@]}" ln -s realdir "$LAB/withlinks/link_dir"
  "${NT_SUDO[@]}" ln -s real.txt "$LAB/withlinks/link_file"
  "${NT_SUDO[@]}" ln -s "$OUT" "$LAB/withlinks/link_out_dir"
  "${NT_SUDO[@]}" ln -s "$OUT/secret.txt" "$LAB/withlinks/link_out_file"
  "${NT_SUDO[@]}" ln -s . "$LAB/withlinks/loop"
  "${NT_SUDO[@]}" ln -s loopB "$LAB/withlinks/loopA"
  "${NT_SUDO[@]}" ln -s loopA "$LAB/withlinks/loopB"
  "${NT_SUDO[@]}" ln -s nowhere "$LAB/withlinks/dangling"
  "${NT_SUDO[@]}" ln -s .. "$LAB/withlinks/realdir/sub/up"
  "${NT_SUDO[@]}" ln -s ../plain "$LAB/withlinks/link_sibling"   # (a folder beside this one)
  "${NT_SUDO[@]}" mkdir -p "$LAB/other/far_target"
  printf 'far\n' | "${NT_SUDO[@]}" tee "$LAB/other/far_target/f.txt" >/dev/null
  "${NT_SUDO[@]}" ln -s ../other/far_target "$LAB/withlinks/link_far"   # (a folder two steps away: not beside it)
  "${NT_SUDO[@]}" chown -R "$NT_USER:$NT_USER" "$LAB" "$OUT"
  "${NT_SUDO[@]}" chmod -R a+rwX "$LAB" "$OUT"
}
link_lab "$DATA/smb-links" "$DATA/smb-links-outside"
# The delete lab: one copy per Samba variant and share kind (servers.sh: <variant>-dl-links / -dl-nofollow /
# -dl-wide), each with its own "outside" folder; net_test deletes withlinks/ in each.
"${NT_SUDO[@]}" rm -rf "$DATA/smb-dellab" "$DATA/smb-dellab-outside"
for v in default unix3 wide unix3wide smb1; do   # (servers.sh LINK_VARIANTS)
  for k in links nofollow wide; do link_lab "$DATA/smb-dellab/$v-$k" "$DATA/smb-dellab-outside/$v-$k"; done
done
# Cancel during the delete check: 80 folders (one listing each) to walk through a slow relay.
CANCEL="$DATA/smb-cancel"
"${NT_SUDO[@]}" rm -rf "$CANCEL"
for i in $(seq -w 1 80); do "${NT_SUDO[@]}" mkdir -p "$CANCEL/Many Folders/f$i"; printf 'x\n' | "${NT_SUDO[@]}" tee "$CANCEL/Many Folders/f$i/x.txt" >/dev/null; done
"${NT_SUDO[@]}" chown -R "$NT_USER:$NT_USER" "$CANCEL"
"${NT_SUDO[@]}" chmod -R a+rwX "$CANCEL"
# Hidden files decided by the server (shares dots-hidden / dots-shown): dot-files, a name matched by
# "hide files", a file with the hidden attribute stored (user.DOSATTRIB 0x22: archive + hidden), and a
# folder of videos whose largest ones are hidden (the network folder card must not pick them).
DOTS="$DATA/smb-dots"
"${NT_SUDO[@]}" rm -rf "$DOTS"
"${NT_SUDO[@]}" mkdir -p "$DOTS/.dotdir" "$DOTS/Clips"
printf 'v\n' | "${NT_SUDO[@]}" tee "$DOTS/visible.txt" "$DOTS/.dotfile.txt" "$DOTS/.dotdir/inner.txt" "$DOTS/hidden by name.txt" "$DOTS/dosattr.txt" >/dev/null
"${NT_SUDO[@]}" cp "$H264" "$DOTS/Clips/plain.mp4"                    # small: the one a hidden-aware card shows
"${NT_SUDO[@]}" cp "$MEDIA/long-hevc.mkv" "$DOTS/Clips/.dotbig.mkv"    # larger: shown only where dot-files are
"${NT_SUDO[@]}" cp "$MEDIA/long-hevc.mkv" "$DOTS/Clips/attr hidden.mkv"
"${NT_SUDO[@]}" truncate -s +1000000 "$DOTS/Clips/attr hidden.mkv"     # largest, always hidden (attribute)
"${NT_SUDO[@]}" chown -R "$NT_USER:$NT_USER" "$DOTS"
"${NT_SUDO[@]}" chmod -R a+rX "$DOTS"
if "${NT_SUDO[@]}" python3 -I -c '
import os, sys
d = sys.argv[1]
for f in ("dosattr.txt", "Clips/attr hidden.mkv"):
    os.setxattr(d + "/" + f, "user.DOSATTRIB", b"0x22\0")' "$DOTS" 2>/dev/null; then :
else nt_log "no user xattrs under $NT_DIR: the stored hidden attribute is not tested"; "${NT_SUDO[@]}" touch "$DOTS/NO-XATTR"; fi
# What a Windows server lists for a symlink / junction: the reparse-point attribute (0x400) on the entry.
# Samba never sets it for a link, so it is stored as a DOS attribute (user.DOSATTRIB) on plain entries of
# the share "reparse": "junction" (a folder, 0x410) and "shortcut.txt" (a file, 0x420). Needs xattrs on $NT_DIR.
WIN="$DATA/smb-reparse"
"${NT_SUDO[@]}" rm -rf "$WIN"
"${NT_SUDO[@]}" mkdir -p "$WIN/winfolder/junction" "$WIN/winfolder/normal dir"
printf 'x\n' | "${NT_SUDO[@]}" tee "$WIN/winfolder/junction/x.txt" "$WIN/winfolder/normal dir/y.txt" "$WIN/winfolder/doc.txt" "$WIN/winfolder/shortcut.txt" >/dev/null
"${NT_SUDO[@]}" chown -R "$NT_USER:$NT_USER" "$WIN"
"${NT_SUDO[@]}" chmod -R a+rwX "$WIN"
if "${NT_SUDO[@]}" python3 -I -c '
import os, sys
w = sys.argv[1]
os.setxattr(w + "/winfolder/junction", "user.DOSATTRIB", b"0x410\0")
os.setxattr(w + "/winfolder/shortcut.txt", "user.DOSATTRIB", b"0x420\0")' "$WIN" 2>/dev/null; then :
else nt_log "no user xattrs under $NT_DIR: the simulated reparse-point share is plain (its checks are skipped)"; "${NT_SUDO[@]}" touch "$WIN/NO-XATTR"; fi

publish sftp
publish dav nolinks   # (no symlinks over WebDAV)
nt_log "tree: $(find "$MASTER" -mindepth 1 | wc -l) entries, $(du -sk "$MASTER" | cut -f1) KiB, copied to $DATA/{smb-guest,smb-secure,smb-locked,smb-odd,sftp,dav}"
