# Picture Viewer Design (PV1)

This document specifies the design of the Picture Viewer for Pixel VR Player (GitHub Discussion #4, TODO item PV1).

---

## 1. Goals & Scope

- **A picture is a screen like any other**: picture files open onto any of the three multi-screen slots (`screens_[0..2]`), participate in screen move/resize/curve, Arrange presets, `"Play on which screen?"` spatial picker, cinema Ambilight glow, frosted-glass UI backdrops, and close/replace flows.
- **Whole-folder browsing & slideshow**: opening a picture builds an ordered list of all pictures in that folder (matching the file browser's current `sortMode` and `sortReversed`) so the user can step backward/forward or run a timed slideshow. Folder listing is factored into a shared helper (`collectFolderMedia`) reused by `App::buildMusicQueue` and `App::noteFolderVideos`.
- **Formats & sources**: JPEG (`.jpg`, `.jpeg`), PNG (`.png`), GIF (`.gif`, static and animated), WebP (`.webp`), AVIF (`.avif`), and HEIC/HEIF (`.heic`, `.heif`, including multi-tile iPhone grid images), across local folders, encrypted vault files (`.pvrv`), and network shares (`smb://`, `sftp://`, `dav://`, `davs://`).
- **WebM clips in the slideshow**: a `.webm` in a picture folder is part of the slideshow and behaves like an animated GIF (section 6.4). It is played through the video path, not decoded into frames; opened on its own it stays a normal video.
- **Orientation**: automatic EXIF / container orientation (`1..8`, plus ISOBMFF `irot`/`imir`) applied on decode, plus 90° CCW / CW rotate controls remembered per file for the session.
- **180° / 360° equirectangular photos**: detected via GPano XMP metadata, spherical packet side-data, or explicit VR filename tokens, and rendered through the existing sphere shader path (`sphere.vert` + `video_sphere.frag`).
- **Thumbnails & browser integration**: image files appear as playable items in the file browser with `PHOTO` / `GIF` / `VR360` / `VR180` badges and EXIF-oriented `ThumbnailCache` card previews under existing network and privacy rules.
- **Out of scope for PV1**: 3D side-by-side / top-bottom photos (pictures default to `Mono`; manual format override remains available via Format) and background music during a slideshow (deferred to the music player rework).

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
3. **The frame thread never waits (PV2)**: a picture frame is handed to the renderer (`requestPictureFrame`) and uploaded over the following frames:
   - the pixels stay in the decoder's `DecodedPicture` (`shared_ptr<const void>` owner), nothing is copied on the frame thread at hand-off;
   - a persistent, grow-only host-visible staging buffer per slot takes the RGBA in chunks of 4 MiB per frame (a 12 MB 2048 px photo: ~3 frames, about 1–2 ms each);
   - the GPU copy (with the full mip chain) is submitted with its own command buffer and fence and **polled**, never waited on; the previous picture keeps being drawn meanwhile;
   - the new image (`createWebImage`) is built beside the one on screen with its own descriptor set; when the fence signals it is swapped in (the old image and set are retired and freed some frames later, `collectRetiredTextures`), so neither `vkDeviceWaitIdle` nor a descriptor-set rewrite of an in-use set is needed;
   - when the new frame has the **same size** as the one on screen (a camera folder, GIF frames) the existing image is copied into in place — no image rebuild at all;
   - `releasePictureTexture` / `setPictureSlot(false)` retire the texture a few frames later instead of idling the device. The aspect change is immediate when the new picture is swapped in; a 0.22 s fade is a possible follow-up.

---

## 3. Dock Layout & Controls for Picture Screens

### 3.1 Picture Dock Layout (ASCII)

When the selected screen is a picture screen (`renderer_.setPictureDock(...)`), the floating cinema dock keeps its exact spatial envelope (`1.84 m × 0.46 m`, plus the multi-screen row when 2+ screens are open) so muscle memory and target sizes match video playback, while replacing the timeline scrubber and audio controls with picture-specific controls:

```text
+----------------------------------------------------------------------------------+
|  IMG_2048.HEIC                       12 / 48                   4032 x 3024 · 90° |
+----------------------------------------------------------------------------------+
|  +---------------+                                            +---------------+  |
|  |   Main Menu   |       +----------------------------+       |    2D Flat    |  |
|  +---------------+       |           ( || )           |       +---------------+  |
|  +---------------+       |  ( [] )  ( |< )  ( >| ) (v)|       +---------------+  |
|  |  Rotate Left  |       |   Stop    Prev    Next Hide|       |   Every 5 s   |  |
|  +---------------+       +----------------------------+       +---------------+  |
|  +---------------+                                            +---------------+  |
|  | Rotate Right  |                                            |  Curve: Flat  |  |
|  +---------------+                                            +---------------+  |
| - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - -|
|  [ Screen 1 ]             (Vol)   (Lock)   (123)   (Grid)   ( X )   [multi-only] |
+----------------------------------------------------------------------------------+
|  +------+  +----+ +----+ +----+ +----+ +----+ +----+ +----+                      |
|  |12/48 |  |    | |    | |####| |    | |    | |    | |    |   (filmstrip row)    |
|  +------+  +----+ +----+ +----+ +----+ +----+ +----+ +----+                      |
+----------------------------------------------------------------------------------+
```

**Filmstrip row (PV3)**: when the selected screen is a picture slideshow or a Play Folder playlist, a second
glass row as wide as the dock hangs under it (`kStripGap` 2.4 cm below the dock, `kStripHalfH` 9.2 cm), and
moves with it (hidden when the dock is hidden). It holds:

- a **counter pill** at its left end (`12 / 48`, the same number as the dock's groove: the dock keeps it too);
- up to **seven 19.6 × 11.0 cm thumbnails** (16:9, 0.5 cm larger for the current item), pitch 20.5 cm:
  the current item centred whenever the folder's ends allow it (`filmstripWindow`), an accent rim around it,
  a brighter rim under the laser. Only the seven visible ones exist as textures (`stripThumbs_`); a folder of
  600+ photos costs the same as a folder of 7.
- **Selection**: a trigger (or A) on a thumbnail shows that item at once — a picture jumps its index (a lone
  press decodes at once; presses that interrupt a decode settle 120 ms so a burst costs one decode), a
  playlist video opens on the same screen with the playlist intact.
- **Sliding**: the stick's left/right steps move the selection and the window follows; holding the trigger and
  moving the beam across thumbnails slides the window without moving the selection (release selects nothing).
- **Thumbnails**: `ThumbnailCache` (local, vault, network) with `highPriority` for the visible ones; network
  thumbnails go through `requestRemote`, so the one-network-read-at-a-time rule, the pause while a network
  video plays, and the visible-first order still hold. Nothing is asked for a folder with one item.
- **VR ergonomics**: bigger than the dock's 7.2 cm pills, never over the picture (it hangs below the screen,
  under the dock), and it disappears with the dock (Y / Hide UI).

**VR Ergonomics**:
- **No seek bar**: clicking/dragging the top info groove does not scrub; instead it shows the current filename on the left (elided cleanly), a large bold **`12 / 48`** counter in the centre (using the heading font), and image metadata on the right (`3840×2160`, `GIF · 24f`, `90°`/`180°`/`270°` when rotated, `CLIP · 4.2 s` for a `.webm` slide, or `Loading…`).
- **Generous laser targets**: every flank pill is `37–42 cm × 7.2 cm` in panel space; the centre Play/Pause hero button is `15.2 cm` diameter and Prev/Next are `10.0 cm` round buttons (`UiShape::SkipBack` / `UiShape::SkipFwd`, without the `"10"` second label).
- **On-screen edge arrows**: when a folder has 2 or more pictures, pointing near the left or right edge of a flat picture screen also reveals the existing translucent `<` / `>` screen-overlay arrows (`setScreenNav`), allowing quick effortless clicking directly on the photo edge without looking down at the dock.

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
| Left row 2 | `RotateLeft` | `"Rotate Left"` + CCW icon | Rotate current picture 90° counter-clockwise (saved for this file for the session) |
| Left row 3 | `RotateRight` | `"Rotate Right"` + CW icon | Rotate current picture 90° clockwise (saved for this file for the session) |
| Right row 1 | `FormatToggle` | `"2D Flat"` (disabled) | Not active yet: pictures always show flat (see 8) |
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

---

## 4. Slideshow Settings (`src/ui/settings_menu.*`)

`VulkanRenderer` caps non-compact Settings pages at 12 visible cards (`hub::settingsMaxVisible`). Because `Playback & Tracks` already contains 11 cards, adding two rows there would exceed 12 and clip `Detailed Logs`. `Files & Web` currently has only 4 cards (`Download Folder`, `List View Columns`, `Shortcuts`, `Private Browsing`), so the two picture slideshow settings are placed in **`Settings > Files & Web`** (bringing that page to 6 spacious cards):

| Section | Setting ID | Row Label | Control Type & Options | Default | Note Text | `settings.conf` Key & Values |
|---|---|---|---|---|---|---|
| `Files & Web` | `slideshow_interval` | `Slideshow Interval` | Segmented: `3 s` \| `5 s` \| `10 s` \| `20 s` | `5 s` (index `1`) | `"Time each picture stays on screen while a slideshow is playing."` | `slideshow_interval=5` (`3`, `5`, `10`, `20`) |
| `Files & Web` | `slideshow_gif_loop` | `GIFs & Clips` | Segmented: `Play Once` \| `Loop` | `Play Once` (`false`) | `"In a running slideshow: advance after one full GIF or .webm play, or loop until the slideshow interval has passed. A paused slideshow keeps both playing (a clip silently) but never advances."` | `slideshow_gif_loop=0` (`0` = Play Once, `1` = Loop) |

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
   - **`App::openPicture` / `App::openVideoPlaylist`**: do the same listing **on a worker thread** (`startFolderMediaScan(const FolderMediaJob)`): the file browser's entries are copied on the frame thread (a few hundred short strings) and the worker reads only that copy (or scans the disk for a path the browser is not showing). The screen starts with the opened file alone and gets the folder — its arrows, counter and filmstrip — when the list arrives (`pictureFolderListed`, `ScreenState::videoPlaylistJob`). No frame ever waits on a directory listing.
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

All 8 EXIF orientations (`1` = normal, `2` = flip H, `3` = 180°, `4` = flip V, `5` = transpose, `6` = 90° CW, `7` = transverse, `8` = 270° CW) are composed with the user's per-file extra CW quarter-turns (`0, 1, 2, 3` stored in `std::unordered_map<std::string, int> pictureRotations_` for the current session and wiped for vault paths on vault lock) into a single cache-friendly pixel pass on the worker thread. Rotating an already-loaded still picture in-place rotates the decoded RGBA buffer(s) by 90° without re-downloading over the network.

### 6.3 Memory & Texture Size Limits

| Content Kind | Max Decoded Dimensions | Peak CPU / GPU RGBA Memory | Policy |
|---|---|---|---|
| **Flat still photo** | Fit within **`2048 × 2048`**, and when downscaled, rounded down to multiples of **8** (`PictureDecodeOptions::sizeQuantum`; a picture shown at its own size keeps it exactly; never upscaled) | ≤ 16 MiB GPU texture (+ mip chain) | A screen shows ~2000 px across, so a 4096 px photo is decoded at half resolution with FFmpeg's `lowres` path where it applies and `swscale` (`SWS_AREA` when shrinking >2×, `SWS_BICUBIC` otherwise): 1/4 the pixels of the old 4096 cap, 12 MB instead of 50 MB. The size quantisation makes a camera folder decode to one texture size, so the upload reuses the image. |
| **180° / 360° still photo** (a VR file-name token: `vr360`, `vr180`, …) | Fit within **`4096 × 4096`** | ≤ 64 MiB GPU texture | The immersive view is the next step (section 8); the larger cap keeps the sharpness such a photo is meant to have. (A picture's other metadata can still mark it VR; the name rule decides the decode size.) |
| **Animated GIF** | Fit within **`2048 × 2048`**, dynamically reduced if needed to stay within **`128 MiB`** total RGBA across up to **`240` frames** | ≤ 128 MiB CPU frame buffer + 1 GPU slot texture | Frame delays `<= 10 ms` (0 or 1 GIF centisecond) follow browser convention and become **`100 ms`**; delays `>= 20 ms` are honoured as-is. If a GIF has >240 frames, frames beyond 240 are capped cleanly with a debug log rather than exhausting RAM. |
| **Prefetch** | 1 decoded next-slide entry (stills only, ≤ 64 MiB) | ≤ 64 MiB | Optional single-item lookahead only when slideshow is playing locally (never prefetch over SMB while another stream is active). |
| **`.webm` clip** | The clip's own size (the video slot's textures: one NV12 frame, or a hardware DMA-BUF import) | ~a video frame, not a frame sequence | Played through the **video path** (6.4): no RGBA frame decode, so the GIF caps above do not apply to it. |

### 6.4 WebM clips in the Slideshow

Folders downloaded from the web often mix animated GIFs with short `.webm` clips. Such a clip is part of
the folder's slideshow, in the folder's order, and behaves like an animated GIF — but it is **not**
decoded into frames.

**Decision: the video path.** A slideshow clip plays on the picture screen's own `MediaEngine`, exactly as
a video would on that screen: hardware decode on the headset (V4L2-M2M / DMA-BUF like a video), the
screen shows the video frame, and the clip's audio comes out as it would for a video. The picture dock,
`i / N` counter, screen title and Prev/Next/Play-Pause stay the picture ones. The reason for not decoding
frames like a GIF: the GIF caps (2048 px, 240 frames, 128 MiB) exist because a GIF is held in RAM as RGBA
frames; web clips are routinely longer than 240 frames (12 s at 25 fps is 300), so a frame-decoded clip
would be truncated or huge, while the video path streams it with one frame of memory and the hardware
decoder the player already uses.

**What is a slideshow clip.** `isWebClipFile(name)` = `.webm` (in `src/util/media_files.hpp`). Only
`.webm` joins the slideshow (`FolderMediaKind::PicturesAndClips`); a `.webm` opened from the browser on
its own stays a normal video (`loadMedia` never routes it through `openPicture`).

**Playing it (`src/app/app_picture.cpp`).**
- `startPictureLoad` sees the slide is a clip and calls `startPictureClip`: the engine opens on
  `picClipThread` (never on the frame thread; an SMB connect may take seconds) and the still that was on
  the screen stays visible until the clip's first frame arrives. On that frame the picture texture is
  released (`VulkanRenderer::releasePictureTexture`) and the video shows; `pictureAspect` then reports the
  clip's shape (the screen takes the video's aspect, as for a still).
- Frames are fed each frame like a video (`latestFrame` / `latestDrmFrame` → `updateVideoTexture` /
  `updateVideoDmabuf`), with the same seek/release handshake.
- One engine per screen: a step or a close while an open is still inside a network call aborts it and
  reaps it when it returns (`reapPictureClipOpen`); a following slide waits for it (`picClipPendingPath`),
  and a video load for the same screen waits too (`deferredAfterClipOpen`, started by `pollMediaOpens`).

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
- **Paused slideshow**: the clip keeps playing and loops, exactly like an animated GIF (a paused
  slideshow has always kept GIFs looping): the play-pause button stops the slideshow's advance, not the
  animation the user is looking at. It is **silent** while paused (a paused picture screen plays no
  sound) and never advances the slideshow; stepping moves on. With the slideshow running, the two rules
  above apply (Play Once moves on at the clip's end, Loop at the first end after the interval).
- Stepping (dock, bumpers, sticks, edge arrows), `i / N` and wrap-around treat pictures, GIFs and clips
  alike; any step resets the timing and stops the clip.

**Audio.** A clip's audio follows the screen's own `ScreenState::volume` / `muted` exactly like a video's
(applied by the frame loop): a muted screen stays silent, and multi-screen `Audio follow` mutes the
screens that are not selected. Nothing is heard while the slideshow is **paused** (a clip then animates
silently, like the GIF it stands in for) or before a clip's first frame is on screen: sound only comes
with a running slideshow, i.e. after the user pressed Play. The picture dock has no volume pill of its
own (that place is "Rotate Right"), so a picture screen's sound is controlled by `Audio follow`, by the
mute action if it is bound, or by the system volume. A clip that is skipped or fails makes no sound.

**Headset removed.** With *Settings › Display & Cinema › Pause When Headset Is Removed* on (the
default), a playing clip pauses with its sound (the screen keeps the frame) and the slideshow's advance
holds; it plays on when the headset is worn again. A video behaves as before (it stays paused until the
user resumes it). With the setting off, a clip keeps playing and the slideshow keeps advancing like a
video would.

**Network, vault and logs.** A clip on a share opens through `MediaEngine`'s usual network path (its own
connection, counted in `netplay` so thumbnail work yields), is never prefetched (no lookahead for a clip),
and a network failure opening one pauses the slideshow with `"Network error loading clip"` instead of
failing through the whole share; a corrupt local clip is skipped like an unreadable picture. Vault
clips (`.pvrv`) open like vault videos (the vault must be unlocked; locking closes the screen); every log
line goes through `log::shown` / `VaultManager::forLog`, and the engine's own FFmpeg logging is already
path-redacted.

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
  - `performVaultLock()` immediately closes any picture screen whose current path or folder playlist contains a vault path, wipes vault keys from `pictureRotations_`, and clears browser card thumbnails.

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
  - Preserves all existing concurrency, network, and vault invariants: 2 local worker threads, 1 network worker serialized via `netDecodeBegin()` / `netDecodeEnd()`, paused whenever `netplay::busy()` or an SMB media stream is active, encrypted `.pvrt` disk cache for vault thumbnails, and `log::shown(...)` redaction everywhere.
- **Browser cards & folder subtitles (`src/ui/browser.cpp`, `src/app/app.cpp`)**:
  - Folder subtitles are unchanged (not done: counting photos).
  - Picture cards omit the `"--"` video duration pill, display dimensions (`"4032×3024"`) once metadata is cached, and carry clear format badges (`PHOTO`, `GIF`, `VR360`, or `VR180`).

---

## 10. "Play Folder" (PV2): an explicit folder choice

The file browser's Options menu (`App::openActionMenu`) gets a **"Play Folder"** row for a focused file that
belongs to a folder-playable group. A / trigger on the card keeps its old meaning.

| Focused file | "Play Folder" plays |
|---|---|
| Picture / GIF | the picture slideshow (`openPicture`): `PicturesAndClips`, this picture first, folders in the browser's `sortMode` / `sortReversed` |
| `.webm` clip | the same slideshow (a clip plays like an animated GIF, section 6.4) |
| Normal (flat) video | a **video playlist** on that screen: the folder's flat videos in the browser's order, this one first; when a video ends the next one starts (`advanceVideoPlaylist`) |
| 180° / 360° video | *not offered*: its folder would jump in and out of the immersive view. Detected by the name tokens (`isVrVideoName`) or the thumbnail probe (`looksImmersive`); the playlist itself also drops VR names (`flatVideoPlaylist`). |

**Opening a single file** with A / trigger is unchanged: a `.webm` or a video plays alone, a picture opens in
its folder (the owner steps through pictures; that stays).

**The video playlist (`ScreenState::videoPlaylist`)**:
- the list is `collectFolderMedia(..., Videos, ...)` on a worker thread (`videoPlaylistJob`), assigned when it
  arrives; only flat videos (`flatVideoPlaylist`);
- at `engine.eof()` of a flat video (`updateStalls`) the next list entry is opened on the same screen with
  `loadMedia(target, slot, false, keepPlaylist=true)`; the list's end says **"Last video in this folder"** and
  stops (no wrap-around, like the bumper stepping's folder end);
- the bumper taps / stick steps keep working (`stepVideo`) and keep the playlist (`keepPlaylist`);
- a plain single-file open (`loadMedia` without `keepPlaylist`), closing the screen, or opening another file
  ends it. VR videos never enter the list.

**Slideshow pause is a state**: the picture dock's centre hero Play/Pause button toggles it, A on the
controller does the same (`curTogglePause`), and the dock's info groove reads **"Slideshow paused"** for as
long as it is paused (the transport icon shows it too). A paused slideshow still loops GIFs / clips silently
and never advances (section 4).

---

## 11. Never drop a step; never wait on the frame thread (PV2)

**Step queue (`pictureStep` / `applyPictureStep`)**:
- every press moves the folder index at once, so `12 / 48` (dock and filmstrip) changes immediately, even while
  a picture is decoding;
- a lone press with nothing decoding starts the new picture at once; a press while a decode runs **cancels**
  that stale job (a network read aborts cleanly at its next step) and arms `picLoadWanted`, and the decode for
  the final index starts after a **120 ms settle** — holding the stick or tapping three times costs one decode,
  not three, and the last one is always what shows;
- presses before the folder listing has arrived (count == 1) accumulate in `picStepPending` and are replayed
  when the list arrives (`pictureFolderListed`), so a press during the first load is never lost;
- a filmstrip click is the same path (`selectFilmstripItem` → `SlideshowController::jumpTo`).

**Frame thread budget & logs** (per frame, on the headset):
- `PERF: picture render … fps, N screen(s), M slides | per frame: opens … ms, pictures … ms, feed … ms,
  frame … ms, view … ms, upload … ms | upload N chunks … ms | decodes N, last … ms, folder list … ms | WxH` —
  every 2 s while only picture screens are open (it used to be written for video screens only). `pictures` is
  `updatePictures` (decode hand-off, fold lists, steps); `upload` is the renderer's texture work; `decodes` /
  `folder list` are the last worker times.
- `Frame: XX ms (opens …, pictures [… update], feed …, render …, upload …) at WxH` — **one line for any frame
  over 50 ms**, so a stall names the step that took it (no file names, no paths).
- `Picture: showing <name> on screen s (WxH, ... ms)` (decode to on-screen hand-off) and
  `Picture: screen s is in a folder of N` (the listing arrived).
