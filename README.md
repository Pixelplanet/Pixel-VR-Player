<p align="center">
  <img src="assets/hero.png" width="100%" alt="Pixel VR Player" />
</p>

# Pixel VR Player

A native VR video player for the **Valve Steam Frame**, playing flat 2D, 180°, and
360° video (mono and stereoscopic 3D) from local storage and the local network, plus
pictures and slideshows, music, YouTube and a full web browser on floating screens.

- **Platform:** SteamOS (Arch Linux, ARM64) on Snapdragon 8 Gen 3
- **Stack:** C++20 · OpenXR (SteamVR runtime) · Vulkan · FFmpeg (V4L2 M2M HW decode)
- **Targets:** native Linux `x86_64` (for SteamVR-streamed desktop dev) and
  `aarch64` (on-device, run directly on the SteamOS host)

> Status: **Feature-complete player.** OpenXR + Vulkan per-eye rendering with a
> shared depth buffer; hardware video decode (`h264_v4l2m2m` / `hevc_v4l2m2m` →
> NV12) with zero-copy dma-buf import; flat / 180° / 360° projection and mono /
> SBS (including half-SBS) / TB stereo, auto-detected from the filename; fisheye and
> wide-angle VR video (180–220° circles, or the equirectangular span the file's
> metadata gives) with a per-file Fisheye row in the 3D / VR Format menu; spatial
> audio with a master clock. In-headset UI: file browser (with file type and
> size), transport bar, settings menu, downloads manager, bookmarks overview,
> protected network share manager (SMB, SFTP, WebDAV) with a built-in keyboard
> and automatic discovery of servers on the local network (mDNS), multi-screen
> playback (up to three videos arranged around you) with per-screen volume,
> YouTube and web browser screens, a music player with playlists, gapless
> playback and background play, and an encrypted hidden vault. Native Valve
> Steam Frame controller support (`XR_VALVE_frame_controller_interaction`) using
> the runtime's own render model, with per-button animation on the model and
> press-to-bind remapping. HDR films (HDR10, HLG) are converted to proper SDR
> colors while they play, so they no longer look pale and flat:
> **Settings › Screens › Picture › Fix HDR Colors** turns it off, **HDR Brightness**
> makes HDR films darker or brighter.

## Screenshots

Captured in the headset on a Steam Frame.

<p align="center">
  <img src="docs/screenshots/multi-screen-wall.jpg" width="49%" alt="Three screens arranged as one wall, with the playback dock" />
  <img src="docs/screenshots/arrange-menu.jpg" width="49%" alt="Arrange menu with a live preview of the layout" />
</p>
<p align="center">
  <img src="docs/screenshots/playback-hud.jpg" width="49%" alt="Curved cinema screen with the glass playback dock" />
  <img src="docs/screenshots/keyboard-smb.jpg" width="49%" alt="Built-in keyboard over the SMB share editor" />
</p>

## Installation

### Quick install: one command

On the Steam Frame switch to **Desktop Mode**, open **Konsole** (or SSH into the headset),
paste this line and press Enter. On GitHub, the copy button at the top right of the box
copies it for you:

```sh
curl -fsSL https://raw.githubusercontent.com/Pixelplanet/Pixel-VR-Player/main/tools/install.sh | sh
```

It downloads the latest release, installs it into `~/PixelVRPlayer` and adds
**Pixel VR Player** to your Steam library. If it asks to restart Steam, answer **y**: that
marks it as a VR app so it opens straight into the player. No root access needed; run the
same line again to update.

Prefer not to type anything? Choose one of these:

### Option A: Straight from the headset's browser (no typing, no PC)

