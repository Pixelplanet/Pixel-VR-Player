# Music Player Rework Proposals (MU1)

This document inventories the current music player in Pixel VR Player, outlines what a standalone VR headset user needs when listening to music, and proposes concrete improvements for the owner to review before implementation begins.

**Rules this design respects:**
- Public OpenXR / OpenVR / Steam APIs only.
- **Vault privacy:** when locked, nothing about the Discreet Media Vault is visible or hinted at (no vault items in Recent, library, queues, or playlists; vault playlists and metadata caches encrypted; nothing about the vault in logs).
- **Private-by-default logs:** no file names, track titles, or network addresses in logs unless *Detailed Logs* is on.
- **No frame-thread stalls:** no disk, network, or decode work on the XR frame thread (`docs/PICTURE_VIEWER.md` sections 10.2–10.4); network scans yield to active media streams.
- **Controls:** any new or changed button mapping or chord **needs the owner's approval** (marked explicitly in section 5).
- **Clean-room:** no code copied from GPL projects; ideas only.
- **Explicitly out of scope (declined by the owner):** Last.fm / scrobbling, sleep timer, phone remote, bass rumble / haptics to music, and adding YouTube Music (already exists as a web shortcut).

---

## 1. Today

### 1.1 Opening a file & building the queue
- **Supported formats:** `isAudioFile()` (`src/util/media_files.hpp:22-25`) accepts `.mp3`, `.flac`, `.m4a`, `.aac`, `.ogg`, `.oga`, `.opus`, `.wav`, `.wma`, `.alac`, `.aiff`, `.aif`, `.ape`, `.mka`.
- **Playlist extension collision:** `.m3u8` is currently listed inside `isVideoFile()` (`src/util/media_files.hpp:43`) for HLS video streams; `.m3u` and `.pls` are not recognised at all.
- **`~/Music` is hidden:** `Browser::scanLocalInto()` explicitly skips `name == "Music"` when listing `$HOME` (`src/ui/browser.cpp:549-556`), and the spatial Hub rail has no Music tab.
- **Open path:** clicking an audio file calls `App::playFromBrowser()` (`src/app/app.cpp:4421`) -> `App::loadMedia()` (`src/app/app.cpp:441`) -> `MediaEngine::open()` on a worker thread (`src/app/app.cpp:663`). When `findVideoStream()` returns `-1` (attached cover art marked `AV_DISPOSITION_ATTACHED_PIC` is ignored, `src/media/cover_art.cpp:14-29`), `MediaEngine` sets `audioOnly = true` (`src/media/media_engine.cpp:3539-3587`), opens PulseAudio `pa_simple` output (`src/media/media_engine.cpp:3890-3904`), and drives playback from the audio clock (`src/media/media_engine.cpp:3139-3160, 3219`).
- **Whole folder always queued:** in `App::finishLoadMedia()` (`src/app/app.cpp:1108-1114`), opening any audio file directly (`!fromQueue`) calls `App::buildMusicQueue()` (`src/app/app.cpp:1934-1947`). That calls `collectFolderMedia(path, FolderMediaKind::Audio, browser_)` (`src/app/folder_media.cpp:517-609`), which queues every audio row in the browser's current listing (even across folders in Bookmarks) or scans a local directory in natural name order (`naturalLess`, keeping `"2 x"` before `"10 x"`, `src/app/folder_media.cpp:29-51, 571, 597`).
- **Play Folder skips music:** `folderPlayKind()` (`src/util/media_files.hpp:56-61`), `folderPlayGroups()` (`src/app/folder_media.hpp:68-105`), and `App::playFolder()` (`src/app/app_picture.cpp:1203-1237`) handle only `Pictures` and `Videos`. Audio files have no *Play Folder* entry in Options (`src/app/app.cpp:5663-5674`), and *Play Folder* on a music-only folder card shows `"Nothing to play in this folder"` (`src/app/app_picture.cpp:1382-1384`).
- **Queue mechanics:** `MusicQueue` (`src/app/music_queue.{hpp,cpp}`) stores `Track{path, title, artist, duration}`, keeps a shuffled `order_` vector (current track pinned at index `0`, rest shuffled via `std::shuffle`, `src/app/music_queue.cpp:147-156`), cycles Repeat `Off -> All -> One` (`src/app/music_queue.cpp:142-145`), and runs one background `probe_` thread starting near the current track (`src/app/music_queue.cpp:37-56`).
- **Track stepping & EOF:** `App::musicPrevious()` (`src/app/app.cpp:1967-1977`) seeks to `0.0` if `position() > 3.0` s, else steps back; `App::musicNext()` (`src/app/app.cpp:1979-1986`) advances in play order. Auto-advance on EOF runs in the frame loop (`src/app/app.cpp:7417-7424`).

