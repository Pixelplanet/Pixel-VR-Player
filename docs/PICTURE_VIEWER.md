# Picture Viewer Design (PV1)

This document specifies the design of the Picture Viewer for Pixel VR Player (GitHub Discussion #4, TODO item PV1).

---

## 1. Goals & Scope

- **A picture is a screen like any other**: picture files open onto any of the three multi-screen slots (`screens_[0..2]`), participate in screen move/resize/curve, Arrange presets, `"Play on which screen?"` spatial picker, cinema Ambilight glow, frosted-glass UI backdrops, and close/replace flows.
- **Whole-folder browsing & slideshow**: opening a picture builds an ordered list of all pictures in that folder (matching the file browser's current `sortMode` and `sortReversed`) so the user can step backward/forward or run a timed slideshow. Folder listing is factored into a shared helper (`collectFolderMedia`) reused by `App::buildMusicQueue` and `App::noteFolderVideos`.
- **Formats & sources**: JPEG (`.jpg`, `.jpeg`), PNG (`.png`), GIF (`.gif`, static and animated), WebP (`.webp`), AVIF (`.avif`), and HEIC/HEIF (`.heic`, `.heif`, including multi-tile iPhone grid images), across local folders, encrypted vault files (`.pvrv`), and network shares (`smb://`, `sftp://`, `dav://`, `davs://`).
- **WebM clips in the slideshow**: a `.webm` in a picture folder is part of the slideshow and behaves like an animated GIF (section 6.4). It is played through the video path, not decoded into frames; opened on its own it stays a normal video.
- **Orientation**: automatic EXIF / container orientation (`1..8`, plus ISOBMFF `irot`/`imir`) applied on decode, plus 90° CCW / CW rotate controls whose result is kept for good: written into a JPEG file, remembered by the player for everything else (section 6.5), and followed by the card thumbnails, folder mosaics and the filmstrip.
- **180° / 360° equirectangular photos**: detected via GPano XMP metadata, spherical packet side-data, or explicit VR filename tokens, and rendered through the existing sphere shader path (`sphere.vert` + `video_sphere.frag`).
- **Thumbnails & browser integration**: image files appear as playable items in the file browser with `PHOTO` / `GIF` / `VR360` / `VR180` badges and EXIF-oriented `ThumbnailCache` card previews under existing network and privacy rules.
- **Explicit "Play Folder"** (section 10.1): pictures / GIFs / `.webm` in the slideshow, videos as a playlist (flat and 180° / 360° mixed) (a folder holding exactly one video, a "movie folder", counts as that movie); single-file open stays as it was.
- **Thumbnail filmstrip** (section 10.3) above the dock for a slideshow or a Play Folder playlist: jump anywhere in a 600+ item folder, each item as wide as its picture, following the current one until moved, only the items in view drawn.
- **No frame-thread waits** (section 10.4): a picture decode, turn, folder scan, upload and clip open never stall the XR frame; `PERF:` lines name any step over 50 ms.
- **Out of scope for PV1**: 3D side-by-side / top-bottom photos (pictures default to `Mono`; manual format override remains available via Format). Background music during a slideshow, listed here as deferred to the music player rework, now exists: a minimized music queue keeps playing alongside pictures and slideshows (music player stage 5, `docs/MUSIC_PLAYER.md`).

---

## 2. Fitting Picture Screens into the Multi-Screen System

### 2.1 `ScreenState` & Lifecycle (`src/app/app.*`)

Each `ScreenState` (`screens_[0..2]`) can hold one active content source at a time: a video/audio `MediaEngine`, a Chromium `WebClient`, or a **picture session** (`PicturePlayer` / picture fields on `ScreenState`):

- Opening a picture on slot `s` detaches any active video or web client on slot `s`, sets `renderer_.setPictureSlot(s, true)`, populates the folder picture list around the chosen path in the browser's current sort order, and starts an asynchronous decode on that slot's background worker.
- Opening a video or web page on slot `s`, calling `closeMedia(s)`, or locking the vault when slot `s` holds a vault path cancels any in-flight decode, clears the picture state, releases `webTex_[s]`, and resets `setPictureSlot(s, false)`.
- `slotOccupied(s)` is true when `s` has video, web, or an active picture (loaded or loading), so multi-screen placement, `"Play on which screen?"`, `Arrange`, screen lock, and close-all work identically across all three media types.

### 2.2 Renderer Reuse (`src/gfx/vulkan_renderer.*`)

Web screens already upload an `R8G8B8A8_UNORM` image with a full mipmap chain (`WebTexture webTex_[kMaxVideoSlots]`) and sample it in:
1. OpenXR compositor quad/cylinder layers (`submitScreenLayers` / `recordScreenCopy`),
2. In-scene flat/curved screen quads (`recordView`),
3. Ambilight screen glow (`ambilightWebPipeline_` / `ambilightWebPipeline1x_`),
4. Frosted-glass panel blur (`glassPipelineWebLayer_`), and
5. Live mini-previews in `Arrange` and `"Play on which screen?"` (`drawLivePreview`).

Picture screens reuse `webTex_[slot]` via a parallel `pictureSlots_[kMaxVideoSlots]` flag (`setPictureSlot(slot, bool)`), keeping `webSlots_` laser routing (`webPointerSlot_`) strictly for Chromium screens while adjusting three rendering details for photos:

1. **Unmodified image corners & colours**: `shaders/thumb.frag` rounds card corners and adds top/bottom text scrims unless `pc.bend.z > 0.5`. Picture slots pass `tp.bend[2] = 1.0f` in `recordScreenCopy`, `recordView`, and `drawLivePreview` so photos display edge-to-edge with accurate sRGB colours. Any image alpha (e.g. transparent PNG/GIF/WebP) is composited over opaque black `(0, 0, 0, 255)` on the worker thread so compositor layers preserve `alpha = 1.0`.
2. **Height-constant aspect geometry**: Web screens keep a 3.2 m width and grow taller for their toolbar (`scale *= (16/9) / eyeAspect`), which would make a 9:16 portrait photo 5.7 m tall. Picture screens use the **video screen** sizing rule (`eyeAspect = width / height`, height `1.8 m * scale`, width `1.8 m * eyeAspect * scale`), matching `App::screenEyeAspect(slot)` so multi-screen edge snapping (`computeArrangement`) aligns portrait and landscape photos cleanly without gaps or overlap.
3. **No cross-fade, and the frame thread never waits (v3)**: the picture is uploaded on a persistent per-slot image and mapped staging buffer. The upload is *submitted*, not waited for: the frame thread no longer calls `vkDeviceWaitIdle` (which stalled every screen and the UI while a 4096 px picture and its mip chain were copied), and a size change retires the old image to a reaper that destroys it only after every view submission has finished. The previous picture (or the dark "Loading..." card) stays on the screen until the new upload has been queued in front of this frame's render, so the compositor always sees a whole picture. The aspect change is immediate. A 0.22 s fade with a retained previous texture is a possible follow-up.

---

## 3. Dock Layout & Controls for Picture Screens

### 3.1 Picture Dock Layout (ASCII)

When the selected screen is a picture screen (`renderer_.setPictureDock(...)`), the floating cinema dock keeps its exact spatial envelope (`1.60 m × 0.46 m` since the narrow dock of 2026-12-21, was 1.84 m; plus the multi-screen row when 2+ screens are open) so muscle memory and target sizes match video playback, while replacing the timeline scrubber and audio controls with picture-specific controls:

```text
+----------------------------------------------------------------------------------+
|  IMG_2048.HEIC                       12 / 48                   4032 x 3024 · 90° |
+----------------------------------------------------------------------------------+
|  +---------------+                                            +---------------+  |
|  |   Main Menu   |       +----------------------------+       |    2D Flat    |  |
|  +---------------+       |           ( || )           |       +---------------+  |
|  +---------------+       |  ( [] )  ( |< )  ( >| ) (v)|       +---------------+  |
|  |   Loop: Off   |       |   Stop    Prev    Next Hide|       |   Every 5 s   |  |
|  +---------------+       +----------------------------+       +---------------+  |
|  +---------------+                                            +---------------+  |
|  | (spk) Volume  |                                            |  Curve: Flat  |  |
|  +---------------+                                            +---------------+  |
| - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - -|
|  [ Screen 1 ]             (Vol)   (Lock)   (123)   (Grid)   ( X )   [multi-only] |
+----------------------------------------------------------------------------------+
```

**VR Ergonomics**:
- **No seek bar** (except for a `.webm` clip with a known length: section 6.4, *Timeline*): clicking/dragging the top info groove does not scrub; instead it shows the current filename on the left (elided cleanly), a large bold **`12 / 48`** counter in the centre (using the heading font), and image metadata on the right (`3840×2160`, `GIF · 24f`, `90°`/`180°`/`270°` when rotated, `CLIP · 4.2 s` for a `.webm` slide, or `Loading…`).
- **Slideshow state is visible**: while the slideshow is paused with more than one item, the info groove starts with `PAUSED · …` (the hero button then shows the Play icon, its tooltip "Start slideshow"). Pressing Play/Pause (dock, `A`, or the controller bind) also shows a 3 s `Slideshow: every N s` / `Slideshow paused` title and a dock hint.
- **The filmstrip** (section 10) sits directly **above** the dock and appears/hides with it. (Below the dock it was another 9 cm further down than the dock's own bottom edge — near the hips on the
  Frame; above it its cells are about 20° below the eyes, in the same down-glance as the dock.)
- **Generous laser targets**: every flank pill is `37–42 cm × 7.2 cm` in panel space; the centre Play/Pause hero button is `15.2 cm` diameter and Prev/Next are `10.0 cm` round buttons (`UiShape::SkipBack` / `UiShape::SkipFwd`, without the `"10"` second label).
- **On-screen edge arrows**: when a folder has 2 or more pictures, pointing near the left or right edge of a flat picture screen also reveals the existing translucent `<` / `>` screen-overlay arrows (`setScreenNav`), allowing quick effortless clicking directly on the photo edge without looking down at the dock.

**Where the dock is (and why).** The dock is drawn on the UI panel's own plane
(`src/gfx/vulkan_renderer.cpp`), pitched `-0.22 rad`; `kBarY` is its centre below the panel's centre:
**`-0.95 m`** (it was `-0.86 m`). At the default Menu Distance (*Settings › UI & Appearance › Menu
Distance*, Comfort, 1.9 m — there is no separate dock-height setting, so a saved distance keeps
working) that is

| Part of the dock | Panel y | Below the eyes | Distance |
|---|---|---|---|
| filmstrip centre | `-0.642 m` | ≈ 20° | ≈ 1.76 m |
| dock top edge | `-0.72 m` | ≈ 22° | ≈ 1.74 m |
| dock centre | `-0.95 m` | ≈ 29° | ≈ 1.69 m |
| dock bottom edge | `-1.18 m` | ≈ 35° | ≈ 1.64 m |
| multi-screen row (2+ screens) | `-1.28 m` | ≈ 38° | ≈ 1.62 m |

The useful targets are therefore 20–30° below the eyes, inside a comfortable nod. (The model: a panel
point `y` sits at `y·cos(0.22)` below the eyes and comes `−y·sin(0.22)` nearer than the panel's centre;
below eye level is negative.) The strip used to centre at `-1.166 m`, ≈ 34°: that is what "too low"
meant. (The panel's 12.6° pitch leaves the dock's face about 16° off the line of sight at that height:
text stays square enough to read, and the hub, which shares the plane, keeps its own tilt.) The return
hint, a flank pill's tooltip and the plugin gauge keep their rows directly above the dock; while the
strip shows, those rows move one strip higher (`dockOverlayY()`), so no cell is ever covered, and the
UI layer's window grows upward over the strip.

### 3.2 Dock Buttons

| Dock Region | `CtrlButton` | Label / Icon | Action on Picture Screen |
|---|---|---|---|
| Top bar | *(readout)* | `filename` · **`12 / 48`** · `W×H` | Status & folder position readout (non-interactive) |
| Centre hero | `PlayPause` | Play / Pause icon | Start or pause the slideshow (paused = hold current photo / loop current GIF or `.webm` clip, silently) |
| Centre left | `SeekBack` | `\|<` (`SkipBack`), tooltip `"Previous"` | Previous picture in folder (wraps from `1` to `N`; resets slideshow timer) |
| Centre right | `SeekFwd` | `>\|` (`SkipFwd`), tooltip `"Next"` | Next picture in folder (wraps from `N` to `1`; resets slideshow timer) |
| Centre far-left | `Stop` | Stop square, tooltip `"Close"` | Close picture screen (and return to file browser if last screen) |
| Centre far-right | `HideHud` | Chevron down, tooltip `"Hide UI"` | Hide floating dock |
| Left row 1 | `Files` | `"Main Menu"` | Open/toggle File Browser hub |
| Left row 2 | `Recenter` slot | `"Loop: Off"` / `"Loop: On"` (accent rim when on) | GIFs & Clips: play once, or loop until the slideshow interval has passed (the setting, saved) |
| Left row 3 | `Volume` | speaker + level bar | The screen's volume / mute (a clip's sound), as on a video |
| Picture, lower corners | turn buttons | Rotate icons, while the laser is on the picture | Turn the current picture 90° anticlockwise (left) / clockwise (right), kept for good (section 6.5); not on a clip |
| Right row 1 | `FormatToggle` | `"3D: Off"` / `"3D: On"` + gear, or `"2D Flat"` (disabled) | 2D to 3D (3.4), when its model is installed. `"2D Flat"`: this slide cannot be shown in 3D, or 2D to 3D is not available; 360° / 180° pictures show flat (see 8) |
| Right row 2 | `AudioToggle` | `"Every 3 s"` / `"Every 5 s"` / `"Every 10 s"` / `"Every 20 s"` | Cycle slideshow interval (`3 → 5 → 10 → 20 s`) and persist setting |
| Right row 3 | `ScreenToggle` | `"Curve: …"` (flat) / `"Reset Horizon"` (180°/360°) | Cycle screen curvature (flat) or reset horizon tilt & yaw (sphere) |
| Bottom row | `Screen*` | Multi-screen controls | Identical to video/web when 2+ screens are open |

### 3.3 Controller Buttons (While Hub & Menus Are Closed)

| Controller Input | Action on Focused Picture Screen | Floating Button Label (`button_labels`) |
|---|---|---|
| **Trigger** (on empty space / screen) | Show / hide dock (or click screen-edge `<` / `>` arrow if hovered) | `"Show Controls"` / `"Hide Controls"` |
| **A** (right controller) | Play / Pause slideshow | `"Play / Pause"` |
| **B** (right controller) | Open File Browser (or hide dock / close menu per standard B hierarchy) | `"Files"` / `"Hide Controls"` |
| **X** (left controller) | Recenter view (hold) | `"Recenter"` |
| **Y** (left controller) | Hide / Show dock | `"Controls"` |
| **Left / Right Stick Left & Right** (flat mode) | Previous / Next picture (edge-triggered with hold-repeat every `0.35 s` after `0.45 s`) | `"Prev / Next"` |
| **D-pad Left / Right** (if bound) | Previous / Next picture (with hold-repeat) | `"Previous"` / `"Next"` |
| **Left / Right Bumper (`L1` / `R1`)** or **`SkipBack` / `SkipForward`** | Previous / Next picture | — |
| **Right Stick** in **180° / 360° sphere mode** | Horizontal pan / horizon tilt (same as 180°/360° video; use **Left Stick Left/Right**, **Bumpers**, or dock for Prev/Next in sphere mode!) | `"Pan / Tilt"`, Left Stick `"Prev / Next"` |
| **Grip + Trigger / Stick** | Grab, move, and distance/scale flat screen (or sphere zoom) — unchanged | — |

### 3.4 2D to 3D

Details, numbers and limits: [2D_TO_3D_PROTOTYPE.md, "Pictures"](2D_TO_3D_PROTOTYPE.md#pictures).

- **Pictures are flat unless asked otherwise.** The pill on a still picture sets **2D to 3D for Pictures** (saved, default off). It is separate from the videos' switch: neither changes the other.
- **On a `.webm` clip** the pill is the videos' switch, and a clip is in 3D exactly like an opened video. Picture → clip → picture changes neither the choice nor the screen that has the 3D worker.
- **Not eligible**: animated GIF / WebP / AVIF, 360° / 180° pictures, and stereo pictures by name (whole words `SBS`, `TB`, `OU`, `3D`, ..., `.mpo`, `.jps`).
- The picture shows flat at once; the depth eases in when its map is ready (about 0.12 s later), or is there from the start when the slideshow prepared it. Turning, screen size, curve, portrait and big pictures work as in 2D.
- Code: `App::updatePictureDepth`, `media/depth3d_still.*`, `VulkanRenderer::updatePictureDepth`. The turn job copies the pixels first if the depth worker still reads them.
- Tests: `depth3d_test --self-test` (mixed folder, separate settings, eligibility, the map cache), `music_shimmer_test --pictures` (what each eye gets).

---

## 4. Slideshow Settings (`src/ui/settings_menu.*`)

`VulkanRenderer` caps non-compact Settings pages at 12 visible cards (`hub::settingsMaxVisible`). Because `Playback & Tracks` already contains 11 cards, adding two rows there would exceed 12 and clip `Detailed Logs`. `Files & Web` currently has only 4 cards (`Download Folder`, `List View Columns`, `Shortcuts`, `Private Browsing`), so the picture slideshow settings are placed in **`Settings > Files & Web`** (bringing that page to 7 spacious cards):

| Section | Setting ID | Row Label | Control Type & Options | Default | Note Text | `settings.conf` Key & Values |
|---|---|---|---|---|---|---|
| `Files & Web` | `slideshow_interval` | `Slideshow Interval` | Segmented: `3 s` \| `5 s` \| `10 s` \| `20 s` | `10 s` (index `2`; `5 s` until 2026-12-25) | `"Time each picture stays on screen while a slideshow is playing."` | `slideshow_interval=5` (`3`, `5`, `10`, `20`) |
| `Files & Web` | `slideshow_gif_loop` | `GIFs & Clips` | Segmented: `Play Once` \| `Loop` | `Play Once` (`false`) | `"In a running slideshow: advance after one full GIF or .webm play, or loop until the slideshow interval has passed. A paused slideshow keeps both playing (a clip silently) but never advances."` | `slideshow_gif_loop=0` (`0` = Play Once, `1` = Loop) |
| `Files & Web` | `slideshow_progress` | `Slideshow Progress Bar` | Toggle | On | `"A thin bar under a picture of a running slideshow fills up until the next picture. Not for clips and videos: they move on when they end."` | `slideshow_progress=1` (`0` = off) |

**Interaction between settings and pause**:
- **Slideshow paused** (the default when opening a single picture so the user isn't surprised by unexpected movement; pressing Play on the dock or `A` starts the slideshow): stills stay on screen indefinitely, animated GIFs loop continuously at their native frame delays, and a `.webm` clip loops too (silently — see 6.4) while the user steps manually.
- **Slideshow playing + still picture**: advances to the next picture once `elapsedOnSlide >= intervalSec` (AND the next picture's decode has completed, if prefetched, or triggers decode immediately).
- **Slideshow playing + animated GIF + `Play Once` (default)**: plays every frame of the GIF once from frame `0` to `frameCount - 1`; once the final frame's delay finishes, advances immediately to the next item in the folder (even if the GIF was shorter or longer than `intervalSec`; for a degenerate 1-frame GIF, falls back to `intervalSec`).
- **Slideshow playing + animated GIF + `Loop`**: loops the GIF continuously and advances to the next folder item once `elapsedOnSlide >= intervalSec`.
- **Slideshow playing + `.webm` clip**: the same two rules, with the clip's own play-through as the GIF's frame sequence (6.4).
- **Single-picture folder (`count == 1`)**: Play/Pause remains responsive, GIFs loop continuously, a clip loops, and Prev/Next are no-ops without reloading or flickering.

---

## 5. Shared Folder Listing (`src/app/folder_media.*`)

Today `App::buildMusicQueue` and `App::noteFolderVideos` each inspect `browser_.entries()` or scan `std::filesystem::directory_iterator` with duplicated path-parent and vault-matching logic. We extract a shared module `src/app/folder_media.hpp` / `src/app/folder_media.cpp`:

```cpp
enum class FolderMediaKind { Pictures, PicturesAndClips, Audio, Videos };

struct FolderMediaList {
    std::vector<std::string> paths;   // full paths or remote URLs in sort order
    std::vector<std::string> labels;  // display names (decrypted inside vault, filename otherwise)
    int currentIndex = -1;            // index of targetPath in paths, or -1
};

FolderMediaList collectFolderMedia(const std::string& targetPath,
                                   FolderMediaKind kind,
                                   const Browser* browser,
                                   VaultManager* vault = nullptr);
```

**Behaviour**:
1. **Fast path — current `Browser` listing matches `targetPath`'s parent folder**: iterates `browser->entries()` in their exact current order (which already reflects `Browser::sortMode` — `0 = Name`, `1 = Newest`, `2 = Largest` — and `Browser::sortReversed`, works over `smb://` / `sftp://` / `dav://` / `davs://` without an extra network round-trip, and carries decrypted vault `Entry::label` values when browsing the unlocked vault). Filters non-directory entries matching `kind` (`isPictureFile`, `isAudioOnlyFile`, or `isVideoFile`).
2. **Disk fallback — opening a local path whose parent differs from `browser->currentPath()`**: scans `std::filesystem::directory_iterator(parent, skip_permission_denied)`, skips hidden dotfiles and `.pvrv` files outside the vault path (when inside an unlocked vault directory, uses `vault->nameOf` only while unlocked), filters by `kind`, and sorts using the **exact same comparator** as `Browser::sortEntries(sortMode, sortReversed)` (natural case-insensitive name order, `mtime` descending, or byte size descending, reversed when `sortReversed` is true).
3. **Consumer reuse**:
   - **Picture screen**: calls `collectFolderMedia(path, FolderMediaKind::PicturesAndClips, &browser_, &vault_)` to populate the folder playlist and `"i / N"` counter. `PicturesAndClips` is `isPictureFile || isWebClipFile` (`.webm`) and is used **only** by the slideshow; `Pictures` still means pictures only, so nothing else changes.
   - **`App::buildMusicQueue`**: calls `collectFolderMedia(firstPath, FolderMediaKind::Audio, &browser_, &vault_)` instead of duplicating directory scanning.
   - **`App::noteFolderVideos`**: calls `collectFolderMedia(playingPath, FolderMediaKind::Videos, &browser_, &vault_)` for video `Previous` / `Next` episode stepping.

---

## 6. Decoding Pipeline, Formats, Orientation & Memory Limits

### 6.1 Supported Formats & FFmpeg Decode (`src/media/picture_decoder.*`)

All decoding runs on a background worker thread (never on the XR frame thread) using FFmpeg software decoders (`softwareDecoderFor(codec_id)` so pictures never contend for V4L2-M2M hardware video decoder instances on SteamOS):

| Format | Extensions | Demuxer / Container | Decoder | Notes |
|---|---|---|---|---|
| JPEG | `.jpg`, `.jpeg` | `jpeg_pipe` / `image2` | `mjpeg` | EXIF APP1 orientation + GPano XMP |
| PNG | `.png` | `png_pipe` / `image2` | `png` (`zlib`) | PNG `eXIf` + XMP `iTXt` |
| GIF | `.gif` | `gif` | `gif` | Static or multi-frame animated with pts/duration delays |
| WebP | `.webp` | `webp_pipe` / `image2` | `webp` (VP8 / VP8L) | Lossy & lossless still WebP + RIFF `EXIF` / `XMP ` chunks *(FFmpeg 7.1 cannot decode animated `ANIM` WebP: it is reported as unsupported, with the message "This picture format is not supported")* |
| AVIF | `.avif` | `mov` (ISOBMFF) | `libdav1d` (`AV_CODEC_ID_AV1`) | Single-item and `AVStreamGroupTileGrid` tiled AVIF; `irot`/`imir` + `Exif` |
| HEIC / HEIF | `.heic`, `.heif` | `mov` (ISOBMFF) | `hevc` | Single-item and multi-tile iPhone grid HEIC (`AVStreamGroupTileGrid`); `irot`/`imir` + `Exif` |

**Tiled HEIC / AVIF (`AVStreamGroupTileGrid`)**:
Modern phone `.heic` photos are stored as a grid of 512×512 HEVC tiles (`fmt->nb_stream_groups` containing `AV_STREAM_GROUP_PARAMS_TILE_GRID`), where `fmt->streams[0]` is only a single corner tile. the picture decoder (free functions in `picture_decoder.hpp`) inspects `fmt->nb_stream_groups` first: when a tile grid is present, it decodes each referenced tile stream, places/scales it onto the `(grid->width × grid->height)` output canvas (respecting `horizontal_offset`, `vertical_offset`, `width`, `height`, and target downscale factor so a 48 MP tiled HEIC does not allocate a full 48 MP RGBA buffer when downscaling to 4096 px!), and applies orientation afterward.

**Remote & Vault I/O**:
- **Local files**: read via custom `AVIOContext` over `FILE*` (no raw path passed to FFmpeg logs).
- **Vault files (`.pvrv`)**: opened via `openVaultFormat` (`src/media/vault_avio.hpp`), passing only `"file" + safe_ext`.
- **Network shares (`smb://`, `sftp://`, `dav://`, `davs://`)**: opened via `openRemoteMedia` (`src/net/remote_fs.hpp`) wrapped in a custom seekable `AVIOContext` (`url = nullptr`), bracketed by `netplay::Guard` while reading so `ThumbnailCache` pauses background network thumbnailing during active picture fetches, and responsive to `cancel` atomic flags so skipping rapidly through an SMB folder aborts stale transfers cleanly.

### 6.2 Orientation (`1..8` + User 90° Steps)

`libavcodec` never rotates pixels during decode, and FFmpeg 7.x's `mov` and `webp` demuxers do not export `AV_FRAME_DATA_DISPLAYMATRIX` for HEIC/AVIF `irot`/`imir`/`Exif` or WebP `EXIF`. the picture decoder (free functions in `picture_decoder.hpp`) therefore combines:
1. A self-contained, bounds-checked header parser over the file's header bytes (up to 256 KiB, plus ISOBMFF `meta` box scan) supporting:
   - JPEG `APP1` (`Exif\0\0` → TIFF IFD0 tag `0x0112`, both `"II"` little-endian and `"MM"` big-endian),
   - PNG `eXIf` chunk,
   - RIFF WebP `EXIF` chunk,
   - ISOBMFF / HEIF / AVIF `Exif` item AND `ipco` `irot` (CCW 0/90/180/270°) + `imir` (vertical/horizontal mirror) item properties mapped to the equivalent EXIF `1..8` transform,
2. Fallback to FFmpeg frame/stream `"Orientation"` metadata or `AV_FRAME_DATA_DISPLAYMATRIX` when the header parser finds no tag.

All 8 EXIF orientations (`1` = normal, `2` = flip H, `3` = 180°, `4` = flip V, `5` = transpose, `6` = 90° CW, `7` = transverse, `8` = 270° CW) are composed with what the user turned the picture to into a single cache-friendly pixel pass on the worker thread. The user's turn is kept as an **absolute target orientation** (`1..8`, section 6.5), not as relative turns: `PictureDecodeOptions::orientationOverride` makes the decoder use it instead of the file's own value (`extraQuarterTurnsCw` is still there for a one-off turn), and the output size, the thumbnail fit and `sourceWidth` / `sourceHeight` all come from the final orientation (an odd number of turns swaps width and height; a thumbnail used to be sized before the swap). Rotating an already-loaded still picture in-place rotates the decoded RGBA buffer(s) by 90° without re-downloading over the network.

### 6.3 Memory & Texture Size Limits

| Content Kind | Max Decoded Dimensions | Peak CPU / GPU RGBA Memory | Policy |
|---|---|---|---|
| **Flat still photo** | Fit within **`2560 × 2560`** (aspect-preserved, never upscaled) | ≤ 25 MiB GPU texture (+ mip chain) | Downscaled on worker thread via `swscale` (`SWS_AREA` when shrinking >2×, `SWS_BILINEAR` otherwise), with FFmpeg's `lowres` (DCT 1/2, 1/4, 1/8) where the codec supports it. A flat screen shows ~2000 px across (1.8 m tall, 2–3 m away, headset ~25 px/deg), so 2560 keeps a margin at a fraction of the old 4096 decode, memory and upload. The staging buffer is persistent per slot and reused while the size is unchanged. |
| **180° / 360° still photo** (slot 0 immersive) | Fit within `min(8192, maxImageDimension2D) × 4096` when the sphere view is built; today the flat screen's `2560 × 2560` applies (shown flat) | ≤ 128 MiB GPU texture | Slot 0 plays alone in sphere mode; the higher limit preserves ~22 px/deg sharpness on 8K 360° panoramas. Section 8.2 raises `PictureDecodeOptions::maxDimension` for the sphere path. |
| **Animated GIF** | Fit within **`2048 × 2048`**, dynamically reduced if needed to stay within **`128 MiB`** total RGBA across up to **`240` frames** | ≤ 128 MiB CPU frame buffer + 1 GPU slot texture | Frame delays `<= 10 ms` (0 or 1 GIF centisecond) follow browser convention and become **`100 ms`**; delays `>= 20 ms` are honoured as-is. If a GIF has >240 frames, frames beyond 240 are capped cleanly with a debug log rather than exhausting RAM. |
| **Prefetch** | 1 decoded next-slide entry (stills only, ≤ 64 MiB) | ≤ 64 MiB | Optional single-item lookahead only when slideshow is playing locally (never prefetch over SMB while another stream is active). |
| **`.webm` clip** | The clip's own size (the video slot's textures: one NV12 frame, or a hardware DMA-BUF import) | ~a video frame, not a frame sequence | Played through the **video path** (6.4): no RGBA frame decode, so the GIF caps above do not apply to it. |

### 6.4 WebM clips in the Slideshow

Folders downloaded from the web often mix animated GIFs with short `.webm` clips. Such a clip is part of
the folder's slideshow, in the folder's order, and behaves like an animated GIF — but it is **not**
decoded into frames.

**Decision: the video path.** A slideshow clip plays on the picture screen's own `MediaEngine`, exactly as
a video would on that screen, but always **decoded in software** (see "Software decode" below), the
screen shows the video frame, and the clip's audio comes out as it would for a video. The picture dock,
`i / N` counter, screen title and Prev/Next/Play-Pause stay the picture ones. The reason for not decoding
frames like a GIF: the GIF caps (2048 px, 240 frames, 128 MiB) exist because a GIF is held in RAM as RGBA
frames; web clips are routinely longer than 240 frames (12 s at 25 fps is 300), so a frame-decoded clip
would be truncated or huge, while the video path streams it with one frame of memory and the hardware
decoder the player already uses.

**The change from slide to slide (2026-12-24).** A picture / slideshow screen keeps ONE screen image (an
OpenXR swapchain) across slide changes, flat <-> 3D and across shapes: a capacity image that holds the usual
sizes, grown (width snapped up a step, height with an eighth of headroom) only when a slide really needs more,
and freed only when the screen closes or stops being a picture screen. Each slide draws into a sub-rect of it
and is submitted as that `imageRect`; the whole image is cleared on every copy, so whatever lies outside the
rect (also where a larger slide was before) is defined. With 2D to 3D on, the layout no longer flips flat for
the ~40 ms until the new depth map arrives: both eyes are drawn flat in the side-by-side layout instead
(`recordScreenCopy`). No `vkDeviceWaitIdle` runs in a slide change any more: replaced layer images, video
textures and depth maps are retired and destroyed once every view submission has finished (frame count for
swapchain handles, `xr/retired_swapchains.hpp`; the all-fences check in `reapRetiredWeb` for textures and
descriptor sets, which are replaced, never rewritten in use). A layer is never submitted before a copy has
been recorded into its image, and a copy whose command buffer could not be begun or submitted is retried
instead of marked done. Cost: the capacity image is kept while the screen is open - about 12-25 MB per image
(the runtime's image count, usually 3, multiplies that) for the usual slide sizes, more after an unusually
large slide; three picture screens can be open. `tools/slide_change_test <scratch dir>` steps through clips
and pictures of many sizes, flat and in 3D, poisoned memory, and checks every image the compositor gets
(including the texels outside the submitted rect), that a slide change once the capacity is warm makes no new
swapchain and no device-wide wait, and that no replaced image goes too early (with the player's own code for
letting go of them, `xr/layer_swapchains.cpp`; only the runtime is a stand-in; needs any Vulkan device, e.g.
lavapipe, and the `ffmpeg` CLI). The log line `Slide on screen N: its layer WxH is the last slide's` now says
the capacity image was kept; `is new` means it grew. `Slide clip on screen N: first frame WxH, bottom right
decoded` (or `EMPTY (shows green)`) still says whether the decoder's frame was already wrong.

**Software decode (2026-12-13).** Stepping back and forth through a slideshow with hardware-decoded VP9
clips crashed the headset's kernel: `BUG: Bad page map` on a `qcom-iris-decoder` (`/dev/video22`)
mapping, then an oops in `__zap_vma_range` inside the `munmap` of a capture buffer, while a retired clip
engine was closed. The dying thread held the player's mmap lock: the player, its watchdog, journald and
sshd all blocked and the headset needed a hard reset. Opening and closing a hardware decoder session
every few seconds is the pattern the Iris driver does not survive, and a slideshow is exactly that, so
every clip engine is told `MediaEngine::setSoftwareDecodeUpTo(kClipSoftwareDecodePixels)` (any size)
and never opens `/dev/video*`. Web clips are short and small; software VP8 / VP9 / AV1 handles them.
Videos (and Play Folder's *video* playlist) keep the hardware decoder (VP9 up to 1080p excepted, see below). `stopPictureClip()` also drops a
frame the renderer did not import (`ScreenState::drmFrame`), so a decoder's last reference is always
released by its engine's close.

**A `.webm` opened as a video: VP9 in software too (2026-12-15, `src/media/decoder_policy.hpp`).** The
owner's headset log of a VP9 1280x720 / 782x720 clip opened on its own (hardware, `vp9_v4l2m2m`): right
after the open `ERROR FFmpeg: [vp9_v4l2m2m] capture: driver decode error`, "last message repeated 3-5
times" every ~1.5 s for the whole clip, late and dropped frames in PERF, felt as jumps back on the
timeline. H.264 in the same session was clean, VP8 (software) too. So **VP9 up to 1920x1088 pixels is
decoded in software by default** (`vp9InSoftware`; the cut-off is a quarter of the 4K60 that
`softwareKeepsUp` already trusts FFmpeg's VP9 with on the Frame's CPU, and the clips above are software
anyway); bigger VP9 stays on the hardware, zero-copy. `PIXELVR_VP9_SW=1` / `PIXELVR_VP9_HW=1` force it
either way (both: software); `PIXELVR_FORCE_SW=1` still wins over everything. The open log says
`vp9 8-bit WxH: software decoder (hardware: VP9 up to 1080p is decoded in software)` and then
`codec=vp9 (software)`.

**Any hardware decoder: decode errors reopen in software, once.** libavcodec's v4l2m2m marks every
picture the driver flagged (`V4L2_BUF_FLAG_ERROR`, the "driver decode error" line) with
`FF_DECODE_ERROR_INVALID_BITSTREAM` in `AVFrame::decode_error_flags` (checked against FFmpeg 8.0's
`v4l2_buffers.c`), and `avcodec_receive_frame` can return `AVERROR_INVALIDDATA`; the decode thread counts
those, never log text (`DecodeErrorWindow`: 3 within 2 s). Then it reopens the video in software through
the seek path, at the position shown (a fresh decoder, audio re-anchored there, pause untouched), logs
`hardware decoder X reported 3 decode errors within 2000 ms: reopening the video in software (...) at N s,
hardware off for this file` (no file name), and drops every flagged picture (none is shown). The errors are
counted per stretch: a seek restarts the count. This happens **once per open**; the file is **banned from the hardware** for the rest of the run (`HwBanList`, a hash of the path in
memory; opening it again says `(hardware: it gave decode errors earlier in this session)`). Unlike the
existing "decoder stopped" handover (`tripDecoder`, only before a dma-buf was shown) it also works after
zero-copy frames were on screen. It opens no hardware session, so it never churns the driver; and every
`open()` waits until `kMinHardwareOpenGapMs` (1.5 s) after the previous hardware open (`HwOpenGate::reserve`,
on the open worker thread, abortable: a cancelled wait opens nothing; log `waiting N ms since the last
hardware decoder session`). Seek reopens do not wait (scrubbing must not stall) but are counted. Like
`tripDecoder`, the fallback only happens where software keeps up (`softwareKeepsUp`; up to 4K60, AV1 8K30):
above that the hardware stays, glitches and all, rather than a slideshow.

**Timeline.** A clip with a known length shows the video timeline in the dock's groove (only the
`i / N` counter stays, at the left): drag it or push the right stick to scrub, one seek on release
(`App::clipTimelineEngine`, `curSeek`). The seek lands at most 0.25 s before the end (`clipSeekTarget`)
so a running slideshow does not advance at once; while the timeline is held the slideshow neither ends
the clip nor advances, and a slide that changes mid-drag drops the seek (`ScreenState::picClipSerial`).
The keyframe preview works for local and vault clips. The D-pad and the bumpers keep stepping slides
(the left stick's ±30 s step is off on a clip). A panel opening during a scrub drops it.

**What is a slideshow clip.** `isWebClipFile(name)` = `.webm` (in `src/util/media_files.hpp`). Only
`.webm` joins the slideshow (`FolderMediaKind::PicturesAndClips`); a `.webm` opened from the browser on
its own stays a normal video (`loadMedia` never routes it through `openPicture`).

**One engine per clip, and the frame thread never waits for one (`src/app/clip_engine.hpp`).** The
player once froze completely while a Play Folder slideshow stepped from one `.webm` to the next (the
headset log: the clip opened with `vp9_v4l2m2m`, the frame loop's heartbeat stopped ~10 s later, the
watchdog said `stalled=1` and nothing more). The step at a clip's end ran on the frame thread:
`stopPictureClip()` joined the clip's open thread and called `MediaEngine::close()` on the screen's
engine — which joins the decode and read-ahead threads and closes the V4L2 hardware decoder, where a
driver can block — and the next clip then opened on that same engine object. So:

- each slideshow clip gets **its own `MediaEngine`** (`ScreenState::clip`, a `ClipEngineSession`), never
  the screen's video engine: a picture screen's video engine stays idle (and a clip can never be closed
  out from under a video's open, or the other way round);
- `startOpen()` creates the engine and runs `open()` on a worker thread; `pollOpen()` joins that thread
  only after its `open()` has returned (never while it works);
- `stop()` — a step, an end of clip, a close, a video replacing the picture — hands the engine to
  **`ClipEngineReaper`**, one background thread that runs `close()` in retire order, and returns at
  once. An open still inside a network call is marked *abandoned* and is reaped when it returns. Each
  `retire()` returns a promise the next clip's worker waits on (up to 8 s) before it opens, so the one
  hardware decoder session is free again without the frame thread's waiting for it. A **video that
  replaces the picture** waits on that same promise (`ClipEngineSession::previousClose()`) in its own
  open thread, so its hardware decoder does not race the reaper's close of the clip engine;
- the watchdog thread's pause-on-removal (`setPausedAnyThread`) and the frame loop's mute / volume
  reach the engine under a lock that keeps it alive (`shared_ptr`), never through a raw pointer.

`clip.busy()` (opening or abandoned), `clip.opening()`, `clip.abandoned()` and `clip.engine()` replace
the old `picClipOpening` / `picClipAbandoned` / `picClipThread` fields. The session is a template so a
headless test can drive it with a fake engine (picture_test: no `open()` or `close()` on the stepping
thread, a stop that does not wait for the close, the next open after the previous close).

**Playing it (`src/app/app_picture.cpp`).**
- `startPictureLoad` sees the slide is a clip and calls `startPictureClip`: a fresh engine's `open()`
  runs on a worker thread (never on the frame thread; an SMB connect may take seconds) and the still that
  was on the screen stays visible until the clip's first frame arrives. On that frame the picture texture is
  released (`VulkanRenderer::releasePictureTexture`) and the video shows; `pictureAspect` then reports the
  clip's shape (the screen takes the video's aspect, as for a still).
- Frames are fed each frame like a video (`latestFrame` / `latestDrmFrame` → `updateVideoTexture` /
  `updateVideoDmabuf`), with the same seek/release handshake.
- One open at a time per screen: a step or a close while an open is still inside a network call aborts
  it and reaps it when it returns (`reapPictureClipOpen`); a following slide waits for it
  (`picClipPendingPath`), and a video load for the same screen waits too (`deferredAfterClipOpen`,
  started by `pollMediaOpens`). A picture opened while a *video* was still opening owns that video's
  engine until it returns (a picture sets `sc.open`, unlike a video load); its clip slide waits the same
  way and `pollMediaOpens` starts it the moment the abandoned open is reaped. Until then
  `clipEngineOpening()` is true for the picture screen, so nothing on the frame thread reads the engine
  fields that open thread owns.
- A clip whose audio track is damaged (the owner's log showed `[opus] Error parsing Opus packet header`)
  is no special case: the picture plays on while FFmpeg reports the bad packets, and a clip that cannot
  open or whose decoder gives up is skipped by a running slideshow like any unreadable picture
  (`"Skipped an unreadable clip"`). Neither can freeze the frame loop: nothing it does is on that thread.

**Timing (mirrors the GIF rules).** `SlideshowController` gets `onClipLoaded(duration)` and answers the
engine's end with `onClipEnded()`:
- **Play Once** (default), slideshow running: the clip plays to its end, then the slideshow moves on —
  even if that is shorter or longer than the interval.
- **Loop**, slideshow running: the clip loops; at the first end at which `elapsedOnSlide >= interval`, the
  slideshow moves on. It therefore always plays through at least once (a 40 s clip with a 5 s interval is
  shown once in full, not cut at 5 s).
- **Unknown length** (`duration <= 0`): the interval moves the slideshow on like a still — unless the
  engine reports the clip's end first, which the rules above then decide (Play Once moves on at that
  end; Loop restarts the clip and waits for the interval).
- **Paused slideshow**: Pause pressed while a clip plays pauses the clip with the slideshow (its frame
  stays up, silent); Play goes on from there (before, it kept animating, which read as "Pause does not
  work": a clip has a timeline and sound, unlike a GIF). A clip that comes up while the slideshow is
  paused (stepped to, or opened on its own) still plays and loops silently like an animated GIF, until
  Pause is pressed on it. A timeline seek while it is held moves the position; the picture updates on
  Play. Only a change of that hold is applied to the engine, so a 360 video pausing the other screens
  keeps their clips paused. Stepping moves on. With the slideshow running, the two rules above apply (Play Once moves on at the
  clip's end, Loop at the first end after the interval).
- Stepping (dock, bumpers, sticks, edge arrows), `i / N` and wrap-around treat pictures, GIFs and clips
  alike; any step resets the timing and stops the clip.

**Audio.** A clip's audio follows the screen's own `ScreenState::volume` / `muted` exactly like a video's
(applied by the frame loop): a muted screen stays silent, and multi-screen `Audio follow` mutes the
screens that are not selected. Nothing is heard while the slideshow is **paused** (a clip then animates
silently, like the GIF it stands in for) or before a clip's first frame is on screen: sound only comes
with a running slideshow, i.e. after the user pressed Play. The picture dock's volume pill (below
Loop) sets the screen's volume and mute, as on a video; `Audio follow` applies too. A clip that is skipped or fails makes no sound.

**Headset removed.** With *Settings › Display & Cinema › Pause When Headset Is Removed* on (the
default), a playing clip pauses with its sound (the screen keeps the frame) and the slideshow's advance
holds: a still's or a GIF's interval stands still too (it already did in practice, as the runtime stops the
frame loop, but the first ~3 s used to count). When the headset is worn again the clip plays on, and the
picture on screen gets a whole interval again, so it never switches the moment the user looks (also after
any gap of more than 1.5 s without frames, whatever the setting). A video behaves as before (it stays paused until the
user resumes it). With the setting off, a clip keeps playing and the slideshow keeps advancing like a
video would.

**Network, vault and logs.** A clip on a share opens through `MediaEngine`'s usual network path (its own
connection, counted in `netplay` so thumbnail work yields), is never prefetched (no lookahead for a clip),
and a network failure opening one pauses the slideshow with `"Network error loading clip"` instead of
failing through the whole share; a corrupt local clip is skipped like an unreadable picture. Vault
clips (`.pvrv`) open like vault videos (the vault must be unlocked; locking closes the screen); every log
line goes through `log::shown` / `VaultManager::forLog`, and the engine's own FFmpeg logging is already
path-redacted.

### 6.5 Turned Pictures Are Kept For Good (`src/app/picture_orientation*.{hpp,cpp}`, `src/media/jpeg_orientation.*`)

The turn buttons (3.2) used to be a session memory (`pictureRotations_`). A turn now survives a restart and
shows on the card thumbnails, folder mosaics and the filmstrip at once. What is stored is the **absolute
EXIF-style orientation `1..8` of the stored pixels** (`compose(finalOrientation, turn)`), not relative
turns, so a decode that races the file being rewritten shows the same picture before and after. Where it
lives depends on the file:

| File | Where the turn is kept |
|---|---|
| JPEG on a local disk, `smb://`, `sftp://`, `dav://`, `davs://` | **In the file**: the standard EXIF Orientation tag, written losslessly (below) |
| JPEG that cannot be written (read-only share or file, MPF the writer will not touch, a 64 KiB Exif overflow, a changed file) | The player's own store (below); a read-only refusal shows one short notice, `"Saved in the player: the file is read-only"`, no names |
| PNG, WebP, GIF, HEIC / HEIF / AVIF | The player's own store |
| Every vault picture (`.pvrv`, vault shares) | The player's own *encrypted* store; **never written to the file** |

**The service** (`PictureOrientationService`, one serial worker thread; the frame thread only records and
polls). `turned(path, target, fileOwn, size, mtime)` remembers the turn in memory at once (the decoder, the
thumbnails and a reopened picture ask `target(path, size, mtime)`); a JPEG's write starts **2 s after the
last turn**, or at once when the slide changes or the screen closes (`flush`). `target == fileOwn` (turned
back to what the file says) forgets the entry. An entry is checked against the size and date it was made
for (a local file's are read by the worker); a file that changed makes it stale and it is dropped. Events
(`Written`, `Stored`, `ReadOnly`, `Dropped`) are polled by `App::pictureOrientationUpdate()` each frame; a
file move / rename retargets entries (`retarget`), moving into the vault or removing a share forgets them.
Quitting inside the 2 s leaves the entry pending: it is written ~30 s after the next start (`kRetryMs`;
a server that could not be reached, or a network video that is open, is retried the same way).

**The JPEG writer** (`writeJpegOrientation`, `src/app/picture_orientation_writer.cpp`, one algorithm over
the `EditFs` interface in `src/util/edit_fs.hpp`; backends: local POSIX, libsmbclient, libssh SFTP, and a
whole-file GET / conditional PUT for WebDAV). `planJpegOrientation` (`src/media/jpeg_orientation.*`, a pure
function over the header bytes) decides, and the picture data (every byte from SOS on) is never touched,
never re-encoded:

- the first Exif APP1 with an Orientation tag (the one `parsePictureHeader` reads): the two tag bytes are
  patched **in place** (same length: `pwrite` + sync, then the old modification time is put back);
- an Exif APP1 without the tag: a corrected copy of IFD0 with the tag is appended to that segment;
- no Exif at all: a 36-byte big-endian Exif segment is inserted after SOI (after JFIF / JFXX when present);
- refused (the player keeps it itself): not a JPEG, a header cut off, a segment that would pass 64 KiB, an
  MPF block whose offsets a longer segment would break. XMP's `tiff:Orientation` is not patched.
A change of length is written as a hidden temp file next to the original (`.name.<tag>.pvtmp`, which the
browsers skip), streamed in 256 KiB chunks, re-checked against the original (size / date), then renamed over
it; a failure removes the temp file. Before anything is written the file is compared with what the player
saw (size, modification time, and the old bytes re-read): another state is `Changed` and nothing is written.
Over SMB the rename steps the old file aside first (SMB renames do not replace); over SFTP the same
(`replaceViaAside`, `util/edit_fs.hpp`). If the connection drops between the two renames the old file is
put back, tried three times; if that fails too nothing is deleted: the original stays under its hidden
`.pvtmp` name next to the whole new copy, and the log names the hidden file (`Failed`, kept in the player).
over WebDAV the file is fetched whole (up to `kMaxPictureFileBytes`, 256 MiB; a larger file is refused), changed in memory and PUT back with `If-Match` (a strong
ETag) or else `If-Unmodified-Since` (a server that gives neither: refused, the player keeps the turn); a 412 is `Changed`, 403 / 405 / 423 / 409 are read-only, 401 a login, 5xx
and a broken connection are retried later. A server that wants a login answers the first PUT with 401, so
the upload can rewind (`CURLOPT_SEEKFUNCTION`). Nothing is written while a network video is open
(`netplay::openStreams() != 0`: `Busy`, retried), nor when the share's login is blocked.

*What a share keeps of the date.* A local file, SMB (with a login) and SFTP get their modification time back
(`utimensat`, `smbc_utimes`, `sftp_utimes`). WebDAV cannot (a PUT sets it); the listing shows the new date.
An anonymous SMB guest cannot set the date of a file it just created, and Samba's own create mask applies
to the new file. A hard link is not kept by a rewrite (an in-place edit keeps it); ownership and permission
bits are copied where the backend has them.

**The stores.** `~/.config/pixelvr/picture_orientation.tsv` (public entries): `path`, `target`, `size`,
`mtime`, `touched`, `pending` per line, saved with temp + rename, at most 5000 entries (the oldest go).
Vault items are **not** in it: they are in `<internal vault dir>/picture_orientation.bin`, an
`encryptBlob` of lines `hex(keyedName)  target  touched` (the key is `vaultcrypto::keyedName` of `"pictureorientation\n"` plus the file name, or the whole path when it has no extension,
so no plain name is ever stored), behind a magic line
because the cipher has no authentication (a wrong key is told by the magic). The vault store is read on the
worker after the vault unlocks (`tick()` sees the key), saved when changed, wiped from memory when the vault
locks (`vaultLocked()`, called from `pictureForgetPrivate`; queued vault work is dropped by a generation
counter), and never overwritten when it could not be read. A vault item never produces an event or a log
line, and nothing about the vault is touched while it is locked.

**Thumbnails follow the turn.** `ThumbnailCache::setOrientationLookup` (given by `App`: `(path, size,
mtime) -> orientation, 0 = none`) feeds every picture decode as `orientationOverride`; the orientation is
part of the disk key (`key + "\no<N>"` for local files, the vault thumbnails and the network `remoteBase`),
so a turned picture's thumbnail is its own file. After a turn `App::pictureOrientationChanged(path)` calls
`ThumbnailCache::invalidate(path, size, mtime)` (memory entries, queued work, failures, the plain and every
override disk variant, the folder mosaic counters and the stale mosaic file, then a fresh request),
`VulkanRenderer::dropFilmstripThumbnail` and erases the filmstrip's aspect. A decode that was already
running with another orientation is discarded and asked again. The dock's degree text is the number of
clockwise turns from the file's own orientation (`ScreenState::picFileExif`), which a successful write
resets to 0.

**Not done / limits.** XMP and the Exif thumbnail inside a JPEG are not patched. Both are in the nettest
(`turn` section) and `picture_test` (planner for all 8x8 orientations in both byte orders, the local writer,
the stores, override decode with odd turns, turned thumbnails); not checked on a headset.

---

## 7. Error Handling & Privacy

- **Unreadable / corrupt file or unsupported sub-format (e.g. animated WebP)**:
  - Never crashes or stalls the render loop.
  - **Opened directly from the browser**: keeps the user informed via a clear status notice (browser error banner or dock hint `"Cannot open picture"`), leaving any existing valid screen intact or closing an empty slot cleanly.
  - **Encountered during an active multi-picture slideshow**: logs a redacted warning (`log::shown`), skips past the bad file to the next readable picture in the folder, and shows a brief dock hint (`"Skipped unreadable picture"`). If *every* file in the folder fails (after trying up to `N` entries once), pauses the slideshow and shows `"Cannot open picture"`.
  - **A `.webm` clip that will not open** follows the same rules: a corrupt local clip is skipped (`"Skipped an unreadable clip"`); a network failure is treated as a network error (`"Network error loading clip"`, slideshow paused) so it does not fail through every clip on the share. A still that was on the screen stays up. A decoder that gives up **after** the clip's first frame is treated like a corrupt clip too (a running slideshow skips it and its held frame; a paused one keeps the last frame and says `"Cannot open clip"`), so the slideshow can never freeze on a dead decoder.
- **Network drop (`smb://`, `sftp://`, `dav://`)**:
  - The currently displayed texture stays visible on screen; if loading the next slide fails due to a network error, the slideshow pauses automatically (so it doesn't rapidly fail-skip all 500 SMB entries while offline) and displays `"Network error loading picture"` in the dock hint so the user can resume once connectivity returns.
- **Vault & log privacy**:
  - Every log message passes paths/URLs through `VaultManager::forLog` / `log::shown(...)`.
  - Custom `AVIOContext` passes `nullptr` (or `"file.ext"` for `VaultAvio`) to FFmpeg so `av_log` can never print paths, hostnames, or credentials.
  - `performVaultLock()` immediately closes any picture screen whose current path or folder playlist contains a vault path, tells the orientation service that the vault locked (its encrypted entries leave the memory, section 6.5), and clears browser card thumbnails.

---

## 8. 180° / 360° Equirectangular Photos

### 8.1 Detection Rules (`detectPictureProjection`)

Video projection auto-detection (`app.cpp`) includes resolution heuristics (`2700`, `3000`, `3600`, `5400`, `5760` in filenames or `height >= 2600 && aspect ≈ 2.0`) that are safe for VR video clips but **unsafe for photos**: camera filenames like `IMG_3600.JPG` or cropped 2:1 panoramic flat landscapes (`6000×3000`) would falsely open as 3D SBS VR180!

For pictures, auto-detection uses dedicated photo rules (and **always defaults `StereoMode` to `Mono`**):

1. **GPano XMP metadata** (highest priority — embedded by 360°/180° cameras, Photosphere, Ricoh Theta, Insta360, DJI, etc.):
   - Checks `<GPano:ProjectionType>equirectangular</GPano:ProjectionType>` or `GPano:ProjectionType="equirectangular"` (case-insensitive).
   - Reads `GPano:FullPanoWidthPixels` and `GPano:CroppedAreaImageWidthPixels` when present:
     - If `CroppedAreaImageWidthPixels / FullPanoWidthPixels` ∈ `[0.35, 0.65]` → **`ProjectionMode::Equirect180`**.
     - Otherwise → **`ProjectionMode::Equirect360`**.
2. **FFmpeg spherical side data** (`AV_PKT_DATA_SPHERICAL` on container stream) → `Equirect180` or `Equirect360` per yaw bounds.
3. **Explicit VR filename tokens** (only when no conflicting flat metadata exists):
   - **360° tokens**: `vr360`, `360vr`, `360x180`, `equirect`, `equirectangular`, `photosphere`, or standalone token `360` bounded by non-alphanumeric separators when the image aspect ratio is also near `2:1` (`1.85..2.15`) — preventing `IMG_0360.JPG` (4:3) from triggering 360°!
   - **180° tokens**: `vr180`, `180vr`, `180x180`, or standalone token `180` bounded by separators when aspect ratio is near `1:1` (`0.90..1.10`) or `2:1` (`1.85..2.15`).
   - Note: `IMG_3600.JPG` has token `3600` (not `360`), so it never false-triggers.
4. **Manual override**: the dock's `Format` button (`2D Flat` / `VR180` / `VR360`, plus manual `3D Side-by-Side` / `3D Top-Bottom` if the user explicitly picks one in the Format menu) works on any picture at any time, and per-file format choices are remembered in `PlaybackStateStore` just like videos.

### 8.2 Sphere Rendering Path (NOT built: next step)

Status: the decoder detects GPano XMP and the file-name rules (`DecodedPicture::projectionHint`), the browser shows `VR360` / `VR180` badges, and a picture that is a 360/180 photo opens **flat** with the title and dock info "360/180 picture, shown flat". Showing it on a sphere was left out because it cannot be tried here (no headset) and touches the video sphere path.

Design for the next step: `shaders/video_sphere.frag` takes one `combinedImageSampler` at `set = 0, binding = 0`, the layout of `textSetLayout_`, so `webTex_[0].set` can be bound to a sphere pipeline built from `sphere.vert.spv` + `video_sphere.frag.spv` with `textSetLayout_` (`range = {0, 1, rangeFlag(), 0}`, `conversion = {1, 1, 0, 0}`). When the projection is not flat and the picture is on slot 0, `sphereVideoPath` would bind that pipeline. Recenter, pitch, stick pan and zoom then work as for video. Open points: what to do with other open screens, the dock's Format pill (enable it for pictures), and 180 photos' half-sphere seam.

---

## 9. File Browser & ThumbnailCache Extensions

- **`src/util/media_files.hpp`**:
  - Adds `isPictureFile(ext)` (`.jpg`, `.jpeg`, `.png`, `.gif`, `.webp`, `.avif`, `.heic`, `.heif`), `isGifFile(ext)` (`.gif`), `isWebClipFile(ext)` (`.webm`; a slideshow clip, still an ordinary video), and `isVideoFile(ext)` (`isPlayableFile && !isAudioOnlyFile && !isPictureFile`).
  - Includes `isPictureFile(ext)` in `isPlayableFile(ext)` so local, vault, and remote (`smb://`, `sftp://`, `dav://`, `davs://`) directory listings include pictures automatically.
- **`src/ui/thumbnail_cache.*`**:
  - Routes `isPictureFile` items in `extractThumbnailAndMeta` through `decodePicture` (`thumbWidth/Height`; for a network file the bytes are read through `readPictureBytes`, capped at 48 MiB) (`384 × 216` card RGBA, center-cropped `cover` fill with EXIF / `irot` / `imir` orientation applied so portrait phone photos are right-side-up on cards!).
  - Sets `MetaInfo`: `width`, `height`, `durationSec = 0.0`, `stereoHint = 0` (never 3D SBS!), and `projectionHint` (`1 = 360°`, `2 = 180°` when GPano XMP / spherical metadata is present).
  - Preserves all existing concurrency, network, and vault invariants: 2 local worker threads, 1 network worker serialized via `netDecodeBegin()` / `netDecodeEnd()`, paused while an open network stream lacks its cushion (`netplay::backgroundMayRead`; thumbnails made before still come from the disk), encrypted `.pvrt` disk cache for vault thumbnails, and `log::shown(...)` redaction everywhere.
- **Browser cards & folder subtitles (`src/ui/browser.cpp`, `src/app/app.cpp`)**:
  - Folder subtitles are unchanged (not done: counting photos).
  - Picture cards omit the `"--"` video duration pill, display dimensions (`"4032×3024"`) once metadata is cached, and carry clear format badges (`PHOTO`, `GIF`, `VR360`, or `VR180`).

---

## 10. Play Folder, the step queue & the thumbnail filmstrip (PV1, v3)

### 10.1 "Play Folder" (an explicit choice)

The file browser's Options menu gains a **Play Folder** row for every picture, GIF, `.webm` and video
(flat or 180° / 360°) — and for a folder's own card, which plays *that* folder (see below). It plays **every
file of that kind group in the same folder, in the browser's current sort order and direction**,
starting at the chosen file:

| Chosen file | `folderPlayKind` | Play Folder does |
|---|---|---|
| `.jpg`, `.jpeg`, `.png`, `.gif`, `.webp`, `.avif`, `.heic`, `.heif` | `Pictures` | Opens the picture slideshow (`collectFolderMedia(path, PicturesAndClips)`) **playing**, centred on this file. |
| `.webm` | `Pictures` | The same slideshow; the clip behaves like an animated GIF (section 6.4). |
| any other `isVideoFile` (`.mp4`, `.mkv`, …) | `Videos` | A **video playlist** on that screen (`collectFolderMedia(path, Videos)`, the same list the bumpers step through). At a video's natural end the next one starts; the last one stops with `End of folder`. **Movie folders** among the folder's subfolders add their movie (below): that case is read on a worker. |
| a 180° / 360° video | `Videos` | The same playlist: flat and VR videos are **one mixed list** (section *VR videos in a playlist* below). |

Opening a single file with `A` / trigger is unchanged: a `.webm` or video plays alone, a picture still
opens in its folder (paused), and a single picture can be stepped through. The playlist flag lives on
`ScreenState::videoPlaylist`; opening any other file from the browser clears it. The end-of-video check
runs in `App::updateStalls` (paused / seeking / Plex hand-offs are left alone); the next load uses the
existing `loadMedia` path, so format, resume point, subtitles and the multi-screen placement are the
same as a bumper step.

`folderPlayKind(name)` lives in `src/util/media_files.hpp` and is unit-tested.

#### VR videos in a playlist (2026-12-14)

A folder can hold flat and 180° / 360° videos side by side; Play Folder plays them as **one playlist in
the browser's order**. Stepping onto a VR video (its end, the bumpers, the filmstrip) switches the screen
into the immersive view; the next flat one switches back to a flat screen. The rule that a VR video plays
alone stays:

- Whether an item is VR is `App::looksImmersive` (remembered format → file name → thumbnail metadata),
  asked for the one item being stepped to (`App::playPlaylistItem`, the one path of every step).
- A VR video always plays on the main screen. A playlist on screen 2 / 3 moves there with it (the main
  screen takes the list up like a Play Folder start; the old screen closes, its list with it). The same
  happens when a video turns out to be VR only once opened (`finishLoadMedia`'s move).
- **Other screens open:** a step the user asked for (bumper, filmstrip) asks first: *Play the VR video?*
  — `Play` closes the other screens and the playlist goes on in VR, `Cancel` / B keep everything as it
  was. The automatic step at a video's end asks nobody: it goes over VR videos while other screens are
  open (`nextPlaylistVideoIndex()`, headless-tested) and plays the next flat one.
- `loadMedia` decides "plays on the main screen" with `looksImmersive` too (not by the name alone), so a VR
  video known by its remembered format or its thumbnail opens there at once instead of being opened on
  another screen, closed and opened again. (A bench run keeps the name rule: it reads no memory.)
- In the immersive view a **bumper tap** steps the playlist like on a flat screen (holding a bumper still
  pans / tilts with the sticks; a stick moved during the hold spoils the tap). Only a Play Folder playlist
  steps in VR: a single VR file's folder is not browsed blind. The filmstrip shows above the dock there
  as well.
- **Iris safety:** a step waits until the video playing now has been open for 1.5 s
  (`kPlaylistStepGap`; `ScreenState::stepPath`, played by `updateStalls`). Taps meanwhile add up from the
  waiting item. Fast open/close of hardware decoder sessions (8K VR above all) has frozen the headset's
  kernel before.
- **Thumbnails** of 180° / 360° videos (browser cards and the filmstrip) show the view **straight ahead**:
  90° of one eye, a 16:9 card high (`vrThumbnailCrop`, headless-tested), instead of the whole eye squeezed
  into the card. Known by the file's metadata or its name. Older VR thumbnails are made again once
  (stamps `.vr-ahead-1` / `.vr-ahead-2` in the plain cache's folder; the vault's thumbnails all at once, since
  their files say nothing without the key; a folder that does not exist yet just gets its stamp).

A "Play Folder" the "play where?" picker never answered (Cancel, one step back, the browser or hub
closing, a vault lock, a refused download) is abandoned rather than left pending, so opening that same
file alone later does not turn into a playlist.

#### Play Folder on a FOLDER card

A folder's own card (the folder seen from its parent) has the same **Play Folder** row: local folders,
folders inside the vault, and folders inside a share (a workgroup / server / share row is not a folder
card). It plays **that folder's** media, starting at the first item in the browser's own sort order and
direction:

| The folder holds | Play Folder does |
|---|---|
| pictures / GIFs / `.webm` (and no videos) | the picture slideshow, **playing**, from the first of them |
| videos of one kind only (flat, or 180° / 360°) | the video playlist, from the first of them (at each end the next plays; the last says `End of folder`) |
| **flat and VR videos** | **asks**: `Play All Videos` (first, the default) / `Only Flat Videos` / `Only VR Videos` (and `Cancel`). Which is which comes from the names, on the worker (`FolderPlayGroups::videoVr`; `folderPlayRows`, `folderPlayVideosFor`, headless-tested) |
| **pictures and videos** | **asks**, with the rows `Play Pictures & Clips` / `Play Videos` (with mixed videos the three video rows above) and `Cancel`; B also closes it. No group is "bigger wins": the user picks, since both are one press away and guessing wrong would start the wrong kind of screen |
| nothing playable | says `Nothing to play in this folder` (a short notice). For a local or vault folder this is exact; a share's listing is one network read the same answer comes from |
| **movie folders** among its subfolders | the movie of each one is in the video playlist too (next section); a movie-folder card itself plays its **parent's** playlist |

**Never on the frame thread.** The folder's listing is read on a worker (`App::playFolderCard` →
`App::startFolderPlayJob` → `App::FolderPlayJob`, polled by `App::pollFolderPlay` once a frame): a local
or vault folder with `scanLocalFolderMedia` (inside the vault the real names are decrypted there, and
only while it is unlocked — a locked vault lists nothing), a share's with `listRemoteFolder`
(`makeFolderLister`; the plan itself is `planPlayFolder`, below). The browser's sort order
is reproduced by `sortFolderMediaEntries` (name / newest / largest, reversed when the browser is) and
the split into the two groups by `folderPlayGroups` (`src/app/folder_media.hpp`, headless-tested: 0 =
name, 1 = newest, 2 = largest, `.webm` with the pictures, non-media files, hidden files and the vault's
`.incoming` downloads left out).

**Reuse, not a second listing.** The picture slideshow takes the worker's list as it is
(`openPicture(..., presetList)`), so it does not list the folder again and a share's folder shows all of
its pictures even though the browser is not in it; a video playlist hands its list to
`noteFolderVideos` through `pendingPlayFolderList_` (the screen picker can take its time: the pending
list travels with `pendingPlayFolderPath_` and is dropped whenever that is). A vault lock cancels a
listing still running, forgets the question and the stored listing keys (below).

#### Movie folders

Downloaded movies often sit in a folder of their own (the movie, a subtitle, an `.nfo`, a poster). Play
Folder counts such a folder as **its one movie**, so a folder with loose movies and a few movie folders
plays as one playlist (previously: the loose files only, and Play Folder on a movie-folder card played
just that movie).

**The rule** (`movieFolderVideo`, `src/app/folder_media.hpp`, headless-tested on the folder's *direct*
files; inside the vault the decrypted names): exactly **one video** (flat or 180° / 360°). Ignored: subtitles, `.nfo` /
`.txt`, audio, hidden files, up to **four pictures** (poster / fanart / cover art) and the **movie's
extras folders** (`Subs/`, `Subtitles/`, `Extras/`, `Featurettes/`, `Behind The Scenes/`, `Sample/`,
`Trailers/`, artwork folders: `movieExtrasFolderName`). **Not** a movie folder: two or more videos, any
`.webm` (a slideshow clip), more than four pictures, or any other subfolder (`Season 1/`, a folder of
movies with one trailer next to them: Play Folder on it looks into those).

| Play Folder on | does |
|---|---|
| a movie-folder **card** | the video playlist of the folder being browsed — its own videos plus the movie of each movie folder, **in the browser's order** (folders first, then files), with the filmstrip — **starting with this movie**. Pictures next to it are not involved. |
| a **parent folder's card** | as before for pictures; the playlist is the movies of its movie folders (in the browser's folder order, as if that folder were shown) and then its own videos. Pictures and videos / movie folders: the same "which one" question. A parent that is itself a movie folder plays as the row above. |
| a movie **file** | the browsed folder's playlist with its movie folders' movies, starting at that file (a folder without subfolders keeps the plain synchronous path). |

How it is worked out (`planPlayFolder`, `resolveMoviePlaylist`, `orderMovieItemsLikeBrowser`; all
headless-tested with a fake lister in `picture_test` and against real SMB / SFTP / WebDAV shares in
`tools/nettest`, group `movies`):

- The browser's rows of the folder are **copied at the click** (`App::browsedFolderRows`, frame thread,
  cheap) when the browser is showing it: the playlist then follows exactly the order on screen, in all six
  sort orders (`copyBrowsedFolderRows` in `folder_media.hpp`, the one copy the App and the net tests
  share). Without them (a Bookmarks view, say) the worker lists the parent itself and sorts the
  folders by their label `name/`, by date, or (Largest) by their movie's size — on the disk only: the
  browser gives a share's or the vault's folder cards no size, so Largest is the name order there.
  The folders are also *looked into* in that order (Name / Date; Largest has no size before the look, so
  the name), so a cap or the deadline leaves out the folders the browser would show last.
- **Chosen folder first.** The folder Play Folder was chosen on is listed before any other and always,
  whatever the cap or the deadline; then the others in the shown order. A **cap** (`kPlayFolderShareDirs`
  = 200 on a share, `kPlayFolderLocalDirs` = 2000 on the disk) and an overall **deadline**
  (`kPlayFolderSeconds` = 20 s) stop the look; the rest is left out and what was found is kept. A cancel
  (a newer Play Folder, the hub closing, a vault lock) ends it between folders and **inside a listing**:
  per entry on SMB, SFTP and local folders, and about once a second while a WebDAV request waits for the
  server. A single listing still running `kPlayFolderGraceSeconds` (5 s) after the deadline is stopped
  the same way (`makeFolderLister`'s `giveUpAt`). Not interruptible: a request libssh or the disk is
  blocked in (SFTP waits for its own timeout, a hung local mount).
- Without media support (`PIXELVR_ENABLE_MEDIA=OFF`) the worker still lists local and vault folders;
  shares are not listed.
- **One SMB connection.** `RemoteFolderLister` (`src/media/media_engine.hpp`) keeps one libsmbclient
  context for all the folders of a job, so listing 200 subfolders is one connect and login, not 200
  (each `listRemoteFolder` call makes its own). SFTP and WebDAV go through `remoteList` as before.
- **Waits behind a notice**, no names: `Looking in N folders on the share...` (the first version plays
  when the whole look is done; a look that starts the chosen movie at once and fills the rest in later is
  not done). A subfolder that cannot be read is simply not a movie folder.
- The log carries counts only (`N movie folders, N folders looked into, N left out`), never a folder or
  file name; the vault lock cancels the job, and a private folder is only listed while it is unlocked
  (vault subfolder *names* are plain on disk, but the movie in them is found by its decrypted name).
- **Stale list fix.** `App::noteFolderVideos` used to keep the screen's old list whenever it already
  held the file, so Play Folder on a movie that an earlier Play Folder (say on its movie-folder card) had
  left a one-item list for kept playing just that one movie. The file Play Folder was chosen on now
  always gets its own list.

### 10.2 Every press counts (the step queue)

The screen-edge arrows, the dock's Prev/Next, the bumpers, the sticks and the D-pad all call
`App::pictureStep`, which only **queues** the direction (`PictureStepQueue`, `src/app/slideshow.hpp`).
`App::pumpPictureSteps` drains the queue once per frame and applies the **sum** in one `step()`:

- three forward presses in the same frame go **three items ahead** and load the last one once;
- opposite presses cancel (no move, no reload);
- a press while a picture is still decoding is not dropped: it moves the index and starts the new load
  (the previous decode is cancelled), which is what makes fast stepping through an SMB folder work.

The other half of the fix is that the frame thread no longer stalls (section 10.4), so the runtime can
deliver the press in the first place. The edge-arrow hot zone now follows where the arrows are drawn
instead of a fixed fraction: on a portrait photo the circle sits well inside the old `u > 0.87` band
(and clicks on it were ignored); the target is at least the outer 16 % of the width (middle 70 % of
the height), and always covers the drawn circle plus 4 % slack.

### 10.3 The thumbnail filmstrip (the "filmstrip")

For a picture slideshow **and** a Play Folder video playlist, a horizontal strip of thumbnails is drawn
directly **above** the dock (in the dock's panel layer, so it appears and hides with the dock). Under
the dock its cells were ~9 cm below the dock's bottom edge, ≈ 34° below the eyes: too low to look at
comfortably. Above the dock they sit ≈ 20° below the eyes, in the same down-glance (the numbers are in
section 3.1):

```text
   +--------+ +--------+ +--------+ +--------+ +--------+ +--------+ +--------+
   |        | |        | | thumb  | | thumb  | | thumb  | | thumb  | |        |
   | thumb  | | thumb  | |  10    | | [ 11 ] | |  12    | |  13    | | thumb  |
   |   9    | |   x    | |        | | CURRENT| |        | |        | |  15    |
   +--------+ +--------+ +--------+ +--------+ +--------+ +--------+ +--------+
        ^            ^                    ^
        |            |                    +-- current item: accent rim + glow, centred when possible
        |            +-- a cell with no thumbnail (yet): an icon and the item number
        +-- 7 cells, 19.4 x 10.9 cm each, 20.6 cm pitch (2026-12-21): big VR targets
                       +----------------------------------------------+
                       |  IMG_2048.HEIC   12 / 48   PAUSED · 4032x3024 |
                       |  (Main Menu)  (|)  (|<)  (||)  (>|)  (v)      |   <- the dock (unchanged)
                       +----------------------------------------------+
```

Since 2026-12-21 the strip has **7 cells** (it had 9 of 15 × 8.4 cm after the dock was narrowed to
1.60 m): the same 1.43 m width, each cell 29 % wider, the band 2.5 cm taller (the rows above it follow).
The strip is centred on the dock's X; the return hint, a flank pill's tooltip and the plugin gauge
keep their rows above the dock and move one strip higher while it shows (`dockOverlayY()`), so a cell
never covers them. The scrub bubble's **keyframe preview** does the same: in a Play Folder video
playlist (the case where the strip and the time line both show) it sat exactly on the strip's cells and
was drawn under them; it now rises one strip (`stripRoomY()`) while the strip shows, and the UI layer's
window grows up to it. The dock's own window in the UI layer now grows upward over the strip; it
reaches down only to the dock's screen row.

- **Row model (`src/app/filmstrip.hpp`, `FilmstripRow`, headless-tested)**: the items sit side by side
  in one row, **each as wide as its picture** (a portrait is narrow, a panorama keeps the full width and
  gets lower) with the **same 1.2 cm gap** between any two, so a portrait never sits in a 16:9 slot. An
  item is a 16:9 cell until its thumbnail's shape is known; when one left of the centre changes, the
  row moves under the strip by as much, so the centred item stays put. The strip is a fixed window
  (7 × 20.6 cm − the gap = 1.43 m, or the whole row centred when it is shorter) at a continuous scroll position;
  only the items in view and 30 cm beyond each edge are built and handed over (≤ 36), so 600 items cost
  the same as 7. An item crossing an edge is **cut there** (box narrowed, the thumbnail's u range cut),
  never popped in or out, and the ones about to come in already have their thumbnails.
- **Following and the "back to the current one" button**: at the start the strip follows the item on
  the screen: each step or automatic advance glides it to the centre (~0.25 s; a jump of more than 3 m,
  e.g. to the other end of a long folder, is simply there). Once the user moves the strip (drag or
  stick) it **stays where it was put**, also while the slideshow goes on; a round button (Recenter
  icon) then shows just right of the strip and brings the current item back to the centre and follows
  it again. A strip that was hidden meanwhile (dock dismissed, hub open) appears in its place without
  a glide.
- **Interaction**: point at an item and pull the trigger (or press `A` on it) to show it. While the laser
  rests on the strip the stick slides it about two cells per push (elsewhere the stick still steps
  Prev/Next, as documented in 3.3). Pressing and dragging sideways with the trigger moves it with the
  hand (no snapping to cells); a press that does not move counts as a selection on release. The strip
  takes the press before the screen grab / dock underneath it.
- **Thumbnails (`ThumbnailCache`, same rules)**: local and vault items are requested normally; a
  network item only with the size and date from the browser's listing (never an unkeyed network read),
  one network read at a time, nothing while a network video lacks its cushion, visible cells first. A
  folder played from its own card inside a share has no browser listing of *that* folder (the browser
  shows its parent), so the strip takes the size and date from the Play Folder listing the slideshow
  was started with (`PlayFolderPlan::keys`, kept per path in `folderPlayThumbKeys_` for the strip, a vault
  lock clears them): those cells get their thumbnails like a local folder's. The same keys carry the
  movies of **movie folders** on a share: they lie in folders the browser never listed. At
  most **two new thumbnails are uploaded per frame**, and the 384×216 RGBA uploads are the cache's
  small ones, not a picture-sized texture, so the strip never stalls the view. A cell without a
  thumbnail shows a Play icon (clip) or Files icon (picture) and its **item number**, so a long
  folder's strip still reads as a position.
- **The `12 / 48` counter stays** in the dock's top groove (section 3.1); the strip is an addition, not
  a replacement.

### 10.3a Dock pills and the turn buttons (2026-12-14)

- The dock's left pill on a picture screen is **Loop** ("Loop: On / Off", accent rim when on), the same
  place and look as a video's Loop. It is the GIFs & Clips setting (Play Once / Loop, also in Settings ›
  Files & Web): with it on, a GIF or clip in a running slideshow repeats until the interval has passed;
  off, the slideshow moves on after one play. The pill below it is the screen's **volume** (a clip's
  sound), as on a video.
- **Turn left / right** moved from those pills onto the picture itself: two round buttons in its lower
  corners (Rotate icons), shown like the prev / next arrows while the laser is on the screen, only for a
  still picture (a clip cannot be turned).
- The filmstrip's round "back to the current one" button has a tooltip ("Back to the current picture" /
  "... video") in the row above the strip.
- The UI drawn on a screen (title pill, arrows, turn buttons, badge) is part of the screen's own image:
  that image is now at least 1536 texels wide (capped 4096 high), so on a small clip (700x933) or picture
  that UI stays sharp instead of being as blurry as the clip.

### 10.3b The slideshow progress bar (2026-12-14)

- A thin bar with no text just under a picture of a **running** slideshow: a faint track, the elapsed
  part in the accent colour, full when the next picture comes (`SlideshowController::timedProgress()`).
- Only where a timed switch is coming: a still, a one-frame GIF or a looping GIF. Not for a clip or a
  Play Once GIF (they move on at their own end, like videos), not for a single picture, not while paused
  (Play starts the interval at 0 again) or while the headset is off.
- *Settings › Files & Web › Slideshow Progress Bar* (on by default).
- Drawn in the eye pass every frame (`VulkanRenderer::setScreenProgress`), not into the screen's own
  layer image: a bar that moves every frame would re-copy that image each frame. It sits in the screen's
  own space without the width stretch, so its round ends stay round on a portrait or a panorama, and it
  bends with the screen. The dock and the filmstrip (their own layer) can cover it if the screen is placed
  very low.
- **As its own layer (2026-12-21):** with composition layers the bar is a small layer of its own under the
  screen's (`barLayers_`, 4096 texels wide), redrawn only when it moves by a texel. Its thickness
  follows the distance only in steps of a tenth, so a head that sways does not redraw it. The eye pass is the
  fallback. Both use the same size and colours (`progressBarHalfH`, `kProgressTrackA`, `kProgressFillA`).
- **Thinner and calmer (2026-12-23):** 7.2 mm high on a 1.8 m high screen (it was 18, then 11), the track at
  12 % white and the elapsed part at 75 % of the accent colour (16 and 92 before). On a small or far screen it
  gets relatively thicker, up to the 11 mm it had, to stay a little over one display pixel high. Its layer uses
  8 rows, not 16: about one per display pixel, or it would flicker while the head moves
  (`music_shimmer_test --bar <dir>` measures that).

- **Directly under the picture (2026-12-25):** the bar touches the picture's bottom edge (it hung 3.5 cm lower, in
  front of or behind the screens below). In a screen layout with a row below, that row starts under the bar:
  `computeArrangement` keeps `VulkanRenderer::kProgressBarRoom` (11 mm on a 1.8 m high screen, the bar's greatest
  height) free under every slideshow, also on a clip or while paused, so the other screens never move.

### 10.4 Making it measurable: the `PERF:` lines

The periodic `PERF:` line used to be printed only while a video screen was selected. It now prints
whenever **any** screen is open, and picture screens get their own fields on it:

```text
PERF: render 71.9 fps, decode 0.0/0.0 fps | per frame: feed 0.0 ms, frame 28.1 ms, gpu wait 2.0 ms,
draw 12.0 ms | gpu 700 MHz | late 0, clock waits 0 | eye 2160x2160 | gpu n/a | msaa on, mask off |
picture: upload 6.2 ms in 3 loads, list total 4.1 ms, 0 slow frames, worst 31 ms
```

- `upload … in N loads`: time the **frame thread** spent inside `updateWebFrame` (memcpy + mip command
  recording; the GPU wait is gone), and how many loads that was (GIF frames count).
- `list total`: time spent in `collectFolderMedia` on the frame thread when a picture opened. A share's
  folder is the browser's already-sorted listing (in memory, no I/O); a local folder the browser is not
  showing is scanned by a worker instead (no frame-thread cost). A frame-thread listing over 20 ms also
  logs its own line.
- **Every frame over 50 ms logs one line**, with the step that took it:

```text
PERF: slow frame 1348.9 ms (upload 310.0 ms in 1, folder list 12.0 ms, feed 1.0 ms, draw 900.0 ms)
PERF: picture shown after 10000 ms (frame-thread upload 6.0 ms, 2560x1920)
PERF: clip opened after 2400 ms (background engine open)
PERF: folder list 41.0 ms (614 items, frame thread)
```

The last three separate the **frame-thread** cost (what used to blur the view) from the **background**
cost (network + decode), so a slow SMB picture shows as a long "shown after" with a tiny upload.

The filmstrip's cell thumbnails follow the same rule: each cell owns its command buffer, fence and
staging buffer, the copy is *submitted* and not waited for, and a cell whose previous copy is still
running is simply retried on a later frame — so a slide advance, a scroll or a strip filling in never
stalls the frame thread. A cell released while its copy runs is freed by the reaper once that fence
signals and no view submission is drawing it.

### 10.5 When the frame loop stops: the stall watchdog

The freeze described in 6.4 (a slideshow stepping from one `.webm` to the next) left the log with a
gap: the frame loop's heartbeat stopped and nothing said where it was, because the frame thread was
inside a call (a decoder close, a driver ioctl) that no other thread can look at. `StallWatchdog`
(`src/util/stall_watchdog.hpp`) exists for that class of hang:

- the frame loop calls `beat()` once a frame: one relaxed increment (plus, once, the thread's own id).
  **No cost when frames come**;
- a thread of its own looks at the counter every 250 ms. When it has not moved for **2 s**, it logs

  ```text
  WARN Watchdog: frame loop stalled for 2013 ms (no heartbeat): the frame thread's own stack follows
  Watchdog: frame-thread stack (stalled; symbols and addresses only)
  pixelvr(fakeFrameLoopStep+0x…) [0x…]
  …
  ```

  once per stall, and makes the **frame thread** fill its own stack: `pthread_kill()` with a real-time
  signal (`SIGRTMIN + 6`) whose handler calls only `backtrace()` into a fixed buffer (no allocation, no
  formatting, no locks). The watchdog thread, in ordinary context, then writes the head line and runs
  `backtrace_symbols_fd()` on those frames. That call takes `dladdr`'s dynamic-loader lock, so it must
  never run inside the handler: a signal landing while the frame thread was inside `malloc`/`dlopen`
  could deadlock there and turn a slow frame into a permanent freeze. `backtrace()` is primed at
  `start()`; it is the one handler call POSIX does not list as async-signal-safe (the unwinder may
  allocate on first use in a thread), and symbolising inside the handler would be strictly worse. The
  stack is the stalled thread's own, and only function names and addresses are written — never a file
  name, a path, a title or a vault item. It goes to the log's own descriptor (stderr, fd 2). If the
  signalled thread cannot run its handler at all (an uninterruptible driver call), the watchdog says so
  instead, and that is itself the useful fact;
- when the heartbeat moves again it logs `Watchdog: frame loop running again: stall over after N ms`;
- it is **idle while nobody wears the headset**: the runtime may withhold frames then while the session
  still runs (that is the state the headset-removal watchdog handles by pausing from its own thread), so
  an empty frame loop is not a stall. The headset-removal watchdog thread (which keeps running then)
  sets that idle state; the frame loop itself could not report its own absence.

`App::run()` starts it next to the existing watchdog and **stops it the moment the frame loop ends**,
before the shutdown (which may wait on a driver, a running download or `smbclient` and must not be
dumped as a stalled frame loop). `picture_test` blocks a fake frame loop and checks that the stall is
reported once, that the blocked function's name is in the dump and that "stall over" follows; a second
run with frames coming checks that no stall is reported at all.
