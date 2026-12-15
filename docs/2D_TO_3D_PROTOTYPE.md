# 2D-to-3D prototype

This is a playable, experimental path for flat mono video. It is compiled out by
default (`-DPIXELVR_ENABLE_DEPTH3D=ON` enables it; when compiled out, the player
is completely unchanged). With the feature compiled in and the ZipDepth model
installed:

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
    leaves Adreno 750 free for VR rendering; set `PIXELVR_2D3D_GPU=1` to try
    Vulkan).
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
- 360/180, native SBS/TB stereo, secondary screens, web screens, pictures, and
  music views stay on the existing path untouched.

## In-VR controls

No environment variable is needed once built with `-DPIXELVR_ENABLE_DEPTH3D=ON`
(default is **Off**, remembered in `~/.config/pixelvr/settings.conf`).

### Dock toggle (`3D: Off` / `3D: On`)

- On the **main screen (Screen 1)** while playing a **flat 2D mono video** with
  the model installed, the dock's **Format pill** becomes **`3D: Off`** /
  **`3D: On`** (lit with an accent rim when on).
- Tapping it toggles 2D-to-3D immediately and fades the disparity in or out
  smoothly over ~0.3 s.
- On every other video (native 3D SBS/TB/FS, 180°/360°, secondary screens,
  pictures, web screens, or if the model is missing), the Format pill behaves
  identically to a normal build.
- Because a side-by-side or VR file misdetected as flat 2D must still be
  fixable, the **Tracks** pill menu adds a **`Video Format...`** row on every
  video screen (even single-track videos with no subtitles) that opens the
  standard **3D / VR Format** menu. All other dock pills (including **Loop**)
  stay in place.

### Live tuning sliders (`Settings > Display & Cinema > 2D to 3D`)

All tuning sliders apply **live while the video plays** behind the settings
panel, save to `settings.conf`, and support clicking individual steps, Left /
Right stepping, **Y (`Options`)** to reset the highlighted slider to its
default, and a **`Reset to Defaults`** row to restore all tuning sliders at once.

| Slider | Range | Default | What it controls |
| --- | --- | --- | --- |
| **Depth Strength** | `0.00` .. `2.00` | **`0.40`** | Overall disparity multiplier (0.00 = flat, 1.00 = 0.6%/eye raw range). |
| **Screen Plane** | `10% front` .. `70% front` (`zeroPlane` `0.90` .. `0.30`) | **`35% front`** (`0.65`) | Which depth sits at the screen plane (0 disparity). Higher = more of the scene pops out in front and less pushes behind. |
| **Pop-out Limit** | `0.00%` .. `1.00%` / eye (9 steps starting at `0.00%`, `0.05%`, `0.10%`) | **`0.25%`** / eye | Hard safety ceiling on crossed (near) disparity in front of the screen. Only clamps above the current Strength (~`0.08%` at default `0.40`); primarily acts at higher Strength or more forward Screen Plane (or when lowered to `0.00%`–`0.05%`). |
| **Background Limit** | `0.05%` .. `1.00%` / eye (9 steps starting at `0.05%`, `0.10%`, `0.15%`) | **`0.40%`** / eye | Hard safety ceiling on uncrossed (far) disparity behind the screen. Only clamps above the current Strength (~`0.16%` at default `0.40`); primarily acts at higher Strength to prevent eye divergence (or when lowered to `0.05%`–`0.15%`). |
| **Depth Smoothing** | `Off` .. `Max` (`0.00` .. `1.00`) | **`Medium`** (`0.50`) | Temporal smoothing speed (controls both worker IIR alpha and GPU depth cross-fade duration; scene cuts still snap). |
| **Edge Softness** | `Off` .. `Max` (`0.00` .. `1.00`) | **`Medium`** (`0.50`) | Disocclusion cliff guard threshold (`1.0` off → `0.15` medium → `0.02` max) and horizontal border fade (`1%` → `2%` → `3%`). |

### Why these defaults were chosen

The earlier prototype used `strength = 0.50`, `zeroPlane = 0.85` (15% front),
`farCap = 0.60%/eye`, and `nearCap = 0.15%/eye`. On-headset feedback on a 25 fps
flat clip reported smooth playback (0 dropped frames, ~22 ms depth) but noted
eye fatigue from too much background depth and asked for slightly less depth
behind, a bit more in front, and slightly less overall.