### 1.2 What the music screen draws (& verification of the 2026-11-15 critique)
- **Background frame:** `MediaEngine::open()` decodes embedded cover art (up to 1024 px, `src/media/cover_art.cpp:67-93`), calls `composeAudioCard(..., musicLayout=true)` (`src/media/cover_art.cpp:122-191`) to render a `1280x720` NV12 still frame with blurred/darkened cover backdrop and square cover on the left (`music::kCoverCx = -0.80`, `kCoverCy = 0.25`, `kCoverHalf = 0.48`, `src/media/cover_art.hpp:16-20`), or a procedural beamed note when no cover exists.
- **On-screen overlay:** `VulkanRenderer::recordView()` (`src/gfx/vulkan_renderer.cpp:8087-8207`) draws title, artist, album, 5 round buttons (Shuffle, Prev, Play/Pause, Next, Repeat + `"1"` badge, `musicui::kButtonX`, `src/gfx/vulkan_renderer.cpp:918-932`), and the right-hand queue panel (`kPanel`, `kMusicRows = 9`, `kRowH = 0.150f`, `src/gfx/vulkan_renderer.hpp:307`) with track count + total duration and `drawScrollbar()`.
- **No compositor layer:** `musicViews_[slot].active` forces `screenLayerLive_[slot] = false` (`src/gfx/vulkan_renderer.cpp:7999`), so music screens render only in the eye pass rather than on crisp OpenXR quad/cylinder layers.
- **Status of the 2026-11-15 UI critique against today's code:**
  - *Already fixed in code:* Text sizes were doubled via `kMusicK = 2.0f` (`src/gfx/vulkan_renderer.cpp:8165-8202`), giving `0.076` title, `0.068` artist, `0.060` album & row title, `0.052` duration & queue info, `0.044` row artist & track number, and `kRowH = 0.150f` (matching the critique's proposal); scrollbar uses unified `drawScrollbar()` (`vulkan_renderer.cpp:7752, 8123`); buttons share the dock's accent Play + glass secondary styling (`vulkan_renderer.cpp:8131-8142`); cursor hover grow (`vulkan_renderer.cpp:6016`) and hover haptics (`src/app/app.cpp:8448-8464`) exist (though hovering empty queue background `kMusicList` also triggers a haptic tick); broken tracks show `"Skipped <name>: <why>"` for 5 s (`src/app/app.cpp:866-874, 922-926`) or `"None of the tracks here can be played: <why>"` if all fail (`src/app/app.cpp:879-883`).
  - *Still unfixed:* `MusicView` text ignores the *Text Size* setting (`uiTextScale_` is not applied at `vulkan_renderer.cpp:8165-8168`); two transports (on-screen + dock) are shown at once with conflicting meanings; dock `SeekBack` / `SeekFwd` still seek ±10 s (C4).

### 1.3 Dock & controller behaviour on a music screen
- **Dock (`src/app/app.cpp:7332-7336, 9723-9836, 10220-10304`; `src/gfx/vulkan_renderer.cpp:8494-8514, 8891-8935, 15805-15836`):** `SeekBack`/`SeekFwd` display `"10"` and seek ±10 s (`app.cpp:9745-9750`); the left `Loop` pill (`CtrlButton::Recenter`) is hidden/no-op for `audioOnly` (`app.cpp:7333-7336, 9732`); `FormatToggle` remains enabled and opens the 3D/VR Format menu (`app.cpp:9758, 10299`), which makes no sense for audio; `AudioToggle` displays `"Tracks"` (disabled unless >1 audio stream); `ScreenToggle` cycles curvature; Volume and timeline scrub work.
- **Controllers (`src/app/app.cpp:7137-7174, 9674-9682, 9878-9888, 10004-10045`; `src/ui/button_labels.cpp:48-58, 166-175`):** `A` = play/pause; **Bumpers** (`Previous`/`Next`) = previous/next track (so `flatShiftOk` is false at `app.cpp:9882`, disabling Bumper+Stick screen resizing); **D-pad Left/Right** = ±10 s; **D-pad Up/Down** = volume; **Right stick** = scrub / screen distance (and scrolls the queue while pointing at the queue panel, `app.cpp:7164-7172`); **Left stick** = ±30 s / screen distance; single-screen trigger-drag to move the screen is blocked (`app.cpp:9680`).

### 1.4 Metadata, network shares, vault, multi-screen & persistence
- **Metadata read:** `readAudioTags()` (`src/media/cover_art.cpp:95-110`) reads only `title`, `artist` (fallback `album_artist`), `album`, and `duration`. Track/disc numbers, year, genre, sample rate, bit depth, channels, bitrate, folder artwork (`cover.jpg`), ReplayGain, ratings, and lyrics (embedded or `.lrc`) are not read.
- **Network shares (`smb://`, `sftp://`, `dav://`, `davs://`):** Playback streams through `MediaEngine` with `netplay` throttling (`src/media/media_engine.cpp:875-967, 3295-3310`). However, `MusicQueue::set()` skips every non-local path (`if (paths[i][0] != '/') continue;`, `src/app/music_queue.cpp:46`), so remote queue rows show raw filenames with no artist or duration — not even for the currently playing track (whose `MediaEngine::audioTags()` are never written back into `MusicQueue`). Remote folder mosaics also skip audio files (`src/ui/thumbnail_cache.cpp:2470`), and a network drop mid-queue makes `finishLoadMedia()` fail-skip through the whole queue (`src/app/app.cpp:861-874`) instead of pausing.
- **Vault (`.pvrv`):** `MediaEngine` opens `.pvrv` via `openVaultFormat` (`src/media/media_engine.cpp:3285`), and `performVaultLock()` immediately closes vault screens (`src/app/app.cpp:2608-2610`). **Bug:** `buildMusicQueue()` passes raw encrypted `.pvrv` disk paths into `MusicQueue`, and `MusicQueue`'s probe calls `probeAudioTags()` (`src/media/cover_art.cpp:112-120`) directly with `avformat_open_input()` instead of `openVaultFormat` — so vault queue rows display opaque `.pvrv` IDs with no tags or duration.
- **Multi-screen & headset removal:** Music uses one of the 3 full screen slots (`screens_[0..2]`). With `Audio Follow` ON (`src/app/app.cpp:4115-4118`), selecting a picture slideshow or silent video mutes the music screen. Opening any 180°/360° video closes slots 1–2 (`src/app/app.cpp:494-498`), stopping music. On headset removal (`src/app/app.cpp:270-308, 7671-7679`), music has `screenKind_ == 1` (same as video), so it pauses after 3 s and stays paused when the headset is worn again (unlike slideshow clips, `kind == 3`).
- **Persistence:** `App::rememberPlaybackPosition()` (`src/app/app.cpp:2319`) saves resume position only for audio `>= 20 min` (audiobooks/mixes) in `playback_state.tsv`. Queue, current track, shuffle, repeat, and playlists are lost on close/restart.
- **Minor waste:** `finishLoadMedia()` still runs `letterboxDetector_.request()` on `audioOnly` files (`src/app/app.cpp:1075-1076`).

### 1.5 Real problems today (summary)
1. **(Owner 2026-12-14a)** Opening a single music file queues its whole folder by default, while *Play Folder* ignores music files and music-only folders. `~/Music` is also hidden from `$HOME` in the browser.
2. **(Owner 2026-12-14b)** No playlists, no queue editing, and no **"Add to Playlist"** in a music file's Options menu.
3. **(Owner 2026-12-14c)** Changing track flickers the music screen to black: `loadMedia()` sets `sc.open = false` (`app.cpp:553`) and `renderer_.clearVideo(slot)` (`app.cpp:581-582`), while `updateMusicView()` hides the overlay (`app.cpp:2278`) until the new track finishes opening.
4. **Conflicting transports & dock (C4):** Two transports sit in view; dock `SeekBack`/`SeekFwd` mean ±10 s while the screen buttons and bumpers mean Prev/Next track; `Format` and `Loop` dock pills are mismatched for audio.
5. **Broken Vault & Share queue metadata:** Vault queues show encrypted `.pvrv` filenames (and raw `avformat_open_input` fails on them); network share queues show no tags or durations and fail-skip on network drops.
6. **No background listening:** Music occupies a whole screen slot, gets muted by `Audio Follow` during a slideshow, and is killed by 180°/360° playback.
7. **Legibility & polish gaps:** `MusicView` ignores `uiTextScale_`, renders in-scene instead of on a crisp compositor layer, shows no technical format info or lyrics, and skips folder cover art (`cover.jpg`).

---

## 2. What a VR User Needs

- **Listening alongside another activity:** In VR, nobody stares at a static album cover for an hour. Users listen to music while browsing folders, flipping through a *Play Folder* picture slideshow, or reading web pages — without losing one of their 3 screen slots or having `Audio Follow` mute the music whenever they interact with another screen.
- **Effortless comfort at 2–3 m:** Text must stay large (near subtitle height, scaled with *Text Size*) and crisp (compositor layer). Targets need generous laser hitboxes, minimal text entry (avoid the VR keyboard except when naming a new playlist), and controller-first shortcuts so you can skip or pause without pointing at tiny icons.
- **Headset on / off & battery:** Audio decoding on Snapdragon 8 Gen 3 uses minimal CPU/battery compared to video. Taking the headset off briefly should pause cleanly (and optionally resume when worn again, or stay paused — user choice). Dimming or minimizing the screen saves OLED/LCD glow and visual clutter.
- **Local + NAS scale:** Users keep thousands of tracks on SMB/SFTP/WebDAV shares. Browsing albums/artists/playlists must feel instant via local metadata caching without starving an active audio/video stream or stalling the XR frame thread.
- **Discreet privacy:** Vault audio, vault playlists, and vault metadata caches must leave zero visible clues when the vault is locked and purge immediately on lock.

---

## 3. Proposals

### Must

#### M1 — Single-file open vs Play Folder for music, plus unhide `~/Music`
- **What the user gets:** Opening a single audio file with `A`/Trigger plays just that file (a 1-track queue), matching videos and pictures. Choosing **Options -> Play Folder** on a music file or music folder plays the whole folder in order (natural `"2 x"` before `"10 x"` on disk, or browser sort order). `~/Music` is visible in the browser's Home folder.
- **How it looks / works in VR:**
  - `folderPlayKind()` adds `FolderPlayKind::Audio` (`src/util/media_files.hpp`).
  - *Play Folder* on a music file calls `collectFolderMedia(path, FolderMediaKind::Audio, browser_)` and opens with the full folder queue.
  - *Play Folder* on a folder card populates `FolderPlayGroups::audio`; if the folder holds only music, it plays immediately; if it mixes pictures, videos, and/or music, the existing question dialog adds `"Play Music"` alongside `"Play Pictures & Clips"` / `"Play Videos"`.
  - Remove `"Music"` from the `$HOME` skip list in `src/ui/browser.cpp:554` (keeping dev folders like `devkit-game`, `ffbuild`, etc. hidden).
- **Effort & code areas:** **S.** `src/util/media_files.hpp`, `src/app/folder_media.{hpp,cpp}`, `src/app/app_picture.cpp`, `src/app/app.cpp`, `src/ui/browser.cpp`.
- **Risks:** Users accustomed to auto-queuing a folder when clicking one MP3 will now get one track unless they use *Play Folder* or a playlist. Mitigation: keep *Play Folder* prominent at the top of the Options menu, or add a future setting if requested (see section 7).

#### M2 — Flicker-free track transitions
- **What the user gets:** Stepping to the next/previous track or clicking a row in the queue never flashes black or hides the UI.
- **How it looks / works in VR:**
  - When `fromQueue == true` in `App::loadMedia()` (`src/app/app.cpp:441`), do **not** call `renderer_.clearVideo(slot)` or set `sc.open = false` up front. Keep the current `MediaEngine` (or at least the old cover texture) and `MusicView` visible, marking the requested track row with a subtle loading spinner/state while the next track opens on a worker.
  - Use a staging `MediaEngine` open (similar to `ClipEngineSession` + `ClipEngineReaper` in `src/app/clip_engine.hpp` / `docs/PICTURE_VIEWER.md` 6.4) so retiring the old engine's threads and PulseAudio handle never blocks the XR frame thread, and rapid Next/Prev taps cancel stale opens cleanly.
  - Once the new track opens and posts its `card` frame + tags, swap atomically on the frame thread. Skip `letterboxDetector_.request()` whenever `sc.engine.audioOnly()` (`src/app/app.cpp:1075`).
- **Effort & code areas:** **S–M.** `src/app/app.cpp` (`loadMedia`, `pollMediaOpens`, `finishLoadMedia`, `updateMusicView`), `src/app/clip_engine.hpp` (or shared audio-engine reaper).
- **Risks:** Brief overlap where two `pa_simple` handles exist during swap; mitigated by stopping/closing the old `MediaEngine` audio thread right before starting the new engine's `audioThreadLoop()`, or reusing one output stream (C1).

#### M3 — Fix Vault & Network Share metadata, cover mosaics, and error recovery
- **What the user gets:** Queue rows show proper track titles, artists, and durations for vault tracks (while unlocked) and network shares, without freezing playback or failing through an entire offline share.
- **How it looks / works in VR:**
  - **Vault queues:** Pass decrypted `Entry::label` values alongside `path` into `MusicQueue` (via `FolderMediaList`-style pairs from `collectFolderMedia` / `scanLocalFolderMedia`). In `MusicQueue`'s probe worker, detect `VaultManager::isPrivatePath(p)` and open via `openVaultFormat` (`src/media/vault_avio.hpp`) — never raw `avformat_open_input()`, and abort/clear immediately on `performVaultLock()`.
  - **Playing track sync:** In `App::finishLoadMedia()`, push `sc.engine.audioTags()` back into `MusicQueue::updateTrackTags(curTrack, tags)` so at least the active track always has real tags/duration even before background probing finishes.
  - **Network queue probing:** Replace the `paths[i][0] != '/'` skip (`src/app/music_queue.cpp:46`) with an optional `netplay::Guard`-aware probe using `openRemoteMedia(..., smallReads=true)` (`src/net/remote_fs.hpp`) that runs 1 track at a time and pauses whenever `netplay::busy()` or an active audio/video stream is buffering (reusing cached metadata from S3 when available).
  - **Network error handling:** Mirror Picture Viewer (`docs/PICTURE_VIEWER.md` section 7): if a track on `smb://`/`sftp://`/`dav://` fails to open due to a network/login error, pause the queue with `"Network error loading track"` (or prompt share login) instead of fail-skipping 200 remote tracks.
  - **Remote folder mosaics:** In `src/ui/thumbnail_cache.cpp:2470`, collect audio files as fallback mosaic members when a remote folder has no video/picture files (matching local folders at `thumbnail_cache.cpp:1853-1857`).
- **Effort & code areas:** **M.** `src/app/music_queue.{hpp,cpp}`, `src/media/cover_art.cpp`, `src/app/app.cpp`, `src/ui/thumbnail_cache.cpp`.
- **Risks:** Opening remote files over SFTP/WebDAV just for tags can contend with streaming; yielding to `netplay::busy()` and capping probes to the visible window + next few tracks keeps overhead low until S3's index cache lands.

#### M4 — Unified Music Dock, Text Scale, Compositor Layer & Transport Cleanup (C4)
- **What the user gets:** One coherent control family with sharp, readable text at 2–3 m, and dock `|<` / `>|` buttons that actually switch tracks.
- **How it looks / works in VR:**
  - **Dock changes when a music screen is selected (C4):**
    - `SeekBack` / `SeekFwd` switch icon to `UiShape::SkipBack` / `UiShape::SkipFwd` (without `"10"`), tooltip `"Previous track"` / `"Next track"`, calling `musicPrevious()` / `musicNext()` (`src/app/app.cpp:9745-9750`, `vulkan_renderer.cpp:8494, 8930, 15823`).
    - `Recenter` pill (left middle) shows `"Repeat: Off"` / `"Repeat: All"` / `"Repeat: One"` (accent rim when on, matching Video/Picture `Loop`).
    - `FormatToggle` (right top) becomes `"Shuffle: Off"` / `"Shuffle: On"` (accent rim when on, replacing the disabled/wrong 3D Format menu).
    - `AudioToggle` (right middle) becomes `"View: Queue"` / `"View: Lyrics"` (or `"Minimize"` if S1 is chosen; see section 7).
    - `ScreenToggle` (right bottom) stays `"Curve: ..."`.
  - **Eliminate duplicate transport clutter:** Remove the 5 redundant transport buttons from the music screen itself (leaving Shuffle/Repeat/Prev/Play/Next on the unified dock — **or** keep only a compact play/prev/next cluster if the user hides the dock; see Open Question 1). Keep the timeline scrubber in the dock's groove for seeking within long tracks/mixes.
  - **Crisp text & `uiTextScale_`:** Apply `uiTextScale_` (clamped safely to panel bounds via `drawFit`) to `MusicView` text (`vulkan_renderer.cpp:8165-8168`), fix the empty-list `kMusicList` haptic tick (`app.cpp:8464`), and render `MusicView` into the screen's offscreen swapchain/layer (`screenLayerLive_[slot] = true` in `vulkan_renderer.cpp:7999`) by compositing the cover texture + `MusicView` UI into the compositor layer (only redrawing when state/hover/scroll changes, saving GPU work on static frames!).
- **Effort & code areas:** **M.** `src/app/app.cpp`, `src/gfx/vulkan_renderer.{hpp,cpp}`.
- **Risks:** Redrawing a static compositor layer only on dirty state requires careful invalidation on hover, scroll, track change, and theme/accent changes.

#### M5 — Playlists, Queue Management & "Add to Playlist"
- **What the user gets:** Create, edit, save, and play playlists across local folders, network shares, and the vault; add tracks from the browser's Options menu; reorder or remove tracks in the live queue.
- **How it looks / works in VR:**
  - **Formats:** Support reading & writing **`.m3u` / `.m3u8`** (with `#EXTM3U` and `#EXTINF:<sec>,<artist> - <title>`) and reading **`.pls`**. Disambiguate `.m3u8`: inspect the first 4 KiB on open (or in a quick header sniff) — if `#EXT-X-` (HLS video manifest) is present, treat as video stream; otherwise treat as an audio playlist (`src/util/media_files.hpp:43`). Resolve relative entries inside `.m3u`/`.m3u8`/`.pls` files on disk or shares against the playlist's parent folder/URI.
  - **Where playlists live:**
    - **Public user playlists:** `~/.config/pixelvr/playlists/<safe-name>.m3u8` (portable UTF-8, human-editable). Never allow vault paths inside public playlists (`VaultManager::isPrivatePath` check).
    - **Vault playlists (when unlocked):** Stored encrypted in `<internalVaultDir>/playlists.bin` via `vaultcrypto::encryptBlob` (same pattern as `picture_orientation.bin` in `docs/PICTURE_VIEWER.md` 6.5), storing keyed/internal vault filenames + display titles, wiped from memory immediately on `performVaultLock()`.
    - **Share playlists:** Read-only `.m3u`/`.m3u8`/`.pls` files discovered on SMB/SFTP/WebDAV open directly into the queue (and can be saved as a local playlist copy).
  - **"Add to Playlist" in Options (Owner 2026-12-14b):**
    - On any audio file (or music folder card, adding all tracks in folder) in `App::openFileActions()` (`src/app/app.cpp:5645`): show **"Add to Playlist"**, plus **"Play Next"** and **"Add to Queue"** whenever a music queue is already active.
    - Clicking **"Add to Playlist"** opens an Action Menu listing existing playlists (public only when vault locked; vault playlists tagged with a subtle lock/vault gold badge only while unlocked) plus **"+ New Playlist..."** (opens VR keyboard for the playlist name).
  - **Queue management on the music screen (Euphonica-inspired):**
    - Queue header buttons: **Save Queue** (saves current queue as a playlist), **Consume** toggle (removes finished tracks from the queue as they play), and **Clear** (stops/clears queue or leaves current track).
    - Per-row controls (revealed on row hover/focus to keep rows clean at 2–3 m): large touch-friendly **Up (`^`)**, **Down (`v`)**, and **Remove (`x`)** chips on the right edge of the hovered queue row (aligned with `uitok::kCtlS`).
- **Effort & code areas:** **M–L.** New `src/app/playlist_store.{hpp,cpp}`, `src/app/music_queue.{hpp,cpp}`, `src/app/app.cpp` (`openFileActions`, menu pages), `src/gfx/vulkan_renderer.{hpp,cpp}`, `src/util/media_files.hpp`.
- **Risks:** Playlist entries pointing to moved local files or offline shares can become stale; show `"Skipped <name>: not found"` cleanly (M3) and avoid hanging on offline shares.

---

### Should

#### S1 — Background Music / Mini-Player (Slideshow & Multi-Screen Companion)
- **What the user gets:** Play music in the background while browsing, using the web browser, or watching a *Play Folder* picture slideshow — without losing one of the 3 screen slots or getting muted by `Audio Follow`.
- **How it looks / works in VR:**
  - **Dedicated background audio slot (or "Minimize" toggle):** Add a **Minimize to Background** button on the music screen / dock. Minimizing closes the visual screen slot (releasing the `3.2x1.8 m` quad and allowing a picture slideshow or 3 flat screens to use slots `0..2`), while moving `MusicQueue` + its `MediaEngine` into a lightweight `backgroundMusic_` session on `App`.
  - **Mini-player bar above the dock:** When background music is active and the dock is visible (and no filmstrip occupies that row — or stacked cleanly 12 cm above the filmstrip via `dockOverlayY()`, `docs/PICTURE_VIEWER.md` 3.1), show a sleek `1.10 m × 0.11 m` frosted pill: `[small cover] Track Title · Artist   (|<) (||) (>|) [Expand] [X]`.
  - **Audio Follow & 180°/360° behaviour:**
    - Exempt background music from `App::applyAudioFollow()` (`src/app/app.cpp:4115`) so clicking between a picture slideshow and the browser does not mute your music; only an unmuted playing video/clip ducks or pauses it (configurable: *Pause music when video plays* toggle, default On).
    - Because background music holds no screen slot and no V4L2 hardware video decoder, it can optionally keep playing even when opening a 180°/360° photo or video (if the user chooses not to auto-pause on video).
- **Effort & code areas:** **M.** `src/app/app.{hpp,cpp}`, `src/gfx/vulkan_renderer.{hpp,cpp}`.
- **Risks:** HUD stacking height when both the picture filmstrip (`-0.644 m`) and mini-player are open; solvable by keeping the mini-player compact (`~10 cm` tall) or integrating a quick `"Music"` switch pill into the dock's bottom multi-screen row.

#### S2 — Reworked Now Playing (Format Line, Folder Art, Synced Lyrics, Persistence)
- **What the user gets:** Richer track info like Euphonica — technical format badge, folder `cover.jpg` fallback, scrolling synced `.lrc` lyrics, and remembering shuffle/repeat/last queue across restarts.
- **How it looks / works in VR:**
  - **Format line:** Populate from `AVCodecParameters` / `AVCodecContext` (`media_engine.cpp:3875`): e.g., `FLAC · 16-bit 44.1 kHz · 2 ch · 825 kbps` (derived from `bits_per_raw_sample` / `av_get_bytes_per_sample`, `sample_rate`, `ch_layout.nb_channels`, `bit_rate`). Rendered in `uitok::kTextSecondary` below Album.
  - **Folder artwork fallback:** When `decodeCoverArt()` finds no embedded `ATTACHED_PIC`, check the track's folder (local, vault via decrypted name, or cached browser listing on shares — never blind network probes while streaming) for `cover.jpg`, `cover.png`, `folder.jpg`, `front.jpg` and decode via `picture_decoder` (worker thread).
  - **Synced & unsynced lyrics:**
    - Parse embedded `lyrics` / `USLT` / `LYRICS` tags via `readAudioTags()`, plus sidecar `<track>.lrc` (LRC `[mm:ss.xx]` timestamps) loaded asynchronously on a worker thread (reusing the `SubtitleFinder` / `SubtitleSource` pattern in `src/media/subtitle_sources.cpp`, including vault `.pvrv` and remote shares).
    - Toggle the right-hand panel between **Queue** and **Lyrics**. Synced lyrics highlight the active line in `accentTextCol` at large body/heading scale (`~0.072` screen units) and smoothly auto-scroll to keep the current line centred; clicking a timestamped line seeks to that timestamp!
  - **Persistence:** Store `music_shuffle` and `music_repeat` in `settings.conf`. Optionally save the last non-private queue + track index in `~/.config/pixelvr/music_session.tsv` (never vault items) for one-click *"Resume Last Queue"* in the Music Hub.
- **Effort & code areas:** **M.** `src/media/cover_art.{hpp,cpp}`, `src/media/media_engine.{hpp,cpp}`, `src/app/lyrics.{hpp,cpp}` (new), `src/gfx/vulkan_renderer.{hpp,cpp}`, `src/ui/settings_menu.cpp`.
- **Risks:** Un-synced lyrics or huge text blocks need line-wrapping + clamping so long lines never overflow the right panel.

#### S3 — Hub Music Library Views & Cheap Network-Safe Indexing
- **What the user gets:** A dedicated **Music** view in the Spatial Hub (inspired by Euphonica's sidebar: **Playlists · Albums · Artists · Folders · Recent**) to browse by album/artist/playlist instead of hunting through raw file directories.
- **How it looks / works in VR:**
  - **Hub integration:** Instead of squeezing Euphonica's 3-column desktop window onto a floating panel, split library browsing into the existing `1.80 × 1.12 m` Spatial Hub (`Music` tab in the left rail or top shortcut under `Files`), using the Hub's existing card grid + list layout and leaving the `3.2 × 1.8 m` screen for Now Playing + Queue/Lyrics.
  - **Cheap scanning & caching (safe for large NAS shares):**
    - Never auto-walk entire SMB/SFTP/WebDAV shares! Users explicitly mark local folders (default `~/Music`) or share folders (*Options -> Add to Music Library*) to index.
    - Incremental background `MusicIndex` worker: checks `(path, size, mtime)` against `~/.cache/pixelvr/music_index.tsv` (and encrypted `<internalVaultDir>/music_index.bin` when vault is unlocked). Only new or modified files are opened, reading **container headers only** (`avformat_open_input` — no audio packet decode).
    - **Network throttling:** Runs on 1 serialized network worker sharing `ThumbnailCache`'s `netDecodeBegin()` / `netDecodeEnd()` slot (`src/ui/thumbnail_cache.cpp:796-808`), immediately yielding whenever `netplay::busy()` or `netplay::openStreams() > 0`.
    - **Cover art deduplication:** Cache album thumbnails in `ThumbnailCache` keyed by `(albumArtist + album)` or folder cover key rather than decoding and storing 12 identical 384×216 PNG/RGBA thumbnails for a 12-track album.
- **Effort & code areas:** **L.** New `src/app/music_index.{hpp,cpp}`, `src/ui/thumbnail_cache.{hpp,cpp}`, `src/app/hub_nav.cpp`, `src/app/app.cpp`, `src/gfx/vulkan_renderer.cpp`.
- **Risks:** Initial scan of a 5,000-track SMB library can take minutes over Wi-Fi; must show incremental progress (`"Indexed 420 tracks..."`), stay cancellable, and remain completely usable via folder/playlist views meanwhile.

---

### Could

#### C1 — Gapless Playback & Optional Crossfade
- **What the user gets:** Live albums and DJ mixes play with zero silence gap between tracks, with an optional 0 / 2 / 4 s crossfade setting.
- **How it looks / works in VR:** Keep a single persistent PulseAudio `pa_simple` stream (in an `AudioOut` or extended `MediaEngine`) and pre-open + pre-decode the first ~1 s of `queue.next(true)` on a worker during the final 5 s of the current track, splicing PCM samples seamlessly at EOF.
- **Effort & code areas:** **M–L.** `src/media/media_engine.{hpp,cpp}`, `src/app/app.cpp`.
- **Risks:** Sample-rate/channel switching across tracks requires `swr_convert` to resample everything to 48 kHz stereo (already done in `media_engine.cpp:3881-3885`!).

#### C2 — ReplayGain / Loudness Normalization
- **What the user gets:** Consistent volume across quiet classical tracks and loud modern masters.
- **How it looks / works in VR:** Read `AV_PKT_DATA_REPLAYGAIN` stream side data and `REPLAYGAIN_TRACK_GAIN` / `REPLAYGAIN_ALBUM_GAIN` tags in `readAudioTags()`, applying clamped linear gain + peak limiter before writing PCM in `audioThreadLoop()`. Setting in *Playback & Tracks*: `Off | Track | Album`.
- **Effort & code areas:** **S.** `src/media/cover_art.cpp`, `src/media/media_engine.cpp`, `src/ui/settings_menu.cpp`.
- **Risks:** Must clamp gain (e.g. `[-18 dB, +12 dB]`) and prevent clipping via `replaygain_peak`.

#### C3 — 5-Star Ratings & Simple Dynamic Playlists
- **What the user gets:** Rate tracks 1–5 stars (Euphonica-style) on the Now Playing card and play auto-generated *"Top Rated (4–5★)"* or *"Recently Played"* lists.
- **How it looks / works in VR:** 5 clickable star icons below Album on the Now Playing side; ratings stored in `~/.config/pixelvr/music_ratings.tsv` (and encrypted `<internalVaultDir>/music_ratings.bin` for vault items).
- **Effort & code areas:** **S–M.** `src/app/playlist_store.{hpp,cpp}`, `src/gfx/vulkan_renderer.cpp`.
- **Risks:** Small additional UI density on the left card; keep stars optional or tucked cleanly above the format line.

#### C4 — Headset-Off Music Policy & Low-Power Screen Dim
- **What the user gets:** Choose whether music pauses, pauses-and-auto-resumes, or keeps playing when taking the headset off briefly, plus a quick *"Dim Screen"* icon to cut bright cover glare when listening in the dark.
- **How it looks / works in VR:** Setting `Headset Off (Music): Pause & Resume | Pause | Keep Playing` using `screenKind_ == 4` in the watchdog (`src/app/app.cpp:270-308`).
- **Effort & code areas:** **S.** `src/app/app.cpp`, `src/ui/settings_menu.cpp`.
- **Risks:** If the user puts the headset down in public with *Keep Playing*, sound leaks out of the speakers; default should stay *Pause* (or *Pause & Resume* only when explicitly chosen).

---

## 4. VR Layout Sketches

All sizes are in model/panel metres, designed for legibility at `2–3 m` (text floor `>= 0.044` screen units / `uitok::kTextCaption` multiplied by `uiTextScale_`, matching subtitle readability).

### 4.1 Reworked Music Screen (`3.20 m × 1.80 m` compositor layer)

Euphonica's 3-column desktop window is split cleanly for VR: library views live in the **Hub** (`1.80 × 1.12 m`), leaving the **Music Screen** as two uncrowded columns with comfortable laser targets (`>= 10 cm` tall):

```text
+------------------------------------------------------------------------------------------------+
|  Now Playing (left, x: -1.52..-0.12)      |  Queue / Lyrics (right, x: -0.04..+1.52)            |
|                                           |  [Queue (14)]  [Lyrics]   [Save] [Consume] [Clear] |
|    +-------------------------------+      |  ------------------------------------------------  |
|    |                               |      |  >  1. Track Title One           [^] [v] [x]  3:42 |
|    |                               |      |        Artist Name                                 |
|    |         ALBUM COVER           |      |     2. Track Title Two           [^] [v] [x]  4:15 |
|    |        (0.96 x 0.96 m)        |      |        Artist Name                                 |
|    |                               |      |     3. Track Title Three         [^] [v] [x]  2:58 |
|    +-------------------------------+      |        Artist Name                                 |
|                                           |     4. Track Title Four          [^] [v] [x]  5:04 |
|        Track Title (0.076 m)              |        Artist Name                                 |
|        Artist Name (0.068 m)              |     5. Track Title Five          [^] [v] [x]  3:19 |
|        Album Name  (0.056 m)              |        Artist Name                                 |
|     FLAC · 16bit 44.1kHz · 825kbps        |     6. Track Title Six           [^] [v] [x]  4:01 |
|        ★ ★ ★ ★ ☆   (optional C3)          |        Artist Name                                 |
|                                           |  [14 tracks · 51 min]                   [Scrollbar]|
+------------------------------------------------------------------------------------------------+
```
*(In **Lyrics** mode, the right pane swaps the queue rows for 7–9 centred/left-aligned lyric lines at `0.064–0.076 m` height, with the active line in `accentTextCol` and dim upcoming/past lines.)*

### 4.2 Unified Music Dock (`1.84 m × 0.46 m`) + Background Mini-Player

```text
  [Background Mini-Player (S1, shown above dock when minimized alongside Slideshow/Browser)]
  +--------------------------------------------------------------------------------+
  | [art]  Midnight City · M83                 (|<)   (||)   (>|)   [Open]  [ X ]  |
  +--------------------------------------------------------------------------------+

  [Unified Music Dock (M4, when a Music screen is selected)]
  +--------------------------------------------------------------------------------+
  | 1:24  ======================o------------------------------------------  4:03  |
  +--------------------------------------------------------------------------------+
  |  +---------------+                                          +---------------+  |
  |  |   Main Menu   |     +----------------------------+       |  Shuffle: Off |  |
  |  +---------------+     |           ( || )           |       +---------------+  |
  |  +---------------+     |  ( [] )  ( |< )  ( >| ) (v)|       +---------------+  |
  |  |  Repeat: All  |     |   Stop    Prev    Next Hide|       |  View: Queue  |  |
  |  +---------------+     +----------------------------+       +---------------+  |
  |  +---------------+                                          +---------------+  |
  |  | (spk) Volume  |                                          |  Curve: 25 %  |  |
  |  +---------------+                                          +---------------+  |
  +--------------------------------------------------------------------------------+
```

### 4.3 Hub Music Library View (`1.80 m × 1.12 m`)

```text
+----------------------------------------------------------------------------------+
| [Rail]  |  Music   [Playlists]  [Albums]  [Artists]  [Folders]  [Recent]   [+New]|
|         |------------------------------------------------------------------------|
|  Files  |  +--------------+  +--------------+  +--------------+  +------------+  |
| *Music* |  | [cover art]  |  | [cover art]  |  | [cover art]  |  | [mosaic]   |  |
|  Downl. |  |              |  |              |  |              |  |            |  |
|  Setti. |  |  Playlist A  |  |  Album One   |  |  Album Two   |  |  ~/Music/  |  |
|         |  |  24 tracks   |  |  Artist X    |  |  Artist Y    |  |  18 tracks |  |
| [YT]    |  +--------------+  +--------------+  +--------------+  +------------+  |
+----------------------------------------------------------------------------------+
```

---

## 5. Controls **(Needs the Owner's Approval)**

> [!IMPORTANT]
> Every new or changed control mapping below **needs the owner's approval** before implementation. Changes also require updating `src/ui/button_labels.cpp` (`kNeedsMusic`, `buttonLabelText`) and the in-app *Buttons* table.

| Input | Today (Music Screen) | Proposed (Needs Owner's Approval) | Notes |
|---|---|---|---|
| **Dock `SeekBack` / `SeekFwd`** | Seeks `−10 s` / `+10 s` (shows `"10"`) | **Previous Track / Next Track** (`|<` / `>|`, no `"10"`) | Resolves C4 & 2026-11-15 critique; matches Picture dock. |
| **Dock Left Middle (`Recenter` slot)** | Hidden / unused | **Repeat** (`Off -> All -> One`) | Mirrors `Loop` on Video & Picture docks. |
| **Dock Right Top (`FormatToggle`)** | Opens 3D/VR Format menu | **Shuffle** (`Off / On`) | 3D/VR Format is invalid for audio. |
| **Dock Right Middle (`AudioToggle`)** | `"Tracks"` (disabled) | **View: Queue / Lyrics** (or **Minimize** when S1 lands) | Switches right panel or minimizes to mini-bar. |
| **A (`PlayOk`)** | Play / Pause | Play / Pause *(unchanged)* | Also works when Background Mini-Player is active and no screen video is playing. |
| **Bumpers (`Previous` / `Next`)** | Tap/press: Prev/Next track (blocks Bumper+Stick resize) | **Tap:** Prev/Next track · **Hold + Stick Y:** Resize music screen | Restores screen resize (`flatShiftOk`, `app.cpp:9882`) using the same tap-vs-hold pattern as Play Folder video (`docs/PICTURE_VIEWER.md` 10.1). |
| **D-pad Left / Right** | `−10 s` / `+10 s` seek | `−10 s` / `+10 s` seek *(unchanged)* | Now the clear home for ±10 s jumps since dock buttons become Prev/Next track. |
| **D-pad Up / Down** | Volume + / − | Volume + / − *(unchanged)* | Controls music screen (or background music) volume. |
| **Right Stick** | X: Scrub · Y: Distance (or scroll queue when pointing at queue) | Same; when pointing at **Lyrics**, Y scrolls lyrics manually | Keeps muscle memory intact. |
| **Left Stick** | X: Skip 30 s · Y: Distance | Same *(unchanged)* | Quick 30 s skips for long mixes/audiobooks. |
| **Trigger on Music Screen (single-screen)** | Blocked (`app.cpp:9680`) so panel clicks work | Clicks queue rows/buttons; drag outside interactive elements moves screen | Lets single-screen users reposition the music screen by dragging its empty cover/margin area. |
| **Y (`Options`) in Browser** | File Actions (`Move`, `Copy`, `Rename`, `Delete`, `Bookmark`) | Adds **`Play Folder`**, **`Add to Playlist`**, **`Play Next`**, **`Add to Queue`** | On audio files (and *Play Folder* on music folders). |

---

## 6. Suggested Build Order

Each stage is sized for one agent job, with headless verification modelled on `tools/picture_test.cpp` (plus `tools/nettest` and `tools/log_redact_test.cpp`):

1. **Stage 1 — Core Semantics, `~/Music`, & Vault/Share Queue Fixes (M1 + M3):**
   - Unhide `~/Music`, add `FolderMediaKind::Audio` to `Play Folder`, keep single-file open as 1 track, pass decrypted vault labels & `openVaultFormat` into `MusicQueue`, sync `audioTags()` on open, pause on remote network error, fallback remote mosaics to audio.
   - *Headless test:* Extend `tools/music_test.cpp` (new tool using `ffmpeg` CLI to generate synthetic `.mp3`, `.flac`, `.ogg`, `.opus`, `.m4a` with tags and embedded cover art, just as `picture_test.cpp` generates test images): verify `folderPlayKind`, `folderPlayGroups`, `collectFolderMedia` natural order, `MusicQueue` tag probing inside an encrypted `.pvrv` vault, and `log_redact_test` checks.
2. **Stage 2 — Flicker-Free Transitions & Unified Music Dock (M2 + M4):**
   - Staging-engine swap on `fromQueue` loads, skip letterbox on audio, apply `uiTextScale_`, C4 dock mapping (`SeekBack`/`SeekFwd` -> track skip, Repeat/Shuffle/View pills), fix `kMusicList` haptic tick, and render `MusicView` on the screen's compositor layer.
   - *Headless test:* Template-backed queue-switch state test in `tools/music_test.cpp` verifying old frame/view stays active until new engine reports ready, and `ui_color_test` / layout bounds checks for scaled `musicui` rects.
3. **Stage 3 — Playlists & Queue Editing (M5):**
   - Implement `PlaylistStore` (`.m3u` / `.m3u8` / `.pls` parser & writer, `#EXT-X-` HLS sniffing, encrypted `playlists.bin` for vault), *Add to Playlist* / *Play Next* / *Add to Queue* in Options, queue row reorder/remove + Save/Consume/Clear.
   - *Headless test:* `music_test.cpp` round-trips `.m3u8` and `.pls`, verifies HLS `.m3u8` stays `Videos` while track `.m3u8` opens as `Audio`, verifies vault playlists cannot leak into public `.m3u8` and disappear on `lock()`.
4. **Stage 4 — Background Music & Mini-Player (S1):**
   - Add `backgroundMusic_` mode, Minimize/Expand controls, mini-player strip above dock (respecting `dockOverlayY()`), and `Audio Follow` exemption.
   - *Headless test:* `music_test.cpp` tests `Audio Follow` and multi-screen transitions (minimizing frees slot, vault lock stops background vault playback).
5. **Stage 5 — Reworked Now Playing: Format Line, Folder Cover Art, Synced Lyrics, Persistence (S2):**
   - Format string builder, folder cover art lookup, `.lrc` + embedded lyrics parser & async finder, `Queue | Lyrics` view toggle, and `settings.conf` shuffle/repeat persistence.
   - *Headless test:* `music_test.cpp` parses timed `.lrc` lines (including edge cases like multi-timestamp lines `[00:12.00][01:05.50]` and UTF-8), verifies folder `cover.jpg` fallback, and tests vault `.lrc` decryption via `VaultAvio`.
6. **Stage 6 — Hub Music Library Views & Incremental Network-Safe Index (S3):**
   - `MusicIndex` cache (`music_index.tsv` + encrypted `music_index.bin`), `netplay::busy()` throttling, album cover deduplication in `ThumbnailCache`, and Hub **Playlists / Albums / Artists / Folders / Recent** views.
   - *Headless test:* `music_test.cpp` indexes synthetic folders (checking `(size, mtime)` cache hits, incremental updates, vault isolation) and `tools/nettest` validates SMB/SFTP/WebDAV scans under load.
7. **Stage 7 — Polish: Gapless / Crossfade, ReplayGain, Ratings & Headset-Off Policy (C1–C4):**
   - Implement approved "Could" items behind Settings toggles, verified with PCM buffer/gain unit tests in `tools/music_test.cpp`.

---

## 7. Open Questions for the Owner

1. **Duplicate transport on screen vs Dock-only:** Should the reworked Music Screen remove its own Play/Prev/Next/Shuffle/Repeat buttons completely (relying on the Dock + Bumpers, like Video and Picture screens), or keep a minimal Play/Prev/Next cluster for when the Dock is hidden?
2. **Single-file open behaviour:** Confirm that clicking a single audio file should play **only that file** (matching videos/pictures and your 2026-12-14 test note), with *Play Folder* (or clicking in an Album/Playlist view) used to queue multiple tracks — or should opening a track inside an *Album* view still queue the album?
3. **Hub navigation placement:** Should **Music** be a top-level item on the Hub's left rail (under *Files*), or a section inside *Files* (next to *Home / Videos / Downloads / Network*) so the left rail stays uncluttered?
4. **Dock right-middle pill:** On a music screen, should the right-middle dock pill toggle **Queue / Lyrics** (S2) or **Minimize to Background** (S1), with the other living on the screen header?
5. **Background music during 180°/360° VR or muted flat videos:** When minimized in the background, should music pause automatically whenever any video starts playing (even muted), or keep playing alongside muted videos / 180°/360° photos and pause only when unmuted video plays?
6. **Headset-off behaviour for music:** Should taking the headset off pause music and keep it paused (like video today), or auto-resume when putting the headset back on (like slideshow clips)?
7. **Cross-share playlist portability:** When saving a queue from a network share (`smb://...`), is saving full `smb://host/share/...` URIs inside `~/.config/pixelvr/playlists/*.m3u8` acceptable, or should relative paths only be used when exporting a `.m3u8` back onto the share?
8. **Controller changes (section 5):** Do you approve changing Dock `SeekBack`/`SeekFwd` to **Previous/Next Track**, moving `Repeat` & `Shuffle` onto the dock flank pills, and restoring **Hold Bumper + Stick Y** to resize flat music screens?
