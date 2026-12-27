# 2D-to-3D

This feature converts eligible flat mono video, and flat pictures, to stereo 3D. Release
builds have it, together with its ZipDepth model (see [In the release](#in-the-release)).
Videos and pictures have a switch each, and both are off until turned on in the player.
Your own builds leave the feature out unless configured with
`-DPIXELVR_ENABLE_DEPTH3D=ON` (when compiled out, the player is completely unchanged).
With the feature compiled in and the model present:

- **Video stays on its normal path unchanged** — including zero-copy hardware
  decode (`h264_v4l2m2m` / `hevc_v4l2m2m` / `vp9_v4l2m2m` / `av1_v4l2m2m` →
  dma-buf), at **any resolution** (1080p, 4K, etc. — there is no resolution cap).
  Playback runs at the video's own frame rate regardless of how fast depth maps
  arrive.
- **Cheap low-res feed to the depth worker:**
  - On hardware decode, `VulkanRenderer::resolveFrame()` blits the visible crop
    of the already-resolved RGBA mip chain into a 512×288 RGBA8 buffer on its
    own async command buffer only when the worker is ready (~20 times/s), and
    `takeDepthGrab()` reads it non-blockingly after the resolve fence signals.
  - On software decode, the decoded NV12 frame is moved to the worker and
    downscaled directly to 512×288 planar RGB in a single pass (~14× fewer
    pixels than 1080p, ~56× fewer than 4K).
- **Depth inference & comfort shaping (`Depth3DWorker`):**
  - Runs ZipDepth through ncnn at 512×288 on a background thread (defaulting to
    **ncnn CPU on aarch64**, which is faster than Vulkan on the Steam Frame and
    leaves Adreno 750 free for VR rendering; `PIXELVR_2D3D_GPU=1` tries Vulkan in
    a build with `-DPIXELVR_DEPTH3D_VULKAN=ON`).
  - Normalizes depth using 5th/95th percentiles smoothed over time (EMA) so the
    depth range does not pump as objects enter or leave the frame.
  - Applies a smooth C1 shoulder above 0.70 to damp extreme near outliers.
  - Detects scene cuts from both input luma MAD and normalized depth MAD so
    cuts snap immediately without smearing, and resets temporal state on seeks
    and clip changes.
- **GPU shader parallax & temporal blending (`quad.frag` / `video_quad.frag`):**
  - The renderer uploads each new 512×288 depth map asynchronously (own command
    buffer + fence, no frame-thread waits) into a ping-pong pair of `R16_UNORM`
    textures (falling back to `R8_UNORM` if linear sampling of `R16_UNORM` is
    unsupported).
  - Between depth updates, the renderer smoothly cross-fades from the previous
    to the new depth map (snapping immediately on a scene cut).
  - Toggling 2D-to-3D on or off fades disparity smoothly over **0.3 s** instead
    of jumping.
  - Both flat video shaders (`quad.frag` for CPU NV12 and `video_quad.frag` for
    hardware dma-buf) perform a 6-step occlusion-aware parallax search per eye
    with a tunable disocclusion cliff guard and horizontal border fade to limit
    edge stretching and keep the screen border clean.
  - When OpenXR screen composition layers are active, the screen layer renders
    the left and right eye views side-by-side and submits per-eye composition
    layers so video and subtitles stay crisp.
- 360/180, native SBS/TB stereo, web screens, and music views stay on the
  existing path untouched. Still pictures have a path of their own ([Pictures](#pictures)). Eligible flat mono MediaEngine video can use
  2D-to-3D on any screen, with one shared worker and one active screen at a time.

## In-VR controls

No environment variable is needed once built with `-DPIXELVR_ENABLE_DEPTH3D=ON`
(default is **On** for a new install since 2026-12-25, Off for a settings file from before the switch;
remembered in `~/.config/pixelvr/settings.conf`).

### Dock toggle (`3D: Off` / `3D: On`)

- On any screen playing a **flat 2D mono MediaEngine video** with the model
  installed, the selected screen's dock **Format pill** becomes **`3D: Off`** /
  **`3D: On`** (lit with an accent rim only on the active screen).
- Tapping an inactive screen's pill moves 3D there live: the old screen fades
  to 2D and the new screen fades in after its first depth map is ready. Tapping
  the active screen's pill turns 3D off. Both fades take ~0.3 s. Moving back
  before a fade-out finishes reverses that fade using the depth still visible
  on the returning screen.
- If saved 3D is On and no screen owns the worker, a newly opened eligible video
  claims it. If another screen owns it, the new video starts in 2D. Closing the
  owner or making its video ineligible frees the worker without moving it
  automatically. Reopening the same video to switch audio tracks keeps its
  existing ownership while it loads. The saved On/Off preference and six
  slider values are shared.
- Native 3D SBS/TB/FS, 180°/360°, web screens, music views, and videos without a
  usable model remain ineligible.
- **Mixed Play Folder:** the slideshow's `.webm` clips and the videos of a mixed folder use
  this same switch and the same worker. A picture in between does not turn it off and
  does not free the worker for another screen; the next clip is in 3D again. Pictures
  have a switch of their own ([Pictures](#pictures)). A clip's last frame keeps its depth
  while the next slide loads (or after its decoder gave up), and the pill works over it.
- **Held frame:** the last software frame given to the depth worker is kept while it is on
  show, so switching 3D off and on (or to another screen and back) over a paused video or
  clip makes its map again.
- **Swap Left and Right Eye** (in the **3D / VR Format** menu, per file) is for files with
  their two views stored the wrong way round. It does not touch views the player generates
  (converted videos and pictures).
- Because a side-by-side or VR file misdetected as flat 2D must still be
  fixable, the **Tracks** pill menu adds a **`Video Format...`** row on every
  video screen (even single-track videos with no subtitles) that opens the
  standard **3D / VR Format** menu. All other dock pills (including **Loop**)
  stay in place.

### 3D settings panel and sliders

Point at the gear at the right end of the dock's **3D: Off / On** pill to open
or close the live settings panel. The pill body still toggles 3D. A close button
on the panel also dismisses it. The panel closes when the dock hides or the
current video stops being eligible. Settings are saved to `settings.conf` and
shared with **Settings > Display & Cinema > 2D to 3D**. Click or drag a slider;
press **Y (Options)** on a Settings row to reset that slider, or choose **Reset
3D settings** to restore all six defaults.

| Slider | Range | Default | Explanation |
| --- | --- | --- | --- |
| **Depth** | `0.00` .. `2.00` | **`0.30`** | How strong the 3D effect looks overall. |
| **Screen distance** | `10% front` .. `70% front` | **`35% front`** | Higher percentages bring more of the picture in front. |
| **Pop-out limit** | `0.00%` .. `1.00%` / eye | **`0.15%`** / eye | How far things may come out; lower it if your eyes feel strained. |
| **Background depth** | `0.05%` .. `1.00%` / eye | **`0.40%`** / eye | How far the background sits behind the screen. |
| **Smoothness** | `Off` .. `Max` | **`Smooth`** | Higher calms flicker but reacts slower to cuts. |
| **Edge softness** | `Off` .. `Max` | **`Strong`** | Softens object outlines to hide doubled edges. |

The panel says: “Takes effect immediately. If your eyes feel strained, lower
Depth or Pop-out limit.” The Settings page uses the same slider names and
explanations.

### Comfort notes

The default values are Depth `0.30`, Screen distance `35% front`, Pop-out limit
`0.15%` per eye, Background depth `0.40%` per eye, Smoothness `Smooth` (`0.65`),
and Edge softness `Strong` (`0.75`). The near and far limits cap the maximum
per-eye offset toward and away from the screen. Lower Depth or Pop-out limit if
the image feels uncomfortable; higher Smoothness reduces flicker but responds
more slowly after cuts.

## Pictures

Still pictures are flat by default. On a picture the dock's Format pill (right row 1,
the same place as on a video) reads **`3D: Off`** / **`3D: On`**, with the same gear. It
switches 3D for **pictures only**: `depth3d_pictures_enabled` in `settings.conf`, default
off, also **Settings > Display & Cinema > 2D to 3D > 2D to 3D for Pictures**. The six
sliders are shared with video (Smoothness has no effect on a still).

| Slide | Pill | Switch |
| --- | --- | --- |
| Still picture | `3D: Off / On` | pictures |
| `.webm` clip | `3D: Off / On` | videos |
| Animated GIF / WebP / AVIF | `2D Flat` | none: its frames do not come from a video engine |
| 360° / 180° picture; SBS / TB / 3D in the name, `.mpo`, `.jps` | `2D Flat` | none |

- **One map per picture**, made on the depth worker, never on the frame thread. The
  picture shows flat until its map is ready, then the depth eases in over 0.3 s. While a
  slideshow runs, the next picture is decoded ahead and its map is made then, so it comes
  up in 3D at once. The last 8 maps are kept in memory (about 1.2 MB each), so going back
  is instant as well. They are never written to disk, and are dropped when the last
  picture screen closes and when the vault is locked. A turned picture gets a new map.
- **Video goes first.** A still is worked on in steps between video frames; a video in
  3D on another screen can miss a map or two meanwhile, its playback does not change.
- **Nothing runs afterwards**: the worker sleeps, and the screen's layer is drawn once per
  eye and then left alone.
- **Any number of picture screens** can be in 3D; the one-screen limit is the video
  worker's.
- Drawing: `shaders/video_quad.frag` built a second time with `PICTURE`
  (`picture_quad.frag.spv`): the same parallax search, on the picture's mip chain.

### How a still's map is made (`src/media/depth3d_still.*`)

1. A pass at the video's pixel count in the picture's own shape (a portrait picture is not
   squeezed into 16:9). This one knows what is in front.
2. A pass at twice the width and height (1024×576 for 16:9): sharper outlines, less
   reliable about near and far. Left out for pictures too small to gain from it.
3. Large shapes from 1, detail from 2.
4. Outlines (depth steps) are moved onto the colour edges of the picture.

Compared on four synthetic scenes with known depth (room, street, portrait, fence) and,
from the second table on, the Middlebury *Motorcycle* stereo pair. `edge` = mean depth
error within 6 px of an outline, `error` = everywhere (both 0..1); `sharp` = share of the
true depth step the map takes at an outline (1 = all); `view` = difference of the
left-eye image from one warped with the true depth, near outlines (0..255, Depth 0.30).

| Four synthetic scenes | error | edge | sharp | view |
| --- | --- | --- | --- | --- |
| 512×288, as for video | 0.087 | 0.156 | 0.29 | 2.28 |
| the same, mean with its mirror image | 0.086 | 0.155 | 0.31 | 2.30 |
| own shape | 0.084 | 0.152 | 0.27 | 2.25 |
| own shape, 768 wide only | 0.125 | 0.169 | 0.41 | 2.38 |
| own shape, 1024 wide only | 0.144 | 0.176 | 0.47 | 2.37 |
| whole picture + 9 tiles | 0.105 | 0.141 | 0.51 | 2.19 |
| mirrored + guided filter | 0.092 | 0.147 | 0.38 | 2.20 |

| With *Motorcycle* | error | edge | sharp | view |
| --- | --- | --- | --- | --- |
| 512×288, as for video | 0.084 | 0.150 | 0.26 | 2.20 |
| both passes joined | 0.079 | 0.130 | 0.50 | 1.97 |
| **both passes joined + colour edges (used)** | **0.079** | **0.121** | **0.67** | **1.88** |

A larger input alone makes outlines sharper but the scene as a whole wrong; mirroring
costs a second pass and gains nothing. The maps the headset makes score the same as these.

**Cost on the Steam Frame:** about 120 ms per picture (100 to 160 ms, 1920×1080 to
2560×1440, landscape and portrait), about 340 ms of CPU time over the cores, 0 ms CPU
afterwards. That is with other work running on the headset; power was not measured
reliably for the same reason.

**Strength:** stills use the same Depth value as video. The mistakes grow in step with it
(`view` 1.3 at 0.20, 1.9 at 0.30, 3.5 at 0.60, 5.4 at 1.00), so a lower value for stills
hides mistakes only by giving less depth.

**Is it good enough?** At the default Depth (0.30): yes for portraits, animals and scenes
with a clear subject; outlines stay clean in both eyes. What can be seen when looking for
it, more so above about 0.60:

- thin things (stems, wires, handlebar levers, bench slats) are only partly in front;
- posts and other straight edges against a busy background can get a slightly jagged side;
- a strong shadow on the ground can be taken for an object and rise a little;
- a tree behind a person can come out nearer than it is;
- hair against a plain background moves partly with the head, partly with the background.

These come from the model, not from the size of the input. Judged on a PC from the two
eyes' images; how it feels in the headset still has to be tried.

## Environment variables

| Variable | Default | Effect |
| --- | --- | --- |
| `PIXELVR_2D3D` | unset (uses `settings.conf`, default On) | Set `1` to force 2D-to-3D on at launch for this session |
| `PIXELVR_2D3D_STRENGTH` | unset (uses `settings.conf`, default `0.30`) | Session override for parallax strength (`0.0` .. `2.0`) until changed in Settings or the dock panel |
| `PIXELVR_2D3D_GPU` | `0` on `aarch64`, `1` elsewhere | Set `1` to try ncnn Vulkan compute; `0` forces ncnn CPU. Without `-DPIXELVR_DEPTH3D_VULKAN=ON` (releases) it is always the CPU |
| `PIXELVR_2D3D_MODEL` | unset (see [Which model is used](#which-model-is-used)) | ncnn model `.param` path |

## In the release

`.github/workflows/release.yml` builds the player with the feature on, converts the
model, tests it, and packs it as `depth3d/` next to the binary. The installer and the
updater copy that folder as a whole (also over an install that has none); uninstalling
removes it.

Measured on the same source, arm64, built and packed as in the release:

| | without | with 2D-to-3D |
| --- | --- | --- |
| Player binary (with FFmpeg and debug info) | 111.5 MB | 113.9 MB (+2.5 MB; 1.4 MB of it is code and data) |
| Model files | - | 12.3 MB (11.4 MB compressed) |
| Release archive | 44.8 MB | 57.3 MB (+12.5 MB) |

**Why the model is in the archive** and not a separate download: it adds 11.4 MB, one
file is downloaded and checked (the archive's sha256), installing from an unpacked
archive works offline, and player and model always match. A separate asset would save
those 11.4 MB per update, but needs its own download, checksum, retry and version
handling in the installer or the player.

**ncnn** (`cmake/Depth3DNcnn.cmake`) is fetched at a commit hash and linked statically:
only the 13 layer types of the model, `Reduction` for models converted before the recipe was
pinned, and the ones ncnn creates internally, no int8 / bf16 / SVE variants, no Vulkan and
glslang. GCC's OpenMP runtime is linked statically too, so the player needs no library it did
not need before. On the headset the maps are byte for byte those of a full ncnn build, for
videos and pictures, at the same speed (same model, 40 video frames each, alternating, with
other work running: median 34 ms against 37 ms; pictures 186 to 205 ms against 184 to 202 ms). Building with Clang, or on a system
without `libgomp.a`, falls back to the shared OpenMP library (CMake warns).

### Which model is used

The first of these; a folder counts only when both the `.param` and the `.bin` are there:

1. `PIXELVR_2D3D_MODEL`, when set
2. `~/.local/share/pixelvr/depth3d/`
3. `depth3d/` next to the player binary (the shipped one)

Videos and pictures use the same loaded model. This is decided at start (`depth3dFindModel` in `src/media/depth3d.cpp`). A model in
`~/.local/share` that was made for an older test build keeps winning over the shipped one,
and works (same weights, slightly different layers); delete that folder to use the shipped
model. Release builds contain only the layers these two need, so another model may be
refused.

A missing, cut off or damaged model never stops the player: videos and pictures stay flat,
the pill goes, Settings shows **Model unavailable** and how to repair it (install the player
again, which brings the shipped model back; for your own model, delete
`~/.local/share/pixelvr/depth3d/` and restart, because it is used first), and the log has the reason
(`2D3D: model load failed: ...`). Files that change while the player runs are tried again.

## Model and licenses

The implementation uses ZipDepth v1.0 `zipdepth_base_npu.pth` (MIT, Fabio Tosi)
and ncnn 20261020 (BSD-3-Clause). Their notices are in
[`THIRD_PARTY_LICENSES.md`](../THIRD_PARTY_LICENSES.md). Model weights and
converted binaries are not committed.

To convert the model yourself (Linux, Python 3.13 with `venv`, `git`, `curl`; only needed
for your own builds):

```sh
python3 -m venv .venv-depth3d
.venv-depth3d/bin/pip install --require-hashes --only-binary :all: -r tools/depth3d/requirements.txt
PYTHON="$PWD/.venv-depth3d/bin/python" PNNX="$PWD/.venv-depth3d/bin/pnnx" \
  tools/depth3d/prepare_zipdepth_model.sh "$HOME/.local/share/pixelvr/depth3d"
```

Everything it downloads is pinned: the packages by version and sha256
(`requirements.txt`), the 27 MB checkpoint by sha256, the ZipDepth source by commit. The
same inputs gave byte-identical files in repeated runs; `zipdepth-512x288.ncnn.sha256`
records them, and the script warns when its result differs. On aarch64 the packages take
about 0.8 GB; on x86_64, torch brings several GB of CUDA libraries along.

`tools/depth3d/check_model.py <model.param> <depth3d_test>` then runs the model through the
player's inference code on a rendered scene and compares the result with the scene's true
depth; then the same scene as a picture (both passes) against the video's map (needs numpy).

When ncnn is updated: change the commit in `cmake/Depth3DNcnn.cmake` and `pnnx` in
`requirements.txt` together, convert, compare the first column of the `.param` file with
`PIXELVR_DEPTH3D_MODEL_LAYERS`, run `check_model.py`, and update the `.sha256` file.

## Build and test on the Steam Frame headset

To test a release package, see [Release test](#release-test) below. To build natively on
SteamOS in your source checkout (with a model in `~/.local/share/pixelvr/depth3d/`), on the
branch that carries the 2D-to-3D work:

```sh
cd ~/Pixel-VR-Player
git fetch origin
git checkout <branch-with-the-2D-to-3D-work>
git pull --ff-only
tools/build.sh -DPIXELVR_ENABLE_DEPTH3D=ON -DPIXELVR_BUILD_TOOLS=ON
```

### Release test

With the `pixelvr-linux-arm64` artifact of a build-only run of the release workflow (start
it by hand with an empty tag; nothing is published), on a headset with the previous
release installed:

1. Move your own model away, so that the shipped one is tested:
   `mv ~/.local/share/pixelvr/depth3d ~/depth3d-own` (skip if the folder does not exist).
2. Unpack the artifact, then `tar xzf pixelvr-linux-arm64.tar.gz` and
   `PixelVRPlayer/install.sh`. Check `ls ~/PixelVRPlayer/depth3d` (three files).
3. Start from Steam, play a flat 2D video, turn on **3D** on the dock. `logs/run.log` must
   have `2D3D: using the shipped depth model` and `2D3D: ZipDepth ready (cpu, ...)`.
4. Compare `depth ... ms` and `depth_fps` of the `PERF 5s:` lines with those of the last test
   build: they should be the same or better. Then open a flat picture and turn **3D** on there:
   the log has `2D3D: picture depth 1024x576 in ... ms` (16:9), about 120 ms.
5. Missing model: `mv ~/PixelVRPlayer/depth3d ~/depth3d-off`, restart. The dock shows the
   normal format pill, Settings says **Model unavailable** and to install the player again,
   videos play and pictures show. Move it back.
6. Damaged model: `truncate -s 5M ~/PixelVRPlayer/depth3d/*.bin`, restart, turn 3D on. No
   crash, 3D becomes unavailable. The same with a picture and **2D to 3D for Pictures** on.
   Run `install.sh` again to repair it.
7. Own model: move the folder of step 1 back, restart. The `using the shipped` line is gone;
   if 3D is unavailable now, that model does not fit this build: Settings says to delete the
   folder and restart.
8. `~/PixelVRPlayer/uninstall.sh` removes `depth3d/` and keeps `~/.local/share/pixelvr`.

### In-headset test plan (1080p & 4K flat videos)

1. Launch normally (no `PIXELVR_2D3D=1` needed) with a 1080p and a 4K flat mono
   video:
   ```sh
   build/bin/pixelvr /path/to/flat-1080p.mp4
   build/bin/pixelvr /path/to/flat-4k.mp4
   ```
2. **Two screens and live hand-over:** open two flat mono videos side by side.
   With saved 3D On, the first eligible video should claim 3D and the second
   should show **`3D: Off`**. Select the second screen and turn 3D on: verify
   the first fades to 2D over ~0.3 s and the second fades in after depth is
   ready, with no restart or playback interruption. The pill should say On
   only for the active screen. Move back before the first fade finishes and
   check that its depth returns smoothly. Switch audio tracks on the active
   video and verify the pill still says On after playback resumes.
   Close the owner and confirm 3D is free; a later eligible video should claim
   it because the saved preference is still On. Turn 3D off on that screen
   and verify the fade.
3. **Tracks → Video Format...:** open the **Tracks** pill (including on a
   single-track video with no subtitles), pick **`Video Format...`**, switch to
   3D SBS and verify the Format pill reverts to **`3D SBS`**, then switch back
   to 2D Flat and verify **`3D: Off / On`** returns.
4. **Live tuning (dock gear & Settings):**
   - Open **Settings › Display & Cinema › 2D to 3D** while a video plays and
     adjust all six sliders live, test **Y** on a slider to reset that row, and
     test **Reset 3D settings**. Also open the panel from the 3D pill gear and
     verify its close button, slider drag, and reset button.
5. **Persistence:** close and reopen the player to confirm `3D: On / Off` and
   slider values persist in `~/.config/pixelvr/settings.conf`.

### Checking `PERF 5s:` metrics

Every 5 seconds during video playback, the log prints a summary line (with no
file names) including the active tuning values when 2D-to-3D is on:

```text
PERF 5s: 2d3d=on (cpu) [str=0.30 plane=0.65 near=0.15% far=0.40% smooth=0.65 edge=0.75] | video dropped/late 0, clock waits 0, presented 125 (25.0/25.00 fps, decode 25.0 fps) | depth 22.10 ms, upload 0.08 ms, depth_fps 12.50
PERF 5s: 2d3d=off | video dropped/late 0, clock waits 0, presented 125 (25.0/25.00 fps, decode 25.0 fps) | depth 0.00 ms, upload 0.00 ms, depth_fps 0.00
```

Compare `video dropped/late`, `clock waits`, and `presented` FPS between
`2d3d=off` and `2d3d=on (cpu)` on both 1080p and 4K clips, and check the tuning
bracket in the log to record the exact slider values you liked best. Missing or
invalid model files leave mono playback running and emit a warning without file
paths.

## Headless tests

The headless suite requires no model or headset. Besides the below it covers the model
search order and damaged model files (`--broken-model <model.param>` adds damaged copies of
a real model), for videos and for pictures. It also runs a mixed folder of pictures and
clips through the app's slideshow, and the image steps for stills. It exercises same-file reopen
and rapid hand-over through the app with synthetic video, plus the worker reset
between dequeue and inference. It also checks ownership rules, settings and
dock controls, model file stamps, disparity and fades, push constants, and GLSL
parity between `shaders/quad.frag`, `shaders/video_quad.frag`, and
`depth3dReferenceWarp`.

```sh
build/bin/depth3d_test --self-test
# or via CTest (registered when PIXELVR_ENABLE_DEPTH3D=ON and PIXELVR_BUILD_TOOLS=ON):
ctest --test-dir build --output-on-failure
```

`tools/pool/install_check.sh` runs the package, install, update and uninstall scripts on
fake files in a temporary home folder.

Full end-to-end ZipDepth inference on the synthetic perspective scene
(`tools/depth3d/render_test_scene.py`), writing reference left/right/depth PPMs:

```sh
tools/depth3d/test_scene.sh \
  "$HOME/.local/share/pixelvr/depth3d/zipdepth-512x288.ncnn.param" \
  /tmp/pixelvr-depth3d-test build/bin/depth3d_test --cpu
```

Still pictures: the time per picture, CPU time while making it and afterwards, and the map
as raw 16-bit; then both eyes' images on a headless Vulkan device against the CPU warp,
portrait, big and curved, with and without composition layers:

```sh
build/bin/depth3d_test --still "$HOME/.local/share/pixelvr/depth3d/zipdepth-512x288.ncnn.param" <out-dir> <picture.ppm ...>
build/bin/music_shimmer_test --pictures <out-dir>
```

Pass `--rgba` to exercise the 512×288 RGBA input path (matching HW decode GPU
readback) instead of the NV12 SW-decode downscale path, or `--gpu` to test ncnn
Vulkan (`-DPIXELVR_DEPTH3D_VULKAN=ON` builds).
