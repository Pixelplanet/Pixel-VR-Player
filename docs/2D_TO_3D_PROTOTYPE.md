# 2D-to-3D prototype

This is a playable, experimental path for flat mono video. It is compiled out by
default (`-DPIXELVR_ENABLE_DEPTH3D=ON` enables it). When enabled and
`PIXELVR_2D3D=1`:

- **Video stays on its normal path unchanged** — including zero-copy hardware
  decode (`h264_v4l2m2m` / `hevc_v4l2m2m` / `vp9_v4l2m2m` / `av1_v4l2m2m` →
  dma-buf). Playback runs at the video's own frame rate regardless of how fast
  depth maps arrive.
- **Cheap low-res feed to the depth worker:**
  - On hardware decode, `VulkanRenderer::resolveFrame()` blits the visible crop
    of the already-resolved RGBA mip chain into a 512×288 RGBA8 buffer on its
    own async command buffer only when the worker is ready (~20 times/s), and
    `takeDepthGrab()` reads it non-blockingly after the resolve fence signals.
  - On software decode, the decoded NV12 frame is moved to the worker and
    downscaled directly to 512×288 planar RGB in a single pass (~14× fewer
    pixels than full-res 1080p RGB conversion).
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
    to the new depth map over ~4–5 XR frames (or snaps immediately on a scene
    cut).
  - Both flat video shaders (`quad.frag` for CPU NV12 and `video_quad.frag` for
    hardware dma-buf) perform a 6-step occlusion-aware parallax search per eye
    with a disocclusion cliff guard and a 2% horizontal border fade to limit
    edge stretching and keep the screen border clean.
  - When OpenXR screen composition layers are active, the screen layer renders
    the left and right eye views side-by-side and submits per-eye composition
    layers so video and subtitles stay crisp.
- **Comfort defaults:**
  - Default strength is `0.5` (`PIXELVR_2D3D_STRENGTH`, clamped to `0..2`),
    about half of the earlier prototype's `1.0` (~0.3% of screen width per eye,
    0.6% binocular range at default strength).
  - Zero-disparity plane sits at `0.85` of normalized depth, pushing most of the
    scene comfortably behind the screen plane with minimal negative parallax.
  - Hard disparity cap limits shift to at most `0.6%` of screen width per eye
    (`1.2%` binocular total) and negative parallax to `0.15%` per eye (`0.3%`
    binocular) even at `PIXELVR_2D3D_STRENGTH=2.0`.
- 360/180, native SBS/TB stereo, secondary screens, web screens, and music
  views stay on the existing path untouched.

## Environment variables

| Variable | Default | Effect |
| --- | --- | --- |
| `PIXELVR_2D3D` | unset (off) | Set `1` to enable 2D-to-3D for flat mono video on screen 1 |
| `PIXELVR_2D3D_STRENGTH` | `0.5` | Parallax strength (`0.0` .. `2.0`, subject to comfort cap) |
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
git checkout agent/j-20261215-124609-218b
git pull --ff-only
tools/build.sh -DPIXELVR_ENABLE_DEPTH3D=ON -DPIXELVR_BUILD_TOOLS=ON
```

### A/B playback test (compare smoothness and comfort)

Baseline without 2D-to-3D (note the `PERF 5s:` lines in the log):

```sh
build/bin/pixelvr /path/to/flat-1080p.mp4
```

With 2D-to-3D enabled (defaults: ncnn CPU on aarch64, strength `0.5`, model from
`~/.local/share/pixelvr/depth3d/zipdepth-512x288.ncnn.param`, hardware decode
active):

```sh
PIXELVR_2D3D=1 build/bin/pixelvr /path/to/flat-1080p.mp4
```

Optional tuning overrides:

```sh
# Slightly stronger or gentler depth (clamped to 0..2, hard-capped at 1.2% binocular)
PIXELVR_2D3D=1 PIXELVR_2D3D_STRENGTH=0.7 build/bin/pixelvr /path/to/flat-1080p.mp4

# Try Vulkan ncnn backend instead of default CPU on aarch64
PIXELVR_2D3D=1 PIXELVR_2D3D_GPU=1 build/bin/pixelvr /path/to/flat-1080p.mp4
```

### Checking `PERF 5s:` metrics

Every 5 seconds during video playback (both with and without `PIXELVR_2D3D=1`),
the log prints a directly comparable summary line (with no file names):

```text
PERF 5s: 2d3d=on (cpu) | video dropped/late 0, clock waits 0, presented 150 (30.0/30.00 fps, decode 30.0 fps) | depth 28.40 ms, upload 0.08 ms, depth_fps 19.60
PERF 5s: 2d3d=off | video dropped/late 0, clock waits 0, presented 150 (30.0/30.00 fps, decode 30.0 fps) | depth 0.00 ms, upload 0.00 ms, depth_fps 0.00
```

Compare `video dropped/late`, `clock waits`, and `presented` FPS between
`2d3d=off` and `2d3d=on (cpu)`, and verify `upload` stays well under 1 ms.
Missing or invalid model files leave mono playback running and emit a warning
without file paths.

## Headless image and self-test check

`depth3d_test` runs built-in orthoscopic stereo-sign, disparity-cap, and
scene-cut checks, then runs ZipDepth on the synthetic perspective scene
(`tools/depth3d/render_test_scene.py`) and writes reference left/right/depth
PPMs using the CPU mirror of the flat-video parallax shader:

```sh
tools/depth3d/test_scene.sh \
  "$HOME/.local/share/pixelvr/depth3d/zipdepth-512x288.ncnn.param" \
  /tmp/pixelvr-depth3d-test build/bin/depth3d_test --cpu
```

Pass `--rgba` to exercise the 512×288 RGBA input path (matching HW decode GPU
readback) instead of the NV12 SW-decode downscale path, or `--gpu` to test ncnn
Vulkan. On this x86_64 sandbox (CPU ncnn), `depth3d_test` measured ~24.5–27.1 ms
per depth map (~37–41 maps/s) on the 512×288 RGBA path and ~25.1–30.4 ms
(~33–40 maps/s) on the 1080p NV12 path, with zero per-frame CPU warp.
