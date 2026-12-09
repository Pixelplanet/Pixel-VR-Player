# Picture Viewer Design (PV1)

This document specifies the design of the Picture Viewer for Pixel VR Player (GitHub Discussion #4, TODO item PV1).

---

## 1. Goals & Scope

- **A picture is a screen like any other**: picture files open onto any of the three multi-screen slots (`screens_[0..2]`), participate in screen move/resize/curve, Arrange presets, `"Play on which screen?"` spatial picker, cinema Ambilight glow, frosted-glass UI backdrops, and close/replace flows.
- **Whole-folder browsing & slideshow**: opening a picture builds an ordered list of all pictures in that folder (matching the file browser's current `sortMode` and `sortReversed`) so the user can step backward/forward or run a timed slideshow. Folder listing is factored into a shared helper (`collectFolderMedia`) reused by `App::buildMusicQueue` and `App::noteFolderVideos`.
- **Formats & sources**: JPEG (`.jpg`, `.jpeg`), PNG (`.png`), GIF (`.gif`, static and animated), WebP (`.webp`), AVIF (`.avif`), and HEIC/HEIF (`.heic`, `.heif`, including multi-tile iPhone grid images), across local folders, encrypted vault files (`.pvrv`), and network shares (`smb://`, `sftp://`, `dav://`, `davs://`).
- **Orientation**: automatic EXIF / container orientation (`1..8`, plus ISOBMFF `irot`/`imir`) applied on decode, plus 90° CCW / CW rotate controls remembered per file for the session.
- **180° / 360° equirectangular photos**: detected via GPano XMP metadata, spherical packet side-data, or explicit VR filename tokens, and rendered through the existing sphere shader path (`sphere.vert` + `video_sphere.frag`).
- **Thumbnails & browser integration**: image files appear as playable items in the file browser with `PHOTO` / `GIF` / `VR360` / `VR180` badges and EXIF-oriented `ThumbnailCache` card previews under existing network and privacy rules.
- **Out of scope for PV1**: 3D side-by-side / top-bottom photos (pictures default to `Mono`; manual format override remains available via Format) and background music during a slideshow (deferred to the music player rework).

---

## 2. Fitting Picture Screens into the Multi-Screen System

### 2.1 `ScreenState` & Lifecycle (`src/app/app.*`)

Each `ScreenState` (`screens_[0..2]`) can hold one active content source at a time: a video/audio `MediaEngine`, a Chromium `WebClient`, or a **picture session** (`PicturePlayer` / picture fields on `ScreenState`):

- Opening a picture on slot `s` detaches any active video or web client on slot `s`, sets `renderer_.setPictureSlot(s, true)`, populates the folder picture list around the chosen path in the browser's current sort order, and starts an asynchronous decode on that slot's background worker.
- Opening a video or web page on slot `s`, calling `closeMedia(s)`, or locking the vault when slot `s` holds a vault path cancels any in-flight decode, clears the picture state, releases `webTex_[s]` and any cross-fade texture, and resets `setPictureSlot(s, false)`.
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
3. **Smooth 0.22 s cross-fade (`picPrevTex_[slot]`)**: When a flat picture slot receives a new still image (not an animated GIF frame tick and not an in-place 90° rotation), the previous GPU image/view/descriptor (`picPrevTex_[slot]`) is retained for `0.22 s` while its CPU staging buffer is freed immediately.
   - If the old and new aspect ratios match within 4%, the copy/eye pass draws `picPrevTex_` at `alpha = 1.0` and blends `webTex_` on top with `alpha = smoothstep(0, 1, t / 0.22)` (`dstAlpha = 1.0` keeps compositor alpha opaque).
   - If the aspect ratio changes (e.g. landscape 3:2 to portrait 9:16), the quad resizes immediately to the new aspect and fades in quickly from opaque black (`alpha = 0.25 + 0.75 * fade`) so the previous photo is never stretched.
   - As soon as `fade >= 1.0` (or on `closeMedia`), `picPrevTex_[slot]` is destroyed.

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
```

**VR Ergonomics**:
- **No seek bar**: clicking/dragging the top info groove does not scrub; instead it shows the current filename on the left (elided cleanly), a large bold **`12 / 48`** counter in the centre (using the heading font), and image metadata on the right (`3840×2160`, `GIF · 24f`, `90°`/`180°`/`270°` when rotated, or `Loading…`).
- **Generous laser targets**: every flank pill is `37–42 cm × 7.2 cm` in panel space; the centre Play/Pause hero button is `15.2 cm` diameter and Prev/Next are `10.0 cm` round buttons (`UiShape::SkipBack` / `UiShape::SkipFwd`, without the `"10"` second label).
- **On-screen edge arrows**: when a folder has 2 or more pictures, pointing near the left or right edge of a flat picture screen also reveals the existing translucent `<` / `>` screen-overlay arrows (`setScreenNav`), allowing quick effortless clicking directly on the photo edge without looking down at the dock.

### 3.2 Dock Buttons

| Dock Region | `CtrlButton` | Label / Icon | Action on Picture Screen |
|---|---|---|---|
| Top bar | *(readout)* | `filename` · **`12 / 48`** · `W×H` | Status & folder position readout (non-interactive) |
| Centre hero | `PlayPause` | Play / Pause icon | Start or pause the slideshow (paused = hold current photo / loop current GIF) |
| Centre left | `SeekBack` | `\|<` (`SkipBack`), tooltip `"Previous"` | Previous picture in folder (wraps from `1` to `N`; resets slideshow timer) |
| Centre right | `SeekFwd` | `>\|` (`SkipFwd`), tooltip `"Next"` | Next picture in folder (wraps from `N` to `1`; resets slideshow timer) |
| Centre far-left | `Stop` | Stop square, tooltip `"Close"` | Close picture screen (and return to file browser if last screen) |
| Centre far-right | `HideHud` | Chevron down, tooltip `"Hide UI"` | Hide floating dock |
| Left row 1 | `Files` | `"Main Menu"` | Open/toggle File Browser hub |
| Left row 2 | `RotateLeft` | `"Rotate Left"` + CCW icon | Rotate current picture 90° counter-clockwise (saved for this file in session; disabled in 180°/360°) |
| Left row 3 | `RotateRight` | `"Rotate Right"` + CW icon | Rotate current picture 90° clockwise (saved for this file in session; disabled in 180°/360°) |
| Right row 1 | `FormatToggle` | `"2D Flat"` / `"VR180"` / `"VR360"` | Open projection format selector for this photo |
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
| `Files & Web` | `slideshow_gif_loop` | `GIFs in Slideshow` | Segmented: `Play Once` \| `Loop` | `Play Once` (`false`) | `"In a running slideshow: advance after one full GIF play, or loop for the slideshow interval. Paused slideshows always loop."` | `slideshow_gif_loop=0` (`0` = Play Once, `1` = Loop) |

**Interaction between settings and pause**:
- **Slideshow paused** (the default when opening a single picture so the user isn't surprised by unexpected movement; pressing Play on the dock or `A` starts the slideshow): stills stay on screen indefinitely and animated GIFs loop continuously at their native frame delays while the user steps manually.
- **Slideshow playing + still picture**: advances to the next picture once `elapsedOnSlide >= intervalSec` (AND the next picture's decode has completed, if prefetched, or triggers decode immediately).
- **Slideshow playing + animated GIF + `Play Once` (default)**: plays every frame of the GIF once from frame `0` to `frameCount - 1`; once the final frame's delay finishes, advances immediately to the next item in the folder (even if the GIF was shorter or longer than `intervalSec`; for a degenerate 1-frame GIF, falls back to `intervalSec`).
- **Slideshow playing + animated GIF + `Loop`**: loops the GIF continuously and advances to the next folder item once `elapsedOnSlide >= intervalSec`.
- **Single-picture folder (`count == 1`)**: Play/Pause remains responsive, GIFs loop continuously, and Prev/Next are no-ops without reloading or flickering.

---

## 5. Shared Folder Listing (`src/app/folder_media.*`)

Today `App::buildMusicQueue` and `App::noteFolderVideos` each inspect `browser_.entries()` or scan `std::filesystem::directory_iterator` with duplicated path-parent and vault-matching logic. We extract a shared module `src/app/folder_media.hpp` / `src/app/folder_media.cpp`:

```cpp
enum class FolderMediaKind { Pictures, Audio, Videos };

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
   - **Picture screen**: calls `collectFolderMedia(path, FolderMediaKind::Pictures, &browser_, &vault_)` to populate the folder playlist and `"i / N"` counter.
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
| WebP | `.webp` | `webp_pipe` / `image2` | `webp` (VP8 / VP8L) | Lossy & lossless still WebP + RIFF `EXIF` / `XMP ` chunks *(note: FFmpeg's built-in `webp` codec does not decode multi-frame `ANIM` WebP; animated WebP fails gracefully with a clear unsupported notice)* |
| AVIF | `.avif` | `mov` (ISOBMFF) | `libdav1d` (`AV_CODEC_ID_AV1`) | Single-item and `AVStreamGroupTileGrid` tiled AVIF; `irot`/`imir` + `Exif` |
| HEIC / HEIF | `.heic`, `.heif` | `mov` (ISOBMFF) | `hevc` | Single-item and multi-tile iPhone grid HEIC (`AVStreamGroupTileGrid`); `irot`/`imir` + `Exif` |

**Tiled HEIC / AVIF (`AVStreamGroupTileGrid`)**:
Modern phone `.heic` photos are stored as a grid of 512×512 HEVC tiles (`fmt->nb_stream_groups` containing `AV_STREAM_GROUP_PARAMS_TILE_GRID`), where `fmt->streams[0]` is only a single corner tile. `PictureDecoder` inspects `fmt->nb_stream_groups` first: when a tile grid is present, it decodes each referenced tile stream, places/scales it onto the `(grid->width × grid->height)` output canvas (respecting `horizontal_offset`, `vertical_offset`, `width`, `height`, and target downscale factor so a 48 MP tiled HEIC does not allocate a full 48 MP RGBA buffer when downscaling to 4096 px!), and applies orientation afterward.

**Remote & Vault I/O**:
- **Local files**: read via custom `AVIOContext` over `FILE*` (no raw path passed to FFmpeg logs).
- **Vault files (`.pvrv`)**: opened via `openVaultFormat` (`src/media/vault_avio.hpp`), passing only `"file" + safe_ext`.
- **Network shares (`smb://`, `sftp://`, `dav://`, `davs://`)**: opened via `openRemoteMedia` (`src/net/remote_fs.hpp`) wrapped in a custom seekable `AVIOContext` (`url = nullptr`), bracketed by `netplay::Guard` while reading so `ThumbnailCache` pauses background network thumbnailing during active picture fetches, and responsive to `cancel` atomic flags so skipping rapidly through an SMB folder aborts stale transfers cleanly.

### 6.2 Orientation (`1..8` + User 90° Steps)

`libavcodec` never rotates pixels during decode, and FFmpeg 7.x's `mov` and `webp` demuxers do not export `AV_FRAME_DATA_DISPLAYMATRIX` for HEIC/AVIF `irot`/`imir`/`Exif` or WebP `EXIF`. `PictureDecoder` therefore combines:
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
| **Flat still photo** | Fit within **`4096 × 4096`** (aspect-preserved, never upscaled) | ≤ 64 MiB GPU texture (+ mip chain) | Downscaled on worker thread via `swscale` (`SWS_AREA` when shrinking >2×, `SWS_BILINEAR` otherwise); staging buffer released after upload or reused per slot. |
| **180° / 360° still photo** (slot 0 immersive) | Fit within **`min(8192, maxImageDimension2D) × 4096`** | ≤ 128 MiB GPU texture | Slot 0 plays alone in sphere mode; higher horizontal limit preserves ~22 px/deg sharpness on 8K 360° panoramas while respecting GPU `maxImageDimension2D`. |
| **Animated GIF** | Fit within **`2048 × 2048`**, dynamically reduced if needed to stay within **`128 MiB`** total RGBA across up to **`240` frames** | ≤ 128 MiB CPU frame buffer + 1 GPU slot texture | Frame delays `<= 10 ms` (0 or 1 GIF centisecond) follow browser convention and become **`100 ms`**; delays `>= 20 ms` are honoured as-is. If a GIF has >240 frames, frames beyond 240 are capped cleanly with a debug log rather than exhausting RAM. |
| **Prefetch** | 1 decoded next-slide entry (stills only, ≤ 64 MiB) | ≤ 64 MiB | Optional single-item lookahead only when slideshow is playing locally (never prefetch over SMB while another stream is active). |

---

## 7. Error Handling & Privacy

- **Unreadable / corrupt file or unsupported sub-format (e.g. animated WebP)**:
  - Never crashes or stalls the render loop.
  - **Opened directly from the browser**: keeps the user informed via a clear status notice (browser error banner or dock hint `"Cannot open picture"`), leaving any existing valid screen intact or closing an empty slot cleanly.
  - **Encountered during an active multi-picture slideshow**: logs a redacted warning (`log::shown`), skips past the bad file to the next readable picture in the folder, and shows a brief dock hint (`"Skipped unreadable picture"`). If *every* file in the folder fails (after trying up to `N` entries once), pauses the slideshow and shows `"Cannot open picture"`.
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

### 8.2 Sphere Rendering Path

`shaders/video_sphere.frag` already takes a single `combinedImageSampler` at `set = 0, binding = 0` — the exact descriptor layout of `textSetLayout_` (`webTex_[0].set`) — and linearizes sRGB textures when `range = {0.0, 1.0, rangeFlag(), 0.0}` and `conversion = {1.0, 1.0, 0.0, 0.0}`!

`VulkanRenderer` therefore builds one lightweight pipeline pair (`picSphereLayout_` + `picSpherePipeline_` + `picSpherePipeline1x_` for single-sampled eye passes) from the existing `"sphere.vert.spv"` and `"video_sphere.frag.spv"` shaders using `textSetLayout_`. When `projectionMode_ != ProjectionMode::Flat` and `pictureSlots_[0]` is active, `sphereVideoPath` binds `picSpherePipeline_` and `webTex_[0].set`. That gives 180°/360° photos the exact proven sphere path with zero shader changes:
- Analytic footprint mipmap filtering (`textureGrad` over `webTex_[0]`'s full mip chain — no horizon aliasing!),
- Recenter yaw & reclined pitch,
- Right-stick pan & tilt + `Reset Horizon` dock button, and
- Grip + stick sphere zoom.

When stepping through a mixed folder containing both flat photos and 360° photos on slot 0 (with no extra screens open), each slide switches cleanly between `Flat` and `Equirect180`/`Equirect360` according to its detected or saved format; if multiple screens are open (`activeScreenCount() > 1`), opening an immersive 180°/360° photo from the browser prompts `"Close other screens for VR photo?"` / opens flat on an extra slot using the same multi-screen rules as VR videos.

---

## 9. File Browser & ThumbnailCache Extensions

- **`src/util/media_files.hpp`**:
  - Adds `isPictureFile(ext)` (`.jpg`, `.jpeg`, `.png`, `.gif`, `.webp`, `.avif`, `.heic`, `.heif`), `isGifFile(ext)` (`.gif`), and `isVideoFile(ext)` (`isPlayableFile && !isAudioOnlyFile && !isPictureFile`).
  - Includes `isPictureFile(ext)` in `isPlayableFile(ext)` so local, vault, and remote (`smb://`, `sftp://`, `dav://`, `davs://`) directory listings include pictures automatically.
- **`src/ui/thumbnail_cache.*`**:
  - Routes `isPictureFile` items in `extractThumbnailAndMeta` through `PictureDecoder::decodeThumbnail` (`384 × 216` card RGBA, center-cropped `cover` fill with EXIF / `irot` / `imir` orientation applied so portrait phone photos are right-side-up on cards!).
  - Sets `MetaInfo`: `width`, `height`, `durationSec = 0.0`, `stereoHint = 0` (never 3D SBS!), and `projectionHint` (`1 = 360°`, `2 = 180°` when GPano XMP / spherical metadata is present).
  - Preserves all existing concurrency, network, and vault invariants: 2 local worker threads, 1 network worker serialized via `netDecodeBegin()` / `netDecodeEnd()`, paused whenever `netplay::busy()` or an SMB media stream is active, encrypted `.pvrt` disk cache for vault thumbnails, and `log::shown(...)` redaction everywhere.
- **Browser cards & folder subtitles (`src/ui/browser.cpp`, `src/app/app.cpp`)**:
  - Folder subtitles count photos alongside videos/tracks (e.g. `"24 photos"` or `"10 items"` when mixed).
  - Picture cards omit the `"--"` video duration pill, display dimensions (`"4032×3024"`) once metadata is cached, and carry clear format badges (`PHOTO`, `GIF`, `VR360`, or `VR180`).