Because `dampNear()` compresses the 95th depth percentile to ~0.89, a fixed
zero-plane at `0.85` pushed almost the entire scene behind the screen (~0.255%
per eye uncrossed vs ~0.012% per eye crossed at p95). The new defaults address
all three points directly:

- **~39% less depth behind the screen:** shifting `zeroPlane` from `0.85` to
  `0.65` (`35% front`, ~24% reduction on its own) together with lowering
  `strength` from `0.50` to `0.40` (~20% overall) lowers far background shift
  at `d = 0` from `0.255%/eye` to `0.156%/eye`.
- **Gentle foreground presence in front of the screen:** at `d = 0.89` (p95),
  foreground now sits at `+0.058%/eye` (`+0.084%/eye` at `d = 1.0`).
- **~20% less total disparity:** overall range drops from `0.30%/eye` (`0.60%`
  binocular) to `0.24%/eye` (`0.48%` binocular).
- **Non-clipping safety ceilings at default Strength:** the default **Pop-out
  Limit** (`0.25%/eye`, up from `0.15%`) and **Background Limit** (`0.40%/eye`,
  down from `0.60%`) intentionally sit above the default `strength = 0.40`
  peaks (`+0.084%` / `-0.156%`) so the default depth gradient is not flattened;
  they kick in as comfort ceilings when testing higher **Depth Strength**
  (`> ~1.0`) or pushing **Screen Plane** further forward, while the low steps
  (`0.00%`–`0.15%`) allow explicit clamping even at default strength.

### Test-only dock 3D tuning strip (`PIXELVR_2D3D_TUNING=1`)

For quick live testing without opening Settings every time, launch with
`PIXELVR_2D3D_TUNING=1`:

```sh
PIXELVR_2D3D_TUNING=1 build/bin/pixelvr /path/to/flat-video.mp4
```

- Adds a compact frosted tuning strip right above the transport dock (stacking
  above the folder filmstrip when the filmstrip is shown), visible only while
  the dock is visible and the selected screen has 2D-to-3D available. Never
  shown without `PIXELVR_2D3D_TUNING=1` and has no Settings row.
- Exposes all six tuning sliders (**Depth Strength**, **Screen Plane**,
  **Pop-out Limit**, **Background Limit**, **Depth Smoothing**, **Edge
  Softness**) with live printed values, click-to-step and continuous laser drag,
  plus a **Reset** button.
- Shares the exact same slider state and `settings.conf` persistence as
  **Settings › Display & Cinema › 2D to 3D** (changes apply live immediately
  and save on click / drag release, and both UIs stay in sync).

## Environment variables

| Variable | Default | Effect |
| --- | --- | --- |
| `PIXELVR_2D3D` | unset (uses `settings.conf`, default Off) | Set `1` to force 2D-to-3D on at launch for this session |
| `PIXELVR_2D3D_STRENGTH` | unset (uses `settings.conf`, default `0.40`) | Session override for parallax strength (`0.0` .. `2.0`) until changed in Settings or the tuning strip |
| `PIXELVR_2D3D_TUNING` | unset (off) | Test-only: set `1` to show the live 3D tuning slider strip above the dock while playing eligible flat video |
| `PIXELVR_2D3D_GPU` | `0` on `aarch64`, `1` elsewhere | Set `1` to try ncnn Vulkan compute; `0` forces ncnn CPU |
| `PIXELVR_2D3D_MODEL` | `~/.local/share/pixelvr/depth3d/zipdepth-512x288.ncnn.param` | Override ncnn model `.param` path |

## Model and licenses

The implementation uses ZipDepth v1.0 `zipdepth_base_npu.pth` (MIT, Fabio Tosi)
and ncnn 20261020 (BSD-3-Clause). Their notices are in
[`THIRD_PARTY_LICENSES.md`](../THIRD_PARTY_LICENSES.md). Model weights and
converted binaries are not committed. `tools/depth3d/download_zipdepth_weights.sh`
downloads the 27 MB upstream checkpoint and verifies its pinned SHA-256.

To prepare the static 512×288 ncnn files on a Linux machine with Python and
`pnnx` (skip if `~/.local/share/pixelvr/depth3d/` is already populated on the
headset):

```sh
python3 -m venv .venv-depth3d
. .venv-depth3d/bin/activate
python -m pip install torch torchvision onnx onnxscript onnxsim pnnx
PYTHON="$PWD/.venv-depth3d/bin/python" \
PNNX="$PWD/.venv-depth3d/bin/pnnx" \
tools/depth3d/prepare_zipdepth_model.sh "$HOME/.local/share/pixelvr/depth3d"
```

