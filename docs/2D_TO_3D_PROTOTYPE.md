# 2D-to-3D prototype status

This branch adds an opt-in, CPU-only image pipeline and headless harness. It is an
image-processing prototype, not yet a player feature: playback does not select it,
and the depth estimate is a deterministic luminance/edge/vertical-position cue,
not learned monocular depth. Do not use its output as a quality reference for
ZipDepth.

The selected next model/runtime remains ZipDepth (MIT weights/code) with ncnn
(BSD-3-Clause). Neither is bundled or linked in this prototype. The `PIXELVR_ENABLE_DEPTH3D`
CMake option is OFF by default; enabling it adds the CPU prototype and
`depth3d_test` without introducing a runtime dependency. The player's existing
video path remains unchanged.

ZipDepth's upstream v1.0 MIT license was checked. To fetch its 27 MB NPU checkpoint
outside the repository (the script verifies SHA-256), run
`tools/depth3d/download_zipdepth_weights.sh`; by default it is saved under
`~/.local/share/pixelvr/depth3d/zipdepth_base_npu.pth`. ncnn is BSD-3-Clause.
The checkpoint still needs upstream ONNX export and pnnx conversion; the current
pipeline does not load it.

When enabled, build using the pool scripts:

```sh
tools/pool/build.sh -DPIXELVR_ENABLE_DEPTH3D=ON
build-pool/bin/depth3d_test 1920 1080 depth3d-output 1.0
```

The test writes left, right, and grayscale depth PPMs for three synthetic frames
and reports depth/warp timings. The current disparity cap is 0.6% of image width
at strength 1, clamped to 12 pixels for this first CPU pass. Before playback
integration, replace the cue estimator with ZipDepth, feed a downscaled frame
copy to the worker without blocking the XR thread, and add an output path that
submits stereo images while preserving the original path when disabled.
