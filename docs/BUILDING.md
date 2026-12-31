# Building Pixel VR Player

[Back to the main page](../README.md) · [Install](INSTALL.md) · [Guide](GUIDE.md)

For developers. To use the player you do not need any of this: see [INSTALL.md](INSTALL.md).

- [At a glance](#at-a-glance)
- [Repository layout](#repository-layout)
- [What you need](#what-you-need)
- [Build](#build)
- [Cross-compile for the Steam Frame](#cross-compile-for-the-steam-frame)
- [Package a release](#package-a-release)
- [Deploy to the Steam Frame](#deploy-to-the-steam-frame)
- [Tests](#tests)
- [Names of test clips](#names-of-test-clips)
- [Codecs](#codecs)
- [Environment variables](#environment-variables)
- [Plugins](#plugins)
- [Design notes](#design-notes)

## At a glance

- **Platform:** SteamOS (Arch Linux, ARM64) on Snapdragon 8 Gen 3
- **Stack:** C++20 · OpenXR (SteamVR runtime) · Vulkan · FFmpeg (V4L2 M2M hardware decoding)
- **Targets:** native Linux `x86_64` (for development on a desktop, streamed with SteamVR) and `aarch64` (runs directly on the
  headset's SteamOS)
- **Rendering:** per-eye Vulkan rendering with a shared depth buffer. Flat screens and menus are OpenXR composition layers.
- **Video:** hardware decoding (`h264_v4l2m2m`, `hevc_v4l2m2m`, `vp9_v4l2m2m`, `av1_v4l2m2m`) with zero-copy dma-buf import, and an
  audio master clock.
- **Controllers:** native Steam Frame support (`XR_VALVE_frame_controller_interaction`) with the runtime's own render model,
  animated buttons included. Buttons are SteamVR actions, so users bind them in SteamVR.

## Repository layout

```
src/
  app/       app lifecycle, configuration, wiring, queues, vault, file operations
  gfx/       Vulkan device (from OpenXR), render passes, pipelines, projection (flat, 180°, 360°), all drawing
  media/     demuxing, decoding, frame queue, A/V clock, audio, subtitles, pictures, lyrics, HDR, 2D to 3D
  net/       network shares and server discovery
  plugins/   plugin host and plugin repository
  ui/        file browser, settings, thumbnails, button labels
  util/      logging, math, small helpers
  xr/        OpenXR instance, session, swapchains, frame loop, input
browser/     the helper that shows web pages (drives the installed Chromium)
plugins/     the first plugins and the plugin SDK (MIT License)
shaders/     GLSL sources, compiled to SPIR-V when building
cmake/       toolchain and shader helpers
third_party/ patched FFmpeg build, licenses
tools/       build, install, deploy and test programs
```

## What you need

On Windows use **WSL2 (Ubuntu 22.04 or newer)** or a Linux container. Install:

```bash
sudo apt update
sudo apt install -y build-essential cmake ninja-build git pkg-config \
    libvulkan-dev vulkan-tools glslang-tools spirv-tools \
    libx11-dev libxrandr-dev libxxf86vm-dev mesa-common-dev libgl1-mesa-dev \
    libavcodec-dev libavformat-dev libavutil-dev libswscale-dev libswresample-dev \
    libssl-dev libfreetype-dev libpulse-dev libsmbclient-dev libssh-dev \
    libcurl4-openssl-dev libass-dev libturbojpeg0-dev libmbedtls-dev
```

`libssl-dev` is required. The others of the last two lines switch parts of the player on: menus and text (`libfreetype-dev`), sound
(`libpulse-dev`), SMB, SFTP and WebDAV shares (`libsmbclient-dev`, `libssh-dev`, `libcurl4-openssl-dev`), styled subtitles
(`libass-dev`), web pages (`libturbojpeg0-dev`) and the Watch Together plugin (`libmbedtls-dev`). On Debian `tools/pool/setup.sh` installs everything, the needs of
the tests included.

The OpenXR loader is fetched and built from source with CMake `FetchContent`, so no OpenXR package is needed. It is built
**statically** into the program (no `libopenxr_loader.so` to ship) and for the **xlib** presentation backend only (XCB and Wayland
are off), so the `libx11` and `mesa` headers above are the only windowing packages it needs.

> On WSL, VS Code cannot answer `sudo`'s password prompt. Run apt as root instead:
> `wsl -u root -- apt-get install -y ...`.

To run the player you need the SteamVR OpenXR runtime, Vulkan and FFmpeg with the V4L2 M2M decoders. Releases bring their own
FFmpeg. For zero-copy decoding with your own build, build the patched FFmpeg into `~/ffbuild`
(`bash third_party/ffmpeg/build.sh ~/ffbuild`): `run.sh` picks it up when it is there. Otherwise the system's FFmpeg is used, with color conversion on the CPU.

## Build

For the computer you are on (to test with SteamVR streaming):

```bash
./tools/build.sh            # configures + builds build/ for host arch
```

For the Steam Frame:

```bash
./tools/build.sh --aarch64  # configures + builds build-aarch64/
```

CMake options go straight through `build.sh`. The 2D to 3D conversion is on in releases and off by default in your own builds. It
needs the ZipDepth model files at run time (see [2D_TO_3D_PROTOTYPE.md](2D_TO_3D_PROTOTYPE.md)):

```bash
./tools/build.sh -DPIXELVR_ENABLE_DEPTH3D=ON        # host build with 2D-to-3D
./tools/build.sh --aarch64 -DPIXELVR_ENABLE_DEPTH3D=ON   # the same for the Steam Frame
```

## Cross-compile for the Steam Frame

Two ways, the more reliable one first:

1. **Device sysroot (recommended).** Copy the headset's own libraries, so the program links against exactly the FFmpeg, Vulkan and
   X11 versions it will load:

   ```bash
   ./tools/fetch-sysroot.sh steamos@frame        # rsyncs into ./sysroot
   PIXELVR_SYSROOT="$PWD/sysroot" ./tools/build.sh --aarch64
   ```

2. **Debian / Ubuntu arm64 multiarch (quick check).** Add the arm64 ports archive, install the `:arm64` `-dev` packages, then build
   without a sysroot:

   ```bash
   sudo dpkg --add-architecture arm64
   # add http://ports.ubuntu.com/ubuntu-ports/ as an arm64 source, then:
   sudo apt-get update
   sudo apt-get install -y g++-aarch64-linux-gnu \
       libavcodec-dev:arm64 libavformat-dev:arm64 libavutil-dev:arm64 \
       libswscale-dev:arm64 libswresample-dev:arm64 \
       libvulkan-dev:arm64 libx11-dev:arm64 libxrandr-dev:arm64 libxxf86vm-dev:arm64 \
       libssl-dev:arm64
   ./tools/build.sh --aarch64
   ```

   Ubuntu's arm64 FFmpeg can have other library versions than the headset. If the app cannot load a library on the headset, use the
   sysroot. This is only a check that the code compiles: menus, sound and network shares are left out. Sound (`libpulse-dev`)
   cannot be added, because its glib packages cannot be installed for two architectures at once. The sysroot build brings it back.

## Package a release

Releases are built automatically: `.github/workflows/release.yml` builds on an ARM64 runner in a Debian 13 container, compiles the
player against its own FFmpeg 8.0 (`third_party/ffmpeg`, embedded into the program, so SteamOS's FFmpeg version does not matter) and
attaches `pixelvr-linux-arm64.tar.gz` to the release of each `v*` tag. To package a local build by hand:

```bash
./tools/package-release.sh build-aarch64 pixelvr-linux-arm64.tar.gz
```

## Deploy to the Steam Frame

The full walkthrough is in [deploy-to-steam-frame.md](deploy-to-steam-frame.md) (options, choice of runtime, troubleshooting,
taking screenshots). In short, after pairing once in Developer Mode:

- **With a window (easiest to start):** `./tools/stage.sh` puts `dist/PixelVRPlayer/` together. Upload it in the **SteamOS Devkit
  Client** (Runtime: *Steam Linux Runtime 3.0 ARM64 (Sniper)*, Start Command: `pixelvr`).
- **With one command (easiest to repeat):** copies the program and shaders and starts it in the headset:

  ```bash
  ./tools/deploy.sh --launch -- /home/steamos/Videos/clip_360_tb.mp4
  # override the target with --host steamos@<ip> or FRAME_HOST
  ```

Either way the app appears in **Steam > Library > Non-Steam** as **Pixel VR Player**. To run it by hand over SSH for debugging:

```bash
ssh steamos@frame '~/devkit-game/PixelVRPlayer/launch.sh /path/to/video.mp4'
```

## Tests

Most of the player is tested without a headset: decoding, menus, drawing (on a software Vulkan driver), file operations, the vault
and plugins. [tools/pool/README.md](../tools/pool/README.md) explains `tools/pool/build.sh` and `tools/pool/test.sh`.
[tools/nettest/README.md](../tools/nettest/README.md) covers network shares with real local servers.

## Names of test clips

The player reads the format from the file name, so name test clips like this (or use a plain 2D clip for a flat screen):

| File name contains | Projection | Stereo |
|---|---|---|
| `360` with `_sbs` / `_lr` | 360° | side by side |
| `360` with `_tb` / `_ou` | 360° | top-bottom |
| `180` or `vr180`, with `_tb` / `_ou` for top-bottom | 180° | side by side, or top-bottom |
| `fisheye`, `fisheye190`, `rf52`, `mkx200`, `mkx220`, `vrca220`, ... | 180° fisheye with that lens angle | side by side |
| (none) | flat | 2D |

Without a hint in the name, the format comes from the file's own 3D / VR metadata (MKV `StereoMode`, MP4 stereo and spherical boxes),
from the shape of the picture, or from the picture itself (the two halves of a 3D frame nearly match). A format chosen by hand is
remembered for each file, also after renaming it. More on fisheye: [VR_FISHEYE.md](VR_FISHEYE.md).

## Codecs

- **H.264, HEVC, VP9 and AV1** play on the hardware decoder (4:2:0, 8-bit), except **VP9 up to 1080p** (1920x1088 pixels), which is
  decoded on the CPU: the Frame's VP9 hardware session reported decode errors and made short `.webm` clips jump back on the timeline.
  Bigger VP9 stays on the hardware.
- 10-bit HEVC Main10 and AV1 Main use the zero-copy path too (P010 with UBWC). 4:4:4, 4:2:2, 12-bit, H.264 High 10 and 10-bit VP9
  are decoded on the CPU.
- If the hardware decoder does not start, AV1 plays in software (dav1d) up to about 8K30 (10-bit: 4K60), the other codecs up to 4K60.
- Whatever the codec: a hardware session that reports repeated decode errors (3 within 2 s) is replaced by software at the current
  position, once, if software can keep up. That file then stays in software until the player restarts (log: `reopening the video in
  software`).
- HDR10 (PQ) and HLG are converted to SDR once per frame: [HDR_TO_SDR.md](HDR_TO_SDR.md).

## Environment variables

For Steam, put them in the launch options before `%command%`.

| Variable | Effect |
| --- | --- |
| `PIXELVR_LOG=debug` | more lines in the log (`trace`, `debug`, `info`, `warn`, `error`) |
| `PIXELVR_LOG_DETAILED=1` | the log names files, folders, addresses and titles, like Settings > Plugins & Logs > Detailed Logs. Without it the log names none of these and says nothing about the vault. Turn it off again before you share a log |
| `PIXELVR_FORCE_SW=1` | decode everything in software |
| `PIXELVR_AV1_SW=1` | decode only AV1 in software |
| `PIXELVR_AV1_10BIT_SW=1` | decode only 10-bit AV1 in software |
| `PIXELVR_VP9_SW=1` / `PIXELVR_VP9_HW=1` | force VP9 onto the CPU / the hardware decoder at any size (default: CPU up to 1080p; with both set, software wins) |
| `PIXELVR_FLAT_MSAA=1` | edge smoothing also around flat screens (default: off, saves power) |
| `PIXELVR_RESOLVE_HALF=0` | always convert videos at full size (default: at the size the screen needs, saves power) |
| `PIXELVR_FRAME_STEP=0` | hide the frame-step buttons |
| `PIXELVR_2D3D=1`, `PIXELVR_2D3D_STRENGTH`, `PIXELVR_2D3D_GPU`, `PIXELVR_2D3D_MODEL` | 2D to 3D: see [2D_TO_3D_PROTOTYPE.md](2D_TO_3D_PROTOTYPE.md) |

## Plugins

A plugin is a program of its own that talks to the player over standard input and output. [`plugins/example`](../plugins/example) shows
what one can see and do, [`plugins/sdk`](../plugins/sdk) has the header for C++. Both, and the other plugins in this repository, are
under the [MIT License](../plugins/LICENSE), so your own plugin can have any license. The plugins are built together with the player
into `build/plugins/`. Pack one for installing:

```bash
tools/package-plugin.sh build/plugins/example dist/
```

Open the resulting `.pvrplugin` file in the player's Files to install it. The plugins that the player offers for download are in the
[plugin repository](https://github.com/Pixelplanet/Pixel-VR-Player-Plugins).

## Design notes

How single functions work inside, and why:

- [VR_FISHEYE.md](VR_FISHEYE.md): fisheye and wide-angle VR video
- [HDR_TO_SDR.md](HDR_TO_SDR.md): the HDR conversion
- [2D_TO_3D_PROTOTYPE.md](2D_TO_3D_PROTOTYPE.md): 2D to 3D, its model and settings
- [FRAME_STEP.md](FRAME_STEP.md): frame stepping and live scrubbing
- [PASSTHROUGH.md](PASSTHROUGH.md): the real room
- [PICTURE_VIEWER.md](PICTURE_VIEWER.md): pictures, slideshows, Play Folder
- [MUSIC_PLAYER.md](MUSIC_PLAYER.md): the music player
- [WATCH_TOGETHER.md](WATCH_TOGETHER.md): the Watch Together plugin and its protocol