## Build and test on the Steam Frame headset

Build natively on SteamOS in `~/pvr-d1` (model already in
`~/.local/share/pixelvr/depth3d/`):

```sh
cd ~/pvr-d1
git fetch origin
git checkout agent/j-20261215-144756-5d4a
git pull --ff-only
tools/build.sh -DPIXELVR_ENABLE_DEPTH3D=ON -DPIXELVR_BUILD_TOOLS=ON
```

### In-headset test plan (1080p & 4K flat videos)

1. Launch normally (no `PIXELVR_2D3D=1` needed) with a 1080p and a 4K flat mono
   video:
   ```sh
   build/bin/pixelvr /path/to/flat-1080p.mp4
   build/bin/pixelvr /path/to/flat-4k.mp4
   ```
2. **Dock toggle & fade:** verify the dock's Format pill reads **`3D: Off`** on
   Screen 1, toggles smoothly to **`3D: On`** (accent rim, ~0.3 s disparity fade
   in) and back to **`3D: Off`** (~0.3 s fade out).
3. **Tracks → Video Format...:** open the **Tracks** pill (including on a
   single-track video with no subtitles), pick **`Video Format...`**, switch to
   3D SBS and verify the Format pill reverts to **`3D SBS`**, then switch back
   to 2D Flat and verify **`3D: Off / On`** returns.
4. **Live tuning (Settings & optional dock strip):**
   - Open **Settings › Display & Cinema › 2D to 3D** while a video plays and
     adjust all six sliders live, test **Y** on a slider to reset that row, and
     test **Reset to Defaults**.
   - For faster testing directly from the dock, relaunch with
     `PIXELVR_2D3D_TUNING=1 build/bin/pixelvr /path/to/flat-1080p.mp4`, drag and
     click-to-step the sliders above the dock (and with a folder filmstrip open
     to verify stacking), click **Reset**, and confirm Settings shows the exact
     same values.
5. **Persistence:** close and reopen the player to confirm `3D: On / Off` and
   slider values persist in `~/.config/pixelvr/settings.conf`.

### Checking `PERF 5s:` metrics

Every 5 seconds during video playback, the log prints a summary line (with no
file names) including the active tuning values when 2D-to-3D is on:

```text
PERF 5s: 2d3d=on (cpu) [str=0.40 plane=0.65 near=0.25% far=0.40% smooth=0.50 edge=0.50] | video dropped/late 0, clock waits 0, presented 125 (25.0/25.00 fps, decode 25.0 fps) | depth 22.10 ms, upload 0.08 ms, depth_fps 12.50
PERF 5s: 2d3d=off | video dropped/late 0, clock waits 0, presented 125 (25.0/25.00 fps, decode 25.0 fps) | depth 0.00 ms, upload 0.00 ms, depth_fps 0.00
```

Compare `video dropped/late`, `clock waits`, and `presented` FPS between
`2d3d=off` and `2d3d=on (cpu)` on both 1080p and 4K clips, and check the tuning
bracket in the log to record the exact slider values you liked best. Missing or
invalid model files leave mono playback running and emit a warning without file
paths.

## Headless tests

Pure unit tests (no model required — settings round-trip and session env-override
checks in a scratch `HOME`, model file stamp detection, disparity mapping and
caps, push-constant packing, smooth fade, renderer slot state machine, reference
warp sign/caps, and GLSL shader parity between `shaders/quad.frag`,
`shaders/video_quad.frag`, and `depth3dReferenceWarp`):

```sh
build/bin/depth3d_test --self-test
# or via CTest (registered when PIXELVR_ENABLE_DEPTH3D=ON and PIXELVR_BUILD_TOOLS=ON):
ctest --test-dir build --output-on-failure
```

Full end-to-end ZipDepth inference on the synthetic perspective scene
(`tools/depth3d/render_test_scene.py`), writing reference left/right/depth PPMs:

```sh
tools/depth3d/test_scene.sh \
  "$HOME/.local/share/pixelvr/depth3d/zipdepth-512x288.ncnn.param" \
  /tmp/pixelvr-depth3d-test build/bin/depth3d_test --cpu
```

Pass `--rgba` to exercise the 512×288 RGBA input path (matching HW decode GPU
readback) instead of the NV12 SW-decode downscale path, or `--gpu` to test ncnn
Vulkan.
