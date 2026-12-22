# Frame stepping

Frame stepping is a test-only control, not a shipped feature. Launch with
`PIXELVR_FRAME_STEP=1` to show the test dock controls; without it they are hidden.

> **Temporary (local test builds only):** the controls currently show by default and
> `PIXELVR_FRAME_STEP=0` hides them (see the marked comment in `testFrameStepEnabled()`,
> `src/app/app.cpp`). This goes away before any release.

Pause a seekable video and the dock's two seek buttons beside Play become
**frame back** and **frame forward**: a film-frame icon with a triangle, and "1"
under it instead of "10". While the video plays they are the usual 10-second seek
buttons again. Each tap steps one presentation (an FS3D pair is one). Holding the
trigger on the button repeats after 0.4 s, at most 10 steps a second, and the next
step is asked for only once the previous one is shown, so a slow backward step on a
big clip just repeats more slowly and nothing is left queued when you let go. A tap
during a running step is kept (one at most) and runs when that step is shown. A
failed step (at the first or last frame) stops a hold; press again to retry.

While paused, a timecode plate under Play shows the position as `M:SS.mmm` (or
`H:MM:SS.mmm`) and the estimated frame number (`F 1234`, 0-based: (position - the video's start time) x frame
rate, so only an estimate on a variable frame rate clip; hidden when the rate is
unknown). A step that runs longer than 0.2 s dims the timecode and its button and
shows a pulsing dot; **can't step** or **can't resume here** replaces the frame number
for 2 s, with an amber rim. Music (Previous / Next track), pictures and slideshow
clips (previous / next picture), web pages and live, HLS or DASH streams keep their
buttons unchanged. The D-pad and the thumbstick still seek by 10 / 30 seconds while
paused. With 2D-to-3D on, a paused picture gets its own full depth map (no temporal
smoothing), so every stepped frame is converted on its own; while holding, the depth
may trail the picture by one inference.

The press / hold controller and the timecode text are in
`src/app/frame_step_repeat.hpp` (checked by `frame_step_repeat_test`), the plate's
sizes in `src/gfx/frame_step_plate.hpp` (checked against the UI font at every Text
Size by `ui_color_test`).

## Live scrub

While the timeline is dragged with the trigger, or the right stick scrubs, a local
video's screen shows real pictures instead of freezing until release. None comes in a
gesture's first 130 ms, so a tap on the timeline stays one plain seek. On release the
exact seek runs as before and a video that was playing plays on; a gesture dropped
without a commit (a panel opened over it, another screen selected) goes back to where
it began. The sound stops for the gesture, and the screen shows no "Buffering..." while
it is held. Only the screen being scrubbed gets previews. Web pages, pictures and
slideshow clips, music, audio-only files and live, HLS or DASH streams keep the old
behaviour (one seek on release). The hover thumbnail above the timeline is hidden
while the screen itself shows the drag (it is still the preview while the laser just
hovers). With 2D-to-3D on, each preview gets its own depth map (no temporal smoothing),
at the depth worker's normal pace.

There are two preview paths, chosen once per gesture in `MediaEngine::beginScrub()`:

- **Hardware keyframes** (the screen already decodes on the Iris hardware decoder).
  The screen's own playback session decodes the previews: it opens no session and is
  neither flushed nor reopened during the gesture (on Iris that must never happen
  several times a second). Per preview the decode thread seeks the demuxer to the
  target, reads the keyframe's packet (H.264 IDR / HEVC IRAP get an end-of-sequence
  unit in the packet's own framing, `src/media/keyframe_feed.hpp`) and sends it; the
  picture with the keyframe's timestamp is shown, any other is dropped as stale. For a
  stream with B-frames the firmware keeps the keyframe until the next one comes, so the
  same packet goes in once more right after it (at most 3 copies,
  `PIXELVR_SCRUB_HW_PUSHES`). A preview in the GOP already shown is answered "same"
  without decoding. The previews are keyframes only (no decoding on towards the
  position). Any error, POLLERR or no picture within 600 ms hands the rest of the
  gesture to the software path and keeps that file off hardware previews for the run
  (`scrubHwBanList`, not the playback ban). The release seek reopens the session as
  every seek does. The policy is `scrubHwRefusal()` in `src/media/decoder_policy.hpp`.
- **Software** (software playback, frame-sequential 3D, a banned file, no picture yet, a seek still pending).
  The frame step's separate software decoder, with 4 threads: entering a new GOP seeks
  to its keyframe and shows its first picture. When the drag rests (no movement for
  200 ms) it decodes on towards the position (up to 120 ms per request); while it
  moves only a cheap clip does (its keyframe came within 25 ms, e.g. 1080p H.264: up
  to 40 ms per request), a 4K or 8K one stays on keyframes.

`LiveScrubThrottle` (`src/app/frame_step_repeat.hpp`, checked by
`frame_step_repeat_test`) asks for a new preview once the previous one is shown or has
failed, and once the position has moved far enough. Hardware: 0.25 s of media time,
40 ms apart. Software: 1 s, 90 ms apart, and after a preview that took T the next waits
another T, so the decoder is busy at most about half the time (power). A heavy clip
just updates less often; nothing queues.

`MediaEngine::beginScrub()`, `scrubPreview()` and `endScrub()` hold playback while
`paused()` keeps reporting the state from before, so the dock does not switch to the
frame buttons during a drag. `frame_step_test <clip> <release-s> <N> --scrub` asks for
N previews across the clip, then 10 one-second steps (each must lie between its
target's keyframe and the target), drags 2 s on the real clock through the throttle,
and checks the release seek is exact, plays on with sound, that a dropped scrub goes
back and that a paused scrub stays paused. It prints each preview's latency (median,
p95), the pictures per drag, stale pictures and handovers. Options: `--hw` / `--cpu`
force and check the path, `--pace <ms>` spaces the scripted previews,
`--drag-seconds <s>`, `--speed <media s per s>`, `--power` (rail power while
dragging against a paused baseline, from `src/util/power_monitor.hpp`), `--quick`
(no dropped or paused scrub: 3 decoder opens instead of 6), `--legacy` (with `--cpu`:
the software previews as before 2026-12-21, for comparison). Every seek in the test
waits 1.6 s after the previous one (the Iris reopen gap).

## Engine behavior

### Steps on the hardware session (2026-12-21)

A paused screen that decodes on the Iris hardware steps on its own playback session: no
second decoder, no CPU decode, no new hardware session. The pause's first step decides
(`decoder_policy::stepHwRefusal`); the software path below stays for everything else and
as the fallback.

- **Where**: H.264, HEVC and AV1 files with a keyframe index (MP4, MKV, ...), decoded
  on the hardware, not frame-sequential 3D, not a network stream. MPEG-TS, VP9, software
  decode and `PIXELVR_FORCE_SW` step in software as before.
- **Step mode**: from the first hardware step of a pause until Play, a seek, a scrub or
  close, the decode thread serves steps (`serveHwStep`) and nothing else reads or feeds
  the session. Nothing is opened, closed, flushed or drained.
- **Window**: the decoded pictures near the shown one stay in their capture buffers
  (`StepWindow`, as many as playback queues: 14 at 1080p/4K, 5 at 7200 8-bit, 3 at
  8K HEVC / AV1 8-bit, 1 at AV1 8K 10-bit). Each picture remembers the one decoded right
  before it in the same run, so a step is answered from the window only when the window
  holds the true neighbour. The screen gets a second handle on the same buffer.
- **Forward** answers from the window, else feeds the session on from where it stands
  (one packet at a time, the pictures beyond the answer stay in the session for the next
  step), else jumps like a backward step.
- **Backward** seeks the demuxer to the keyframe before the picture and feeds its GOP
  again into the same session. Pictures still inside from before come out first and are
  dropped until the new run's first picture; the target is the newest timestamp before
  the shown one, known once a packet decoded at or after it was read. Only IDR, BLA and
  AV1 key frames are jumped to: an open-GOP CRA (HEVC) or an H.264 keyframe without IDR
  hands the step to software and keeps the file in software for the run.
- **The file's end**: the last pictures are pushed out of the session with a copy of the
  GOP's keyframe (with an end-of-sequence unit for H.264 / HEVC; at most two per step).
  If nothing comes after the shown picture the readout says **can't step**. In an
  open GOP no copy is pushed: the step goes to software.
- **Breaker**: a decode error, POLLERR, a picture out of order, a missed deadline
  (600 ms plus 6 / 16 / 50 ms per packet at 1080p / 4K / 8K, at most 20 s) or a step
  without answer hands the step to the software decoder and keeps hardware steps off for
  that file for the run. The session is left alone; Play's seek reopens it.
- **Other screens playing**: the scan is paced to what is left of the decoder budget
  (`setStepDecodeBudget`, from the app's budget of the other playing hardware screens;
  `PIXELVR_STEP_HW_PACE=0` turns pacing off).
- **Play** goes on with the same session where it can (next section), else it seeks to the
  shown picture. A seek, scrub or close at the end of step mode first leaves the session idle
  (what it still decodes is taken out and dropped, at most 300 ms): an Iris session closed
  while still decoding made the next session ignore the GOP it was given.

### Play after hardware steps (2026-12-22)

Play continues on the session the steps ran on: no seek, no decoder open. The decode thread
decides when Play is pressed (`playAfterSteps`, `decoder_policy::stepResumeRefusal`):

- **Pictures**: the window's unbroken run after the shown picture is queued, and the session is
  fed on from where it stands. The first picture after Play is the next one, one frame time
  later. Pictures up to the queued ones that the session gives out again are dropped.
- **Sound**: steps keep the audio and subtitle packets they read past; Play decodes from those
  and discards sound before the shown picture. The clock starts at the shown picture, or waits
  for the first queued one if none is ready yet.
- **Play, then Pause before the decision**: step mode simply goes on.
- **Play over a running step**: the scan stops where it is. A packet it had read but could not send
  yet (the session was full) is kept and sent first. If the scan had met an error, POLLERR, a picture
  out of order or its deadline, the run does not count as unbroken and Play seeks.
- **It seeks as before** when the session cannot go on (a software step, the breaker, the
  file's end was read or pushed out), when a picture after the shown one is gone, when the
  sound was not kept, or when the session is too far away. The reason is in the log:
  "Play after frame steps seeks to the shown picture (…)". Frame-sequential 3D steps in
  software and so always seeks.

To keep the session near the window, a backward scan stops taking pictures out once it has its
answer, and a step feeds on instead of jumping when the session is at most 24 pictures behind.
`kStepResumeInPlace` in `decoder_policy.hpp` is the switch; `PIXELVR_STEP_RESUME=0` / `1`
overrides it for a test.

`frame_step_test <clip> <t> <n> --resume` checks it on a clip with noise for sound and one
subtitle "line <second>" per second: Play after forward steps, back steps, both, and back over a
keyframe; 40 quick rounds of Play / Pause / step; a scrub right after Play; the end and the loop
to the start. It compares the pictures with the straight decode, finds the sound's place by
correlation, and fails when a measured Play opens a decoder. The 40 quick rounds are different: they
may open sessions (a Play over a running scan often has to seek), and they end early, with a note,
once 3 were opened. `--expect-seek` with `PIXELVR_STEP_RESUME=0` runs the same against the seek.

`frame_step_test <clip> 0 <rounds> --play-over <seed>` presses Play at any moment of a backward scan
that starts late in a GOP and follows playback for 1.2 s. It, `--cancel` and the quick rounds check
every picture they take: exact pixels with `--checksum`, and none missing but those the engine counted
as late. `tools/fake_v4l2_test.sh` runs it on a stand-in decoder that stops for 350 ms in each GOP
(`stall`) with a 10 ms driver wait, so that packets are refused during the scan. Before 2026-12-22 Play
lost the refused packet there and went on in place over the hole.

Steam Frame, real decoder, one run each, kernel log unchanged. Five measured Plays per run. "First
picture" is the next picture in place (it cannot be sooner than one frame, 33.3 ms) and the
stepped picture again with the seek:

| Clip | Play | First picture, ms (min / median / max) | Decoder opens per Play |
| --- | --- | --- | --- |
| 1080p H.264, B-frames, CPU copy | in place | 33.4 / 33.8 / 35.3 | 0 |
| 1080p H.264, B-frames, CPU copy | seek (as before) | 142.8 / 185.5 / 242.2 | 1 |
| 4K H.264, B-frames, CPU copy | in place | 34.2 / 34.4 / 42.6 | 0 |
| 4K HEVC, closed GOP, zero-copy | in place | 33.5 / 33.7 / 39.0 | 0 |

In all four the sound began within 0.7 ms of the shown picture and no picture was skipped. In
the CPU-copy runs every picture was compared by checksum; the zero-copy run by timestamp only.
7200 and 8K clips and 10-bit / AV1 were not run with Play in place.

### Open-GOP HEVC keyframes (CRA): tried, off

Most x265 encodes start their later GOPs with a CRA. The way in would be an end-of-sequence unit
before the CRA, without its RASL pictures. It is written (`kStepHwCra`, `PIXELVR_STEP_HW_CRA=1`)
and gives the exact pictures on the stand-in decoder, which decodes with libavcodec.

**The Iris decoder refuses it** (4K, 2026-12-22): both jumps to a real CRA, from 5.0 s and 6.5 s to
the one at 4.0 s, ended in "driver decode error" on the first packet. The breaker then stepped in
software and the kernel log stayed unchanged. (A probe from 3.0 s in the same file passes, but it
jumps to the IDR at the start.) So it stays off and these steps run in software. Not tried: the
end-of-sequence unit as a packet of its own, and rewriting the CRA as a BLA.

### Known: H.264 files with one IDR, after a seek

Not from frame steps, and older than them (the same on c7f4bb5): in an H.264 MP4 / MKV whose later
keyframes are recovery points without IDR, a paused seek past the first GOP gives no picture on the
hardware decoder, and the start guard's fresh session does not help. On the stand-in decoder the
reason is that the session never gets the SPS / PPS: `h264_mp4toannexb` puts them before IDR pictures
only, and a seek opens a new session. Iris shows the same symptom; that it is the same cause is likely
but not checked. Not fixed yet. Seen with `h264_rp_1080.mkv` (x264 `open-gop=1`).

### When the decoder stops answering (2026-12-22)

Two faults of the hardware session right after a reopen, both intermittent:

1. **It finishes no packet at all.** FFmpeg's V4L2 wrapper waits for the driver without a
   time limit (`poll(fd, -1)` after every packet it hands over, and while draining), so
   `avcodec_send_packet` never returned: the decode thread hung, none of the engine's
   checks ran, and close() waited for the thread for good. Every other wait on the path
   (queue room, the paused loop, the Iris open gap, the step window) already had a limit.
   `third_party/ffmpeg/wait-8.0.patch` bounds it (option `max_wait`, 100 ms per call, then
   `EAGAIN`; 2 s of silence while draining is the end). The engine cannot do this for an
   FFmpeg without the patch; it says so once in the log.
2. **It finishes every packet but gives no picture** until a later keyframe. In CPU-copy
   mode the session's first picture was the *next* keyframe; in a file with one keyframe
   there was none. Idling the session at the end of step mode removed the case after
   steps, but it was also seen without steps. Seen again on 2026-12-22 (1080p H.264,
   CPU-copy, a paused seek 0.37 s after the previous reopen): 86 packets taken, no picture.
   The cause is not known (no error, no POLLERR, nothing in the kernel log); the next
   session was fine each time. Sending the packets again to the silent session did not
   help: it took ten and then no more, which is fault 1.

The decode thread's **start guard** (`decoder_policy::StartGuard`) handles both, for Play,
a seek (also while paused) and open:

- It asks for one fresh session through the normal seek path when, after a start, 32
  packets were taken in 0.6 s (1.2 s above 4K) without any picture; when the session is
  full and gave none for 1.5 s (2.4 s); or when its first picture is later than the
  keyframe it was started with (that picture is not shown). In the middle of playback: when
  it takes no packet for 4 s.
- The fresh session is opened never less than 1.5 s after the last open (`HwOpenGate`),
  with the same number of capture buffers. On the headset a silent start (1080p H.264, the
  same seek as above) had its exact picture 1.64 s after the seek.
- After that the breaker decides as before (3 s without a picture: fewer capture buffers,
  then software where it keeps up). At most once per seek, 12 times per file, and not any
  more for a file where it changed nothing twice.

It logs one line without a name: "the hardware decoder gives no picture (…): starting it
again".

### Software path

- **Forward from playback** takes the next queued presentation without consulting
  the frozen clock. If the queue is empty, the normal decoder feeds it while
  audio remains paused. In frame-sequential 3D (FS3D), a complete left/right pair
  is one presentation. Both step directions move between distinct timestamps
  when the source has repeated PTS values.
- **Backward** opens a second demuxer and software decoder for the selected video
  stream. It seeks with an upper bound before the displayed timestamp and decodes
  forward, keeping the latest complete presentation strictly before the anchor in
  stream ticks. It must also decode the anchor to prove the result. If the seek
  lands too late, it retries with progressively earlier bounds. The Iris session
  stays open throughout.
- **Forward after backward** first uses the anchor already decoded during the
  backward scan. Further forward steps continue on that same software decoder.
  The worker keeps one lookahead presentation and the codec's reference buffers.
- **Play after a step** cancels any in-flight work and seeks to the exact
  timestamp of the last stepped presentation. If the demuxer lands too late,
  the playback decoder retries with earlier seek bounds, up to 64 seconds before
  the anchor and within the 20-second scan deadline. Audio waits until the
  matching presentation is shown. If the timestamp cannot be recovered, the
  player stays paused on the stepped picture and the readout says **can't resume**.
  Each hardware reopen on this path respects the 1,500 ms Iris gap. An explicit
  seek or source change also cancels the software work. A regular paused seek
  primes one picture if it can and keeps the existing picture visible while it waits.

The step scan has a 20-second deadline and tries seek bounds up to 64 seconds
before the anchor. It can decode beyond the ordinary seek's 3-second/600-frame
preroll cap. At a boundary, or if timestamps, decoding or seeking cannot establish
the adjacent presentation, the readout says **can't step** and the picture stays
in place. The software reader needs a seekable input with video stream metadata
available in the container headers. Live, HLS and DASH inputs are outside this
path. Software step pictures use the player's NV12 upload, including from
10-bit source video. The first upload after a dma-buf picture may need to allocate
CPU video textures. Backward latency depends on GOP length, codec, resolution
and storage speed.

## Pool verification

Run `tools/pool/setup.sh` and `tools/pool/build.sh`. The latter builds
`build-pool/bin/frame_step_test` with `PIXELVR_BUILD_TOOLS=ON`. The tool pauses and
seeks through `MediaEngine`, checks N backward and N forward steps against the
distinct presentation timestamps from a separate linear decode, and prints latency for every
step. It also checks repeat presses, cancellation, Play from a stepped picture,
forward steps on the playback decoder and paused audio. Use `--edges` to check
failure at both boundaries, exact Play from the first presentation, and picture
retention when a paused seek reaches an endpoint beyond the last timestamp.
`--fs3d` treats each pair as one presentation. `--hw` steps only on the hardware
session (a step it cannot make fails, and any decoder open or hand-over to software
fails the run); `--cpu` only in software. `--checksum` compares every stepped picture's
pixels with the straight decode (8-bit; the engine then copies pictures to the CPU
instead of handing dma-bufs). `--mixed <seed>` adds 200 random steps (60 % back).
`--probe` makes one back and one forward step and prints the session's numbers.
`--resume` checks Play after hardware steps (see there).
`--power` prints rail power while paused and while holding. `--hold <ms>` then holds each
direction for that long with the dock's own controller (`FrameStepRepeat`, real
clock): it checks that every held step is the exact neighbour, that a busy engine
refuses a second request, that nothing arrives after the hold except the step still
running, and prints the steps per second reached.

Generate fixtures outside the checkout with the FFmpeg CLI.

```sh
fixtures=$(mktemp -d)
ffmpeg -v error -f lavfi -i testsrc2=size=1920x1080:rate=30 \
  -f lavfi -i sine=frequency=440:sample_rate=48000 -t 10 \
  -c:v libx264 -preset ultrafast -crf 28 -g 240 -bf 3 -sc_threshold 0 -threads 4 \
  -c:a aac "$fixtures/h264-1080.mp4"
ffmpeg -v error -f lavfi -i testsrc2=size=3840x2160:rate=30 -t 8 \
  -pix_fmt yuv420p10le -c:v libx265 -preset ultrafast -crf 30 \
  -x265-params 'keyint=180:min-keyint=180:scenecut=0:bframes=4:pools=4:frame-threads=2:log-level=error' \
  "$fixtures/hevc-4k.mp4"
ffmpeg -v error -f lavfi -i testsrc2=size=960x540:rate=60 -t 7 \
  -vf "select='eq(mod(n,7),0)+eq(mod(n,7),2)+eq(mod(n,7),3)'" -fps_mode vfr \
  -c:v libx264 -preset ultrafast -crf 28 -g 90 -bf 3 -sc_threshold 0 -threads 2 "$fixtures/vfr.mkv"
ffmpeg -v error -f lavfi -i testsrc2=size=640x360:rate=48 -frames:v 289 \
  -c:v libx264 -preset ultrafast -crf 28 -g 97 -bf 3 -sc_threshold 0 -threads 2 "$fixtures/pairs.mp4"
ffmpeg -v error -f lavfi -i testsrc2=size=640x360:rate=30 -t 24 \
  -c:v libx264 -preset ultrafast -crf 28 -g 660 -bf 3 -sc_threshold 0 -threads 2 "$fixtures/long-660.mp4"
ffmpeg -v error -f lavfi -i testsrc2=size=480x272:rate=30 \
  -f lavfi -i sine=sample_rate=48000 -t 10 \
  -c:v libx264 -preset ultrafast -crf 28 -g 90 -bf 3 -sc_threshold 0 -threads 2 \
  -c:a aac -f mpegts "$fixtures/b-frames.ts"
ffmpeg -v error -f lavfi -i testsrc2=size=320x180:rate=30 -frames:v 150 \
  -vf 'setpts=2*floor(N/2)' -fps_mode passthrough -c:v ffv1 "$fixtures/repeated-pts.mkv"

export PIXELVR_FORCE_SW=1
build-pool/bin/frame_step_test "$fixtures/h264-1080.mp4" 8 8 --edges
build-pool/bin/frame_step_test "$fixtures/hevc-4k.mp4" 6 8 --edges
build-pool/bin/frame_step_test "$fixtures/vfr.mkv" 3.64 8 --edges
build-pool/bin/frame_step_test "$fixtures/pairs.mp4" 4.05 8 --fs3d --edges
build-pool/bin/frame_step_test "$fixtures/long-660.mp4" 22 4 --edges
build-pool/bin/frame_step_test "$fixtures/b-frames.ts" 2.8 4
build-pool/bin/frame_step_test "$fixtures/repeated-pts.mkv" 2 4 --edges
build-pool/bin/frame_step_test "$fixtures/h264-1080.mp4" 5 2 --hold 2000
build-pool/bin/frame_step_test "$fixtures/hevc-4k.mp4" 5 2 --hold 3000
build-pool/bin/frame_step_test "$fixtures/pairs.mp4" 3 2 --fs3d --hold 1500
```

The Debian pool VM used four x86-64 Xeon vCPUs and FFmpeg 7.1.6. All five
fixtures passed, for 72 round-trip timestamp checks. The latency runs used
eight steps per direction at the next keyframe, 8 s for H.264 and 6 s for
HEVC. Timings end when the engine returns the presentation, before GPU upload.
The MPEG-TS regression checks Play from 4.433 s, one picture before a keyframe.
The Matroska regression has 75 distinct timestamps shared by 150 decoded frames.

| Software fixture | Backward median (min–max), ms | Forward on software step decoder, ms | Forward on playback decoder, ms |
| --- | ---: | ---: | ---: |
| 1080p H.264, 240-frame GOP | 183.7 (171.8–244.6) | 1.1 (1.1–1.8) | 1.8 (1.1–2.5) |
| 4K Main10 HEVC, 180-frame GOP | 1,080.3 (981.3–1,336.3) | 8.2 (6.4–12.8) | 14.5 (8.5–25.6) |

### The hardware paths without a headset

`tools/fake_v4l2.cpp` is a stand-in for the hardware decoder (`LD_PRELOAD`, for one test
process): real pictures through FFmpeg's V4L2 wrapper, and faults to order.
`tools/pool/fake_decoder_check.sh` builds the patched FFmpeg and runs all cases of
`tools/fake_v4l2_test.sh`: hardware steps with checksums, Play in place and by seek, jumps to
CRA keyframes, and sessions that finish no packet, give no picture, or never end a drain. It
follows the standard, not the Iris firmware: a pass there does not show that Iris accepts a stream. The case `hang_stock` runs with stock
FFmpeg's unlimited wait and must hang; that is the proof of fault 1.

`frame_step_test <clip> 0 <rounds> --cancel <seed> [--limit <ms>] [--loose-seek]` cuts random steps short
with Play or a seek, checks the picture each time and that close() returns. It may run for
as long as wanted in software or on the stand-in; on a real hardware decoder it does at
most 8 rounds with 5 s between two opens.

### Steam Frame measurements (2026-12-21, hardware vs software steps)

`frame_step_test <clip> <t> <n> --hw|--cpu --hold 4000 --power`, zero-copy, kernel log
unchanged throughout. Latency from the request to the picture in the queue; "busy cores"
is the CPU while holding back (the software path decodes on the CPU).

| Clip | Back median / p95, ms (hw · sw) | Forward median, ms (hw · sw) | Hold back, steps/s (hw · sw) | Busy cores holding back (hw · sw) |
| --- | --- | --- | --- | --- |
| 1080p H.264, 4 s GOP, B-frames | 1.1 / 69 · 107 / 131 | 1.1 · 1.1 | 9.2 · 8.5 | 0.45 · 3.7 |
| 4K HEVC, 4 s closed GOP | 1.1 / 366 · 884 / 1,038 | 1.1 · 2.2 | 7.7 · 1.5 | 0.44 · 4.1 |
| 8K HEVC (8192×4096), one GOP | 424 / 874 · 2,301 / 2,496 | 8.2 · 21 | 2.5 · 0.5 | 0.43 · 4.5 |
| AV1 8K 8-bit, one GOP | 414 / 839 · 1,249 / 1,431 | 7.5 · 6.8 | 2.7 · 1.0 | (not measured) · 4.4 |
| AV1 8K 10-bit, one GOP (window 1) | 791 / 817 · (not run) | 7.0 · – | 1.3 · – | 0.45 · – |

## Steam Frame checks

With the switch enabled, try the dock in flat and 180°/360° playback.

1. Pause each test clip, hold frame forward and frame back: about 10 steps a second
   on cheap clips, slower but steady on 8K HEVC (hardware), nothing more after
   letting go, and no hardware reopen in the log. The log shows "frame steps on the
   hardware session" when the pause ends; CPU use stays near idle while holding.
1. Hardware steps: the stepped picture is sharp and identical to the one Play starts
   from (no flash of another picture, no green or garbled frame), in flat, 180° and 360°;
   after many back steps Play resumes in sync. Step at the very end of a clip: the
   last picture, then **can't step**.
1. With two other screens playing, step on the third: the other screens do not stutter.
2. Double-tap during a slow 8K back step: exactly one more step.
3. Hold back at the first frame: one **can't step**, then it stops.
4. The plate is readable at the default Menu Distance and the largest Text Size and
   does not touch the multi-screen row.
5. The music dock (Previous / Next track), the picture dock (previous / next
   picture) and a playing video (10-second seek) are unchanged.
6. With 2D-to-3D on, step and hold: the depth catches up without blending frames.
7. Press Play after steps, forward and back: playback goes on at once from the shown
   picture, without a flash, a repeat or a jump, and the sound is in sync, also with
   2D-to-3D on and with other screens playing. The log says "goes on with the same decoder
   session". A frame-sequential clip and an open-GOP HEVC file still seek: the image stays
   visible while busy, and both eyes stay together.
8. Launch with `PIXELVR_FRAME_STEP=0`: the seek buttons always seek and there is
   no plate.
