third_party/ffmpeg — the player's own FFmpeg 8.0 with zero-copy V4L2 decode
==========================================================================

What this is
------------
Three patches applied to FFmpeg 8.0 (dmabuf-8.0.patch, av1-8.0.patch, then
wait-8.0.patch) to build the FFmpeg libraries the player ships
(libavcodec.so.62, libavformat.so.62, libavutil.so.60, libswscale.so.9,
libswresample.so.6) for the Steam Frame (Qualcomm "Iris" V4L2-M2M decoder):

  dmabuf-8.0.patch  Adds a `drm_prime` option to {h264,hevc,vp9,av1}_v4l2m2m
                    (av1 once av1-8.0.patch adds that decoder) that
                    exports the decoder's capture buffers as AV_PIX_FMT_DRM_PRIME
                    (AVDRMFrameDescriptor: dmabuf fd + DRM fourcc + format
                    modifier + per-plane offset/pitch + crop). Includes the
                    Qualcomm compressed 10-bit format (Q10C) -> P010 with the
                    UBWC modifier, a capture-format-change state machine for
                    mid-stream resolution changes, and a cap of 20 capture
                    buffers for linear NV12 frames larger than 32 MiB (the
                    Iris firmware rejects more at STREAMON, so 7200x3600 8-bit
                    HEVC never produced a picture: POLLERR on every packet).
                    UBWC Q10C and smaller frames keep up to 32. This lets us import the
                    decoder output straight into Vulkan (zero-copy) and sample
                    it via a VkSamplerYcbcrConversion, which fixes the swscale
                    NV12 chroma issue and unlocks HEVC/10-bit.

  av1-8.0.patch     Adds av1_v4l2m2m, the stateful AV1 decoder ('AV01', one
                    temporal unit per buffer) of SteamOS 0.5.10's in-tree
                    qcom_iris driver. Applied on top of dmabuf-8.0.patch, so
                    it has drm_prime, num_capture_buffers and
                    num_output_buffers like the others; it is registered after
                    libdav1d, which stays the default AV1 decoder. The
                    V4L2_PIX_FMT_AV1 fourcc is defined when the build headers
                    are older than Linux 7.0 (the release container has 6.12).
                    Also:
                    - Empty AV1 capture buffers are given back to the driver.
                      Iris returns one (payload 0, flagged ERROR) for every
                      frame that is decoded but not shown (show_frame = 0);
                      passing it on would show its old pixels again. AV1
                      only, since Iris also empties corrupt or overflowed
                      frames, which H.264 / HEVC / VP9 keep passing on as
                      before. Logged once per decoder at INFO ("empty buffers
                      (frames not shown) given back to the driver").
                    - When the first packet has no sequence header OBU (MP4 /
                      MKV keep it in av1C), the configOBUs from the extradata
                      are sent in front of it, as the stateful decoder needs
                      it in-band.
                    - The capture buffer count is logged at INFO for every
                      decoder ("capture: N buffers (driver minimum M)"), so
                      it shows in the player's log; without drm_prime the
                      minimum is read from V4L2_CID_MIN_BUFFERS_FOR_CAPTURE.

  wait-8.0.patch    Bounds every wait of the V4L2-M2M decoders for the driver.
                    Stock FFmpeg polls the device without a timeout after each
                    packet and while draining: when the driver neither takes
                    the input nor gives a picture, avcodec_send_packet() /
                    avcodec_receive_frame() never return, and the player's
                    decode thread, Play and closing the file hung with them.
                    New decoder option `max_wait` (ms per call, default 100,
                    0 = stock behaviour): after it the call returns EAGAIN and
                    the player's own checks decide. While draining, a driver
                    silent for 2 s counts as at its end. A reinit waits at
                    most 2 s for pictures the caller still holds. Also fixes a
                    busy loop when poll() returned 0 with an old EINTR in
                    errno. Encoders are unchanged.

  dmabuf.patch      The same patch against FFmpeg 7.0 (kept for reference; the
  compat.patch      7.0 series also needed compiler-compat fixes). SteamOS moved
                    to FFmpeg 8 in November 2026, which is why the player now
                    carries its own complete set instead of overriding only
                    libavcodec on top of the system's libraries.

Provenance & license
---------------------
The patches modify FFmpeg's own source files (libavcodec/v4l2_*.c/.h; the AV1
patch also configure, libavcodec/Makefile and libavcodec/allcodecs.c). They are
therefore covered by FFmpeg's license (LGPL v2.1 or later); the resulting
libraries are LGPL. The dmabuf technique (V4L2 VIDIOC_EXPBUF -> dmabuf) was
authored for the MatineeVR project (embedding-shapes/matineevr) as FFmpeg
modifications and is standard practice.

LGPL compliance: keep these patches in the tree and make the corresponding
FFmpeg 8.0 source (ffmpeg.org/releases/ffmpeg-8.0.tar.xz,
sha256 b2751fccb6cc4c77708113cd78b561059b6fa904b24162fa0be2d60273d27b8e) and the
FFmpeg license text available alongside any binary distribution.

How to build (on the Steam Frame, or in the release container)
---------------------------------------------------------------
    bash third_party/ffmpeg/build.sh        # -> ~/ffbuild8/prefix/lib/*.so

Dev run with the patched libraries first on the library path and the dmabuf
path enabled (the devkit launch wrapper does this):

    LD_LIBRARY_PATH=~/ffbuild8/prefix/lib PIXELVR_DRM_PRIME=1 ./pixelvr <clip>

Release builds embed the five libraries into the player binary
(-DPIXELVR_EMBED_FFMPEG_DIR=~/ffbuild8/prefix); at start the player unpacks them
to ~/.cache/pixelvr/ffmpeg/<id>/ and re-executes itself with them on
LD_LIBRARY_PATH (src/app/bundled_ffmpeg.cpp). PIXELVR_SYSTEM_FFMPEG=1 opts out.
