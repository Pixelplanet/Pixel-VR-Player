# 2D-to-3D

This feature converts eligible flat mono video to stereo 3D. Release builds have it,
together with its ZipDepth model (see [In the release](#in-the-release)); it is off
until it is turned on in the player. Your own builds leave it out unless configured with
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
- 360/180, native SBS/TB stereo, web screens, pictures, and music views stay on
  the existing path untouched. Eligible flat mono MediaEngine video can use
  2D-to-3D on any screen, with one shared worker and one active screen at a time.

## In-VR controls

No environment variable is needed once built with `-DPIXELVR_ENABLE_DEPTH3D=ON`
(default is **Off**, remembered in `~/.config/pixelvr/settings.conf`).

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
- Native 3D SBS/TB/FS, 180°/360°, pictures, web screens, music views, and videos
  without a usable model remain ineligible.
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

## Environment variables

| Variable | Default | Effect |
| --- | --- | --- |
| `PIXELVR_2D3D` | unset (uses `settings.conf`, default Off) | Set `1` to force 2D-to-3D on at launch for this session |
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
only the 13 layer types of the model and the ones ncnn creates internally, no int8 / bf16
/ SVE variants, no Vulkan and glslang. GCC's OpenMP runtime is linked statically too, so
the player needs no library it did not need before. Building with Clang, or on a system
without `libgomp.a`, falls back to the shared OpenMP library (CMake warns).

### Which model is used

The first of these; a folder counts only when both the `.param` and the `.bin` are there:

1. `PIXELVR_2D3D_MODEL`, when set
2. `~/.local/share/pixelvr/depth3d/`
3. `depth3d/` next to the player binary (the shipped one)

This is decided at start (`depth3dFindModel` in `src/media/depth3d.cpp`). A model in
`~/.local/share` that was made for an older test build keeps winning over the shipped one;
delete that folder to use the shipped model. Release builds contain only the layers of the
shipped model, so another model may be refused.

A missing, cut off or damaged model never stops the player: the feature shows as
unavailable, and the log has the reason (`2D3D: model load failed: ...`).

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
depth (needs numpy).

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
   build: they should be the same or better.
5. Missing model: `mv ~/PixelVRPlayer/depth3d ~/depth3d-off`, restart. The dock shows the
   normal format pill, Settings says the model was not found, videos play. Move it back.
6. Damaged model: `truncate -s 5M ~/PixelVRPlayer/depth3d/*.bin`, restart, turn 3D on. No
   crash, 3D becomes unavailable. Run `install.sh` again to repair it.
7. Own model: move the folder of step 1 back, restart. The `using the shipped` line is gone;
   if 3D is unavailable now, that model does not fit this build: delete it.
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
a real model). It exercises same-file reopen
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

Pass `--rgba` to exercise the 512×288 RGBA input path (matching HW decode GPU
readback) instead of the NV12 SW-decode downscale path, or `--gpu` to test ncnn
Vulkan (`-DPIXELVR_DEPTH3D_VULKAN=ON` builds).