1. On the Steam Frame switch to **Desktop Mode** and open the web browser.
2. Go to the [latest release](https://github.com/Pixelplanet/Pixel-VR-Player/releases/latest) and download **`pixelvr-linux-arm64.tar.gz`**.
3. Open your **Downloads** folder in Dolphin and double-click the `.tar.gz` — if you're asked which app to open it with, pick **Dolphin**. It opens like a folder (there is no "Extract" step).
4. Drag the **`PixelVRPlayer`** folder onto the **Desktop** (or right-click it → **Copy**, then right-click the Desktop → **Paste**).
5. Open the `PixelVRPlayer` folder on the Desktop and double-click **`Install Pixel VR Player`** (choose *Execute* if asked).
6. Wait for the message box and click **OK**. Switch back to **Gaming Mode**: **Pixel VR Player** is in your library under *Non-Steam*.

> **Right-click in Desktop Mode = press the thumbstick down (click it).**
>
> The `PixelVRPlayer` folder on the Desktop is only the installer: the app lives in `~/PixelVRPlayer`, so you can delete the Desktop folder afterwards.
> The install log is `~/PixelVRPlayer/logs/install.log`.

### Option B: USB Drive / MicroSD Card (No typing & No Dev Mode needed)

1. Download `pixelvr-linux-arm64.tar.gz` from the [Releases](https://github.com/Pixelplanet/Pixel-VR-Player/releases) page onto a USB flash drive or MicroSD card.
2. Plug it into your Steam Frame and switch to **Desktop Mode**.
3. Open the drive in Dolphin and double-click the `.tar.gz` (it opens like a folder), then follow steps 4–6 of Option A: drag **`PixelVRPlayer`** onto the Desktop, double-click **`Install Pixel VR Player`** there, click **OK**, and go back to Gaming Mode.

### Option C: From your PC over Wi-Fi (Requires SSH or Dev Mode)

If you have SSH enabled or Developer Mode turned on with your headset paired:

- **Windows:** Double-click [`tools/install-from-pc.bat`](tools/install-from-pc.bat) and enter your headset's IP.
- **macOS / Linux:** Run `./tools/install-from-pc.sh`.

The script connects over SSH, installs the app, and registers the Steam shortcut remotely.

Launch **Pixel VR Player** directly from your Steam library, or from terminal:

```bash
~/PixelVRPlayer/run.sh                 # opens the in-headset file browser
~/PixelVRPlayer/run.sh /path/clip.mp4  # …or auto-play a specific clip
```

Installer options:

| Option | Effect |
| --- | --- |
| `--dir DIR` | install somewhere other than `~/PixelVRPlayer` |
| `--version vX.Y.Z` | install a specific release instead of the latest |
| `--no-steam` | skip the Steam library entry |
| `--restart-steam` | close Steam first, then reopen it so the entry appears at once |
| `--uninstall` | remove the app and its Steam shortcut |

Re-run the same command to upgrade. Settings (`~/.config/pixelvr`), cached
thumbnails (`~/.cache/pixelvr`), and hidden vault media (`~/.pixelvr_vault`) live
outside the install directory and are kept intact.

**Offline install:** download `pixelvr-linux-arm64.tar.gz` from the
[Releases](https://github.com/Pixelplanet/Pixel-VR-Player/releases) page, copy it to the headset, extract it and run
`./install.sh` from the extracted folder — or use `run.sh` directly. The app logs
to `~/PixelVRPlayer/logs/run.log`.

Requirements: the SteamVR OpenXR runtime (SteamOS), Vulkan, and FFmpeg with the
V4L2 M2M decoders. For zero-copy dma-buf decoding, build the patched FFmpeg into
`~/ffbuild` — `run.sh` picks it up automatically when present, otherwise it falls
back to the system FFmpeg with CPU colour conversion.


## Updating

> [!IMPORTANT]
> **After the November 2026 SteamOS update (build 20261103 or newer) you must install
> Pixel VR Player v1.11.0 or later.** That SteamOS update replaced the system FFmpeg 7 with
> FFmpeg 8, and every earlier release fails to start on it
> (`libavformat.so.61: cannot open shared object file`). Since v1.11.0 the player ships
> its own FFmpeg, so later SteamOS updates cannot break it this way again.

Updating Pixel VR Player is seamless, fast, and 100% non-destructive.

> [!NOTE]
> **Your data is always preserved!**  
> All user preferences (`~/.config/pixelvr/config.json`), saved SMB network shares and credentials (`~/.config/pixelvr/smb_shares.json`), quick bookmarks (`~/.config/pixelvr/bookmarks.json`), resume positions (`~/.config/pixelvr/playback_state.tsv`), cached video thumbnails (`~/.cache/pixelvr`), and encrypted media in the Discreet Vault (`~/.pixelvr_vault`) are stored outside the application folder and remain completely untouched across updates.

Choose your preferred update method:

### Method 1: 1-Click Desktop Update (Easiest on Headset)

No terminal or typing required:
1. Switch your Steam Frame to **Desktop Mode** (Power menu in SteamVR or SteamOS).
2. Double-click the **`Update Pixel VR Player`** icon on your Desktop.
3. A popup will notify you that the update has started. The updater verifies SHA-256 checksums and updates the app in-place.
4. When finished, a completion notification will appear. Switch back to Gaming Mode and launch the player!

*(Alternatively, open Dolphin file manager, navigate to `~/PixelVRPlayer`, and double-click `update.sh`)*.

### Method 2: 1-Click Update from your PC over Wi-Fi

Update your headset remotely over your local network:
- **Windows:** Double-click [`tools/update-from-pc.bat`](tools/update-from-pc.bat), enter your Steam Frame's IP address, and press Enter.
- **macOS / Linux:** Run `./tools/update-from-pc.sh <headset-ip>`.

### Method 3: One Command in Headset Terminal (Konsole / SSH)

Open **Konsole** on the headset or connect via SSH, then run:

```bash
~/PixelVRPlayer/update.sh
```

Or re-run the web installer command:

```bash
curl -fsSL https://raw.githubusercontent.com/Pixelplanet/Pixel-VR-Player/main/tools/install.sh | sh
```

### Method 4: USB Drive / MicroSD Card (Offline)

1. Download `pixelvr-linux-arm64.tar.gz` from the [Releases](https://github.com/Pixelplanet/Pixel-VR-Player/releases) page to a USB flash drive or MicroSD card.
2. Plug it into your Steam Frame and open it in Desktop Mode.
3. Open the archive, copy the `PixelVRPlayer` folder to the Desktop and double-click **`Install Pixel VR Player`** (or run `./install.sh --update` from it). It always updates `~/PixelVRPlayer`.


## Uninstallation

To remove Pixel VR Player and its Steam shortcut from your Steam Frame:

### From the Headset (Desktop Mode)

1. Open the **`PixelVRPlayer`** folder in your home folder.
2. Double-click **`Uninstall Pixel VR Player`**.
3. Answer `y` in the window that opens.

The same from a terminal (Konsole or SSH):

```bash
~/PixelVRPlayer/uninstall.sh
```

If the folder has no uninstaller (installs older than v1.19.1) or is already gone, this one command does the same:

```bash
curl -fsSL https://raw.githubusercontent.com/Pixelplanet/Pixel-VR-Player/main/tools/install.sh | sh -s -- --uninstall
```

This cleanly removes:
* The application folder (`~/PixelVRPlayer`)
* The Non-Steam Game shortcut from Steam's library (`shortcuts.vdf`)
* All custom Steam grid artwork from `~/.steam/steam/userdata/*/config/grid/`

**If you have files in the vault**, the uninstaller says so and (from a terminal) asks whether to keep the
vault encrypted or to **decrypt it into `~/PixelVR Vault`** first. A kept vault stays encrypted: it opens again
only with `~/.config/pixelvr/vault.key` and your unlock combination, which stays written down in
`~/PixelVRPlayer/logs/session.dat`.

### From your PC over Wi-Fi

- **Windows:** Double-click [`tools/uninstall-from-pc.bat`](tools/uninstall-from-pc.bat) and enter your headset's IP.
- **macOS / Linux:** Run `./tools/uninstall-from-pc.sh`.

### Complete Data Purge (Optional)

By default, user settings (`~/.config/pixelvr`), cached video thumbnails (`~/.cache/pixelvr`), and hidden vault media (`~/.pixelvr_vault`) are kept intact so upgrading or reinstalling never loses your library state.

> [!WARNING]
> `~/.config/pixelvr` holds `vault.key`. Without it the encrypted vault can never be opened again, not even
> with the right combination. Decrypt the vault first (uninstall offers it) or move its files out in the player.

To completely erase all application data, settings **and the vault** from the headset, run:

```bash
rm -rf ~/.config/pixelvr ~/.cache/pixelvr ~/.pixelvr_vault
```


## Controls

The controls are SteamOS controller bindings: open **SteamVR Settings › Controllers ›
Show Binding On Controllers in VR** to see what every button does in the player, and
**Manage Controller Bindings** to change them (chords, long-press and double-press work
too). **Settings › Controllers › Controller Buttons** in the player lists the buttons
as they are currently bound. Settings rows whose choices do not fit their card — more than
four options, options with their own explanations, or names too long for the current
Text Size — open a picker dialog that lists every option with its full explanation.

Default buttons on the Steam Frame controllers:

| Button | Label | What it does |
| --- | --- | --- |
| **Trigger** | Select | Point and click; hold to drag (timeline, volume, screens) |
| **A** | Play / OK | Confirm in menus; play / pause while watching |
| **B** | Back | One step back: close a dialog, go up a folder, close the menu, hide the controls |
| **Menu** | Main Menu | Open or close the file browser and menus |
| **View** | Show / Hide UI | Show or hide the player controls |
| **Y** | Options | In menus: file actions for the highlighted entry, including Download. While watching or listening: shows your real room through the headset's cameras and pauses; press again to go on (Settings › Room & Passthrough) |
| **X** | Recenter | Bring the screens and menus back in front of you |
| **Bumpers** | Previous / Next | Switch tabs in the menu; tap for previous / next track in music (hold + stick resizes the screen) |
| **D-pad** | Up / Vol +, Down / Vol −, Left / −10 s, Right / +10 s | Move the highlight in menus; volume and seeking while watching |
| **Right stick** | Scrub / Distance | Left/right scrubs through the video, up/down moves the screen nearer or farther. In 360° / 180°: up/down tilts the view, left/right zooms. In 3D 360° / 180°, holding a grip while pushing a stick up/down changes the Focus (up pushes the picture farther, for close-ups that are hard to look at; it starts at 0 with every video). Zoom and Focus show their value while they change |
| **Left stick** | Skip / Distance | Left/right skips 30 s, up/down moves the screen. In 360° / 180°: left/right scrubs |
| **Stick click** | Show Controls | Shows or hides the labels next to the controller buttons (also in Settings › Controllers › Button Labels) |
| **Grip** | Laser Hand | Moves the laser to that hand |

More actions have no default button, so you can put them on chords in SteamVR: Mute,
Stop, Bookmarks, Next Screen, Previous Screen, Back 30 s, Forward 30 s, Lock Screens,
Audio Track and 3D Format.

The player can turn eligible flat mono videos and flat pictures into stereo 3D. This is
experimental; releases include the depth model it needs (details in
[docs/2D_TO_3D_PROTOTYPE.md](docs/2D_TO_3D_PROTOTYPE.md)). Videos and pictures have a
switch each, and both are off until you turn them on. The dock's **3D: Off / On** pill
toggles the effect for what is on the screen, a video or a picture; point at its gear to
open the six live comfort sliders. The same controls are in **Settings > Screens >
2D to 3D**. The gear panel and Settings share saved values, for videos and
pictures alike; lower **Depth** or **Pop-out limit** if your eyes feel strained.
Only one screen at a time plays a video in 3D; turning it on for another screen moves
the effect there. Any number of screens can show pictures in 3D.

The control bar has a **Download** button (arrow) that downloads the entry
highlighted in the browser, and a **Downloads** button (list icon) that opens the
downloads manager — where you can pause, resume, stop and clear jobs, then play a
finished file or open a finished folder. Opening the downloads manager replaces
the file browser rather than stacking on top of it.


## YouTube and the web browser

The hub's **YouTube** and **Browser** tabs open a web page on a floating screen, like
any video: pick the screen, move it, resize it, arrange it, open several.

- **Needs Chromium from Discover** (Flathub `org.chromium.Chromium`). Sites you signed
  in to in desktop Chromium are signed in here too (while desktop Chromium is closed).
- The laser is the mouse (trigger clicks, thumbstick scrolls, **B** goes back). Clicking
  a text field opens the keyboard, which types straight into the page.
- The full browser has tabs, an address bar, your Chromium bookmarks and fullscreen.
- The dock's play / pause, seek and timeline control the page's video, including a
  **LIVE** marker for livestreams.
- Video inside web pages is decoded on the CPU, so very high resolutions or several web
  videos at once can stutter.

## Music

Audio files (MP3, FLAC, M4A, OGG, Opus, WAV, ...) play with their album cover and a clickable
queue shown on the screen, controlled from the dock (play/pause, previous/next track, repeat,
shuffle — remembered across sessions) and controller (bumpers tap for previous/next track or hold
+ stick to resize; A pauses; D-pad seeks ±10 s and adjusts volume; left stick skips ±30 s; trigger
brings the dock back). Opening a single track plays that track; **Play Folder** (Options menu on a
track or folder card) queues the whole folder. The **Music** quick location in Files opens `~/Music`.

**Now Playing** shows a format line under the title, artist and album (codec, bit depth / sample
rate for lossless or bitrate for lossy, channels). A track without embedded art uses a `cover.jpg`,
`folder.jpg`, `front.jpg`, `cover.png` or `album.jpg` from its folder; on SFTP and WebDAV shares
that folder cover loads once the share is idle. Lyrics come from the track's tags or a `.lrc` file
with the same name next to it, in a **Lyrics** tab next to the **Queue** in the queue panel: synced
lyrics highlight the current line and keep it centred, and the stick scrolls back or ahead while
pointing at the panel. Not for vault tracks.

Tracks of a queue play **gaplessly**: the next track opens in the background during the last 15 s
of the current one and starts on the exact sample after it (local files and SMB, SFTP and WebDAV
shares; FLAC, WAV, MP3, Opus, Vorbis and M4A). Vault tracks, web streams, videos in the queue and
tracks of 20 minutes or more keep the normal track change.

Music playlists use `.m3u`, `.m3u8` and `.pls` files; player playlists are UTF-8 `.m3u8` files stored
under `~/Music/Playlists`. Existing playlists in `~/.config/pixelvr/playlists` migrate the first
time **Playlists** is opened. Migrated tracks keep their original locations, and a name clash imports
the old file with an `(imported N)` suffix. Use **Add to Playlists** in Files to keep a link to a local, SMB, SFTP,
or WebDAV playlist. **Playlists** in Files shows linked files alongside player playlists and marks
missing or offline links as **unavailable**.

Don't want any of this? **Settings > Playback > Background Music** turns the music features off: no music in
the background, no side panel and no online lyrics. Music files still open from Files and play on a
screen, and turning it on again brings everything back.

The linked queue header shows the playlist name and marks unsaved changes as **Edited**. **Save**
writes the open playlist in its original format, preserving row order, entry titles, and durations
while Shuffle is enabled. If opening a playlist filters out entries, the queue offers only
**Save as new...**. This creates a player playlist and links the current queue to it.
Both **This playlist** and the matching playlist row append each new track path once.
Player playlists and links reject credentials and vault paths. HLS `.m3u8` manifests remain video streams.

Select **Minimize** on the music dock to keep a public queue playing without using one of the three
screen slots. A strip under the dock or Hub shows the cover, the track and its controls; the Hub's **Music**
button opens the side panel. Music keeps playing next to videos, pictures and slideshows until you pause or
stop it. A video, picture or web page opened on the screen the music is on takes that screen, and the music
moves to the side panel by itself. With **Pause Playback** on (Settings > Playback > When You Take the Headset Off), music stays paused after you put the
headset back on. Vault queues cannot be minimized.

## Pictures and Play Folder

Pictures (JPEG, PNG, GIF, WebP, AVIF, HEIC / HEIF) open on a screen like a video, from local
folders, the vault and network shares. The whole folder comes along: step with the dock, the
bumpers or the thumbsticks, or press **A** for a slideshow (Settings > Playback).

- **Turning a picture is kept:** a JPEG gets the standard orientation tag written into the
  file (the picture itself is not re-encoded); other formats, read-only files and vault
  pictures are remembered by the player.
- **Play Folder** (Options menu of a picture, a video or a folder card) plays a folder's
  pictures as a slideshow or its videos as a playlist, flat and 180° / 360° mixed, with a
  thumbnail filmstrip above the dock. A folder holding one movie counts as that movie.
- **Pictures in 3D (experimental):** the dock's **3D: Off / On** pill turns flat pictures into
  stereo 3D. Off by default and separate from the switch for videos; a slideshow's `.webm`
  clips follow the videos' switch. Animated, 180° / 360° and already stereo pictures stay as
  they are.

## Network shares

Files › **Network** lists the SMB servers found on the local network next to the shares you added
by hand (**+ Add Network Share**: SMB, SFTP or WebDAV). Discovery is automatic: the player asks
mDNS (DNS-SD) directly, with NetBIOS browsing and avahi as additional sources, so servers still
appear after the headset's Wi-Fi has slept. Discovery runs in the background while you browse.


## Discreet Media Vault

Pixel VR Player includes a private, zero-trace local storage vault (`~/.pixelvr_vault`) hidden from the standard file browser and startup directory scans.

<details>
<summary>🔒 <b>Accessing the Hidden Vault</b> (click to expand)</summary>

To open or re-lock the vault in VR without bringing up an on-screen keyboard or visible PIN dialog:

1. Fully squeeze either controller's **grip** (hold down the mechanical **Full Press** click).
2. While holding the grip clicked, enter the 6-key factory combination:

> 🎵 *The Swedish pop sensation that won Eurovision in 1974 with "Waterloo"...*  
> 📐 *...followed by the two classic axes of the 2D Cartesian plane.*

<details>
<summary>👉 <i>Need the direct button sequence? Click here to reveal</i></summary>

Hold **Full Grip Click** and press:
> **`A` → `B` → `B` → `A` → `X` → `Y`**  
*(Within 2.5 seconds per step. Haptic feedback confirms each input).*

</details>

- **Instant Auto-Lock:** Re-locks automatically and immediately purges in-memory textures when the headset proximity sensor detects removal, or when clicking **[ 🔒 Lock Vault ]** in the sidebar.
- **Custom Combinations:** You can record your own custom button sequence anytime in **Settings ▸ Vault**.
- **Encrypted:** vault files are encrypted (AES-256) under random names; thumbnails of vault files are encrypted too.
- **Move / Copy:** while unlocked, **Move**, **Copy** and **Move to Vault** in the browser's File Actions put files into
  any vault folder (encrypted on the way in) and take them out again (decrypted). Matching scripts and subtitles
  travel with a video.
- **On the SD card:** Settings ▸ Vault ▸ Vault Location moves the vault to the SD card and back (the key
  and the combination stay on the headset). Without the card the vault shows "Insert the SD card with your vault";
  pulling the card while it is unlocked locks it.
- **Safe Persistence:** Media inside the vault is never deleted when updating or uninstalling the app.

</details>


## Repository layout

```
src/
  util/      logging, math, small helpers
  xr/        OpenXR instance/system/session, swapchains, frame loop, input
  gfx/       Vulkan device (from OpenXR), render pass, pipelines, per-eye render
  scene/     projection meshes (flat / 180 hemisphere / 360 sphere), stereo material
  media/     demux + decode, frame queue, A/V clock, audio out   (Phase 2+)
  ui/        in-VR panel: file/library browser, transport, settings  (Phase 2+)
  sources/   local FS + SMB/DLNA/HTTP media sources                 (Phase 4)
  app/       app lifecycle, config, wiring
shaders/     GLSL sources compiled to SPIR-V at build time
cmake/       toolchain + shader-compile helpers
tools/       build & deploy scripts
```

## Prerequisites (Linux build environment)

On Windows, use **WSL2 (Ubuntu 22.04+)** or a Linux container. Install:

```bash
sudo apt update
sudo apt install -y build-essential cmake ninja-build git pkg-config \
    libvulkan-dev vulkan-tools glslang-tools spirv-tools \
    libx11-dev libxrandr-dev libxxf86vm-dev mesa-common-dev libgl1-mesa-dev \
    libavcodec-dev libavformat-dev libavutil-dev libswscale-dev libswresample-dev
```

The OpenXR loader is fetched and built from source via CMake `FetchContent`, so no
system OpenXR package is required. It is built **statically** into the executable
(no `libopenxr_loader.so` to ship) and configured for the **xlib** presentation
backend only (XCB/Wayland disabled), so the `libx11`/`mesa` headers above are the
only windowing dependencies needed to build it.

> On WSL, VS Code cannot answer `sudo`'s password prompt; run apt as root instead:
> `wsl -u root -- apt-get install -y ...`.

### aarch64 cross-compilation

Two options, in order of runtime reliability:

1. **Device sysroot (recommended).** Capture the headset's own libraries so the
   binary links against the exact FFmpeg / Vulkan / X11 SONAMEs it will load:

   ```bash
   ./tools/fetch-sysroot.sh steamos@frame        # rsyncs into ./sysroot
   PIXELVR_SYSROOT="$PWD/sysroot" ./tools/build.sh --aarch64
   ```

2. **Debian/Ubuntu arm64 multiarch (quick validation).** Enable the arm64 ports
   archive and install the `:arm64` `-dev` packages, then build without a sysroot:

   ```bash
   sudo dpkg --add-architecture arm64
   # add http://ports.ubuntu.com/ubuntu-ports/ as an arm64 source, then:
   sudo apt-get update
   sudo apt-get install -y g++-aarch64-linux-gnu \
       libavcodec-dev:arm64 libavformat-dev:arm64 libavutil-dev:arm64 \
       libswscale-dev:arm64 libswresample-dev:arm64 \
       libvulkan-dev:arm64 libx11-dev:arm64 libxrandr-dev:arm64 libxxf86vm-dev:arm64
   ./tools/build.sh --aarch64
   ```

   Ubuntu's arm64 FFmpeg may differ in SONAME from the headset's; if the app
   fails to load a library on-device, use the sysroot path above. Audio
   (`libpulse-dev`) is omitted here because its glib dev chain is not
   co-installable across architectures — the sysroot build restores it.

## Build

Native (desktop, for SteamVR-streamed iteration):

```bash
./tools/build.sh            # configures + builds build/ for host arch
```

aarch64 cross (for the Steam Frame):

```bash
./tools/build.sh --aarch64  # configures + builds build-aarch64/
```

Release builds are automated: `.github/workflows/release.yml` builds natively on
an ARM64 runner in a Debian 13 container, compiles the player against its own
FFmpeg 8.0 (`third_party/ffmpeg`, embedded into the binary so SteamOS's FFmpeg
version no longer matters) and attaches `pixelvr-linux-arm64.tar.gz` to each
`v*` tag's release.
To package a local build by hand:

```bash
./tools/package-release.sh build-aarch64 pixelvr-linux-arm64.tar.gz
```

Optional features are compiled in with CMake flags passed straight through `build.sh`.
The experimental 2D-to-3D conversion (on in releases, off by default in your own builds,
needs the ZipDepth model files at runtime — see [docs/2D_TO_3D_PROTOTYPE.md](docs/2D_TO_3D_PROTOTYPE.md)):

```bash
./tools/build.sh -DPIXELVR_ENABLE_DEPTH3D=ON        # host build with 2D-to-3D
./tools/build.sh --aarch64 -DPIXELVR_ENABLE_DEPTH3D=ON   # the same for the Steam Frame
```

## Deploy to Steam Frame

See the full walkthrough in
[docs/deploy-to-steam-frame.md](docs/deploy-to-steam-frame.md) (options, runtime
choice, and troubleshooting). In short, after a one-time Developer-Mode pairing:

- **GUI (easiest to start):** `./tools/stage.sh` to assemble `dist/PixelVRPlayer/`,
  then upload it in the **SteamOS Devkit Client** (Runtime: *Steam Linux Runtime
  3.0 ARM64 (Sniper)*, Start Command: `pixelvr`).
- **CLI (easiest to iterate):** one command copies the binary + shaders and
  launches it in the headset:

  ```bash
  ./tools/deploy.sh --launch -- /home/steamos/Videos/clip_360_tb.mp4
  # override the target with --host steamos@<ip> or FRAME_HOST
  ```

Either way the app appears in **Steam ▸ Library ▸ Non-Steam** as **Pixel VR Player**. To run it manually over SSH for debugging:

```bash
ssh steamos@frame '~/devkit-game/PixelVRPlayer/launch.sh /path/to/video.mp4'
```

## Test on device

Projection and stereo layout are inferred from the filename, so name test clips
accordingly (or pass a plain 2D clip for flat playback):

| Filename contains        | Projection | Stereo        |
|--------------------------|------------|---------------|
| `...360...`, `_sbs`/`_lr`| 360°       | side-by-side  |
| `...180...`/`vr180`, `_tb`/`_ou` | 180° | top-bottom |
| (none)                   | flat 2D    | mono          |

Without a hint in the name, the layout comes from the file's own 3D / VR metadata
(MKV `StereoMode`, MP4 stereo / spherical boxes) or from the picture itself (the two
halves of a 3D frame nearly match). A format chosen by hand is remembered per file,
also after renaming it.

Requirements and tips:

- **H.264, HEVC, VP9 and AV1** play on the hardware decoder (4:2:0, 8-bit), except **VP9 up to 1080p**
  (1920x1088 pixels), which is decoded on the CPU: the Frame's VP9 hardware session reported decode
  errors and made short `.webm` clips jump back on the timeline. Bigger VP9 stays on the hardware. 10-bit
  HEVC Main10 and AV1 Main go through the zero-copy path (P010 + UBWC). 4:4:4, 4:2:2,
  12-bit, H.264 High 10 and 10-bit VP9 are decoded on the CPU. If the hardware decoder
  does not start, AV1 plays in software (dav1d) up to about 8K30 (10-bit: 4K60), the other
  codecs up to 4K60.
- `PIXELVR_FORCE_SW=1` forces software decode (useful for debugging).
  `PIXELVR_AV1_SW=1` decodes only AV1 in software, `PIXELVR_AV1_10BIT_SW=1` only 10-bit AV1.
  `PIXELVR_VP9_SW=1` / `PIXELVR_VP9_HW=1` force VP9 to the CPU / the hardware decoder at any size
  (default: CPU up to 1080p; with both set, software wins). Whatever the codec, a hardware session that
  reports repeated decode errors (3 within 2 s) is replaced by software (where software keeps up) at the current position, once,
  and that file stays in software until the player restarts (log: `reopening the video in software`).
- `PIXELVR_LOG=debug` raises log verbosity.
- The log names no files, folders, addresses or titles, and says nothing about the vault. To include
  names for debugging, turn on Settings > Plugins & Logs > Detailed Logs, or set
  `PIXELVR_LOG_DETAILED=1`. Turn it off again before sharing a log.
- `PIXELVR_FLAT_MSAA=1` brings back edge smoothing in flat mode, and `PIXELVR_RESOLVE_HALF=0` always
  converts videos at full size. Power Saving (both off) is the default.

**Frame stepping:** while a video is paused, the two seek buttons step one frame back or
forward; hold one to keep stepping. Launch with `PIXELVR_FRAME_STEP=0` to hide the
frame-step controls. See [docs/FRAME_STEP.md](docs/FRAME_STEP.md).

## License & Acknowledgements

Pixel VR Player is free and open-source software. Since version 1.31.0 it is licensed under the **[GNU General Public License, version 3](LICENSE)** (GPL-3.0-only): you may use, change, share and even sell it, but whoever passes it on, changed or not, must pass on the source code under the same license.

- **Name and logo** are not part of that license. Versions that others change or sell need their own name and icon: **[TRADEMARKS.md](TRADEMARKS.md)**.
- **Plugins** and the kit for writing them (`plugins/`, `browser/mini_json.hpp`) stay under the **[MIT License](plugins/LICENSE)**, so a plugin of yours can have any license you like.
- **Version 1.30.0 and older** stay under the MIT License they were released with.

Copyright (C) 2026 Pixelplanet. The player comes without any warranty, as far as the law allows.

You are welcome to clone, build, inspect, and contribute to the source code on GitHub. To support ongoing development, maintenance, and headset optimizations, Pixel VR Player will also be available on **Steam** for a small fee, offering automatic updates and out-of-the-box convenience.

For full license texts and credits for third-party libraries (OpenXR, cgltf, stb, OpenVR, FreeType, FFmpeg, PulseAudio, Samba), please see **[THIRD_PARTY_LICENSES.md](THIRD_PARTY_LICENSES.md)**.
