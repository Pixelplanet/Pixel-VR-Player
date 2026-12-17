# Music Player Design (MU1)

This document describes the reworked music player in Pixel VR Player as built, together with the owner's binding decisions from 2026-12-14 and the staged roadmap. See [docs/MUSIC_PLAYER_PROPOSALS.md](MUSIC_PLAYER_PROPOSALS.md) for the pre-rework inventory and full proposals.

---

## 1. Owner Decisions (2026-12-14, binding for every stage)

1. **Controls on the music screen & dock:** Remove the music screen's own transport buttons (stage 2); the dock + bumpers + `A` are the controls. Queue rows stay clickable, and a trigger press brings the dock back.
   - Dock `|<` / `>|` = previous / next track (D-pad keeps ±10 s, left stick ±30 s).
   - Dock left-middle pill = **Repeat** (`Off / All / One`, where video's `Loop` sits).
   - Dock right-top pill = **Shuffle** (replaces the 3D Format pill, which makes no sense for audio).
   - Dock right-middle pill = **Minimize** (background music) once stage 5 exists; **Queue / Lyrics** are tabs in the screen's queue panel. Until stage 5, the right-middle pill is hidden.
   - Bumper **hold** + stick resizes the music screen again; a bumper **tap** steps tracks (same tap rules as Play Folder video). No SteamVR action names change.
2. **Single file vs Play Folder:** Opening a single music file plays **only that file** (a 1-track queue). **Play Folder** (file Options or folder card) queues the folder. Later, clicking a track in an album / playlist / folder library view plays that list from that track.
3. **Music in the hub:** `~/Music` is visible in Home and appears as a quick location (**Music**) next to Videos in Files. A dedicated rail tab arrives only with library views (stage 7).
4. **Background music (stage 5):** Pauses while a video **with sound** plays and resumes when that video closes or pauses; keeps playing alongside pictures, slideshows, muted videos, and 360° photos. It holds no screen slot, so VR video does not end it.
5. **Headset off:** Pauses and stays paused, like video.
6. **Playlists (stage 3):** Full `smb://` / `sftp://` / `dav://` URIs in local playlists are fine (never logins/credentials in the file).
7. **Scope exclusions & deferrals:**
   - Dropped for now: Consume toggle, star ratings, trigger-drag of the music screen, and compositor-layer rework of the music view (deferred separately).
   - Vault music features (vault tag probing, vault playlists) are deferred to a late stage: keep existing vault behaviour (vault screens close on lock), never show or log anything vault-related, and never let a vault path into playlists, recent, background music, or caches.
   - Gapless playback (stage 4): prepare the next track ahead (open + start decoding near the end of the current track) so albums play without silent gaps or frame-thread compute spikes.

---

## 2. Build Order

1. **Stage 1 (built):** Single file vs Play Folder for music, `~/Music` visible in Home and Files quick locations, network tag probing + immediate playing-track tag sync, pause queue on network/login error instead of skipping, flicker-free track changes, skip letterbox detection on audio.
2. **Stage 2 (built):** Music dock (decision 1), remove on-screen transport buttons, `uiTextScale_` in the music view, `kMusicList` haptic fix, bumper hold + stick resize vs tap track-skip, remembered Shuffle / Repeat in `settings.conf`.
   - **Stage 2b (built):** Adaptive readable music view on small / far / multi-screen layouts (`kMusicMinBodyAngleDeg`, fewer taller rows -> drop row artist & album -> cover-only layout, with 8% hysteresis and matched hit-test / scroll / haptics).
3. **Stage 3:** Playlists + queue editing (`.m3u` / `.m3u8` / `.pls`, HLS `.m3u8` stays video, *Add to Playlist* / *Play Next* / *Add to Queue*).
4. **Stage 4:** Gapless playback (+ optional crossfade setting if cheap).
5. **Stage 5:** Background music / mini-player.
6. **Stage 6:** Reworked Now Playing (format line, folder `cover.jpg` fallback, embedded / `.lrc` lyrics).
7. **Stage 7:** Library views (Playlists, Recent first; Albums / Artists with an index later), then vault music and ReplayGain.

### Stage 3 — Playlists & Queue Editing (as built)

- **Open playlist files:** The Files browser treats `.m3u`, `.m3u8`, and `.pls` as playable. The media open worker reads local and share playlists (`smb://`, `sftp://`, and `dav(s)://`). Relative entries resolve against the playlist directory, and PLS section names and keys are case-insensitive. The queue is installed before the first track opens, so missing or damaged tracks are skipped from the start and network or sign-in errors pause on the affected row. `#EXT-X-` manifests and HTTP(S) `.m3u8` URLs go to the video engine for HLS playback.
- **Playlist library.** Files → **Playlists** lists player files in `~/Music/Playlists` and links to external files. The browser scan creates the player folder on first use. Migration from `~/.config/pixelvr/playlists` resolves relative entries against the old directory and removes each source after its replacement is complete. A name clash imports the old file with an `(imported N)` suffix and keeps the existing file. Player playlists offer **Play**, **Rename**, and **Delete** with confirmation.
- **External links.** **Add to Playlists** in a playlist file's Options stores its location in `~/.config/pixelvr/playlist-links.txt`. Local files and SMB, SFTP, and WebDAV share files can be linked. Missing or unreachable targets are marked **unavailable** in the library. **Remove from Playlists** removes the saved reference and leaves the original file alone. The saved library excludes credential-bearing and private vault paths.
- **Playlist actions.** Audio files and folder cards offer **Add to Playlist**. **This playlist** appears first when a linked queue is open. Both that option and the matching library row add each new path once to the live queue and save it. Existing repeated rows stay in place. The picker also lists player playlists and external links, followed by **New Playlist...**. Music files and folders offer **Play Next** and **Add to Queue** while a music queue is active.
- **Queue editing.** The Full layout shows icons for moving or removing rows. Compact Queue keeps the header controls, and Cover Only hides the queue. Removing the playing row advances to the next row. The header shows the source name and **Edited** when the rows differ from the saved list. **Save** uses the displayed row order and keeps the original format, entry titles and lengths, M3U directives, and numbered PLS fields. Shuffle changes playback order independently. **Edited** clears when the queue matches the saved rows. **Save as new...** opens the keyboard, creates a player `.m3u8`, and updates the queue to use that file. Unlinked queues offer **Save as new...**.
- **Write-back.** If opening a playlist filters out entries, the resulting queue offers only **Save as new...**. Appending through the source's library row reads the full file and retains its existing entries. Saves run on a worker. Local writes use atomic replacement. SMB, SFTP, and WebDAV write a temporary sibling and replace the source when the share supports it. A share that allows editing the original but disallows replacement can use an in-place write. An unavailable or read-only source produces a failure notice and offers **Save as new...**. Relative entries on the same share remain portable, and local tracks in a share playlist use `file:///` paths.
- **Tags:** Background probing waits and retries while network playback owns the share. A tag result updates every live row with the matching path, including duplicate queue entries.
- **Headless coverage.** `tools/music_test.cpp` checks playlist parsing, migration, link persistence and availability, row editing, save completion, the picker, and the fallback. Audio-open checks need an audio sink. `tools/nettest/run.sh --only music` checks share reads, write-back in all three formats, read-only locations, and overwrite fallback on SMB, SFTP, and WebDAV.

#### Stage 3 headset checklist

- Open a local M3U, M3U8, and a PLS with mixed-case `[Playlist]`, `file1`, and `title1`. Check relative paths and row order. Open a local HLS manifest and an HTTP(S) HLS URL and confirm that both use the video controls.
- Play a queue containing A, B, A, C with Shuffle and Repeat off. Select the second A, let it end, and check that C plays. Repeat with a slow share and move the selected row while it opens. The highlight should follow the moved row.
- Open a playlist with a missing or damaged first track followed by a playable track. Check the skip notice and first audible track. Open a playlist with every track missing and check the failure notice.
- Open a playlist from SMB, SFTP, and WebDAV with relative track paths. Put a track from a signed-out or unreachable share first. Check that the queue pauses on that row, then sign in or reconnect and use Play to retry it.
- Open **Files → Playlists** on first use. Open **Add to Playlist** from a track and a folder. While directory reads or saves are slow, check that head tracking, menus, and the keyboard respond. Cancel the picker during loading and check that it stays closed when the listing arrives.
- Go to `~/Music/Playlists` after upgrading. Check that the existing and imported copies both play after a name clash, and that relative entries in an imported file still point to the same tracks. Reopen the library and confirm that no extra copies appear.
- Open M3U, M3U8 and PLS files on a local disk and on SMB, SFTP, and WebDAV. Check the header name, turn on Shuffle, move a row, and check **Edited**. Press **Save** and verify that **Edited** clears, the file still uses the original format, and the written rows follow the displayed order with their original metadata.
- Move two identical tracks with different `#EXTVLCOPT` or `#EXTGRP` directives in an M3U playlist, then repeat with different numbered fields in PLS. Save, append another track through the library, and reopen each file in its original player to check that the settings still follow the entries.
- For a linked playlist, choose **Save as new...**, enter a name, and verify the queue header changes. Edit and press **Save** again. Open both files and verify that the new player file received the later changes. Repeat with a folder queue, which starts with only **Save as new...**.
- Open a local and a share playlist containing audio, a video row, and an extensionless stream. Check that the audio rows play and the queue offers only **Save as new...**. Before making a copy, open **Add to Playlist** and check the picker omits **This playlist**. Choose the source's library row and verify that the new track is appended while the video and stream rows keep their order and metadata. Edit the music queue and save it as a new playlist. Verify the edits are in the copy and the source still contains every row.
- Open a read-only share playlist, edit it and press **Save**. Check the notice, choose **Save as new...**, and confirm that the original still plays with its old rows and that the named local copy opens with the edits. Repeat after disconnecting an open share.
- In Files, choose **Add to Playlists** on a local and a share playlist, then restart and verify the links are present. Open both links and save changes to their source files. Disconnect the share or move a source out of its folder, reopen the library, and verify **unavailable**. Use **Remove from Playlists**, reconnect or restore access, and check the original file is still there.
- While a linked playlist is saving on slow storage, try adding a track using **This playlist**. Check the busy notice and the queue. Retry after the save completes, and verify the new row appears in the queue and the file. Add another track through the same playlist's library row, then press **Save** and verify both additions remain.
- Save A, B, A from the queue, reopen it, and check all three rows. Save again using the same name and check the collision notice. Add A through **This playlist** and check the already-in-playlist notice. Append a folder containing A and a new track through **This playlist**, then repeat through the matching library row with another new track. Verify that each new track appears once in the queue and the file, and both original A rows are still present. Verify rename and delete from Files and rejection of private paths or credential-bearing entries.
- Exercise **Play Next**, **Add to Queue**, and the row edit controls while playing. Check that removing the playing row advances, and that compact layouts hide the row controls. Open a picture and a regular video afterward to check the switch away from the music view. Check folder previews in Files when a music folder contains a PLS or M3U alongside the tracks.

---

## 3. Stage 1 — As Built

### 3.1 Single-file open vs Play Folder (`src/util/media_files.hpp`, `src/app/folder_media.*`, `src/app/app*.cpp`)
- **Single-file open:** Opening an audio file directly from the browser (or CLI) sets a 1-track queue (`planMusicOpenQueue` -> `sc.queue.set({path}, 0, &tags)`).
- **Play Folder on a music file:** `folderPlayKind()` adds `FolderPlayKind::Audio`. Choosing *Options -> Play Folder* on any audio file collects the folder's audio entries (`collectFolderMedia(..., FolderMediaKind::Audio, browser_)` — natural track order on disk, browser sort order on shares) and starts playback at that file.
- **Play Folder on a folder card:** `FolderPlayGroups` adds `audio` (using `naturalLess` in Name mode on disk, reversed when reversed, browser sort order on shares, and browser order in Newest/Largest).
  - Music-only folder (`FolderPlayChoice::Audio`): starts the music queue directly from its first track. Album folders whose only images are static cover artwork (`cover.jpg`, `folder.jpg`, `front.png`, `back.jpg`, `album.jpg`, `artwork.jpg`, `albumart*.jpg`, `thumb.jpg` — excluding GIFs and clips) also play music directly without prompting for a cover-image slideshow.
  - Mixed folder (pictures, videos, and/or music where pictures are not album artwork alone): `folderPlayChoice` returns `AskBoth` and `folderPlayRows` adds `"Play Music"` before `"Cancel"`. A movie folder card with `hasStart` still starts its movie directly.
- `App::looksImmersive()` returns `false` for audio files, and `App::loadMedia()` keeps audio screens `Flat` / `Mono` so tokens like `360` or `180` in song titles never trigger VR mode.

### 3.2 `~/Music` in Home and Files (`src/ui/browser.*`, `src/gfx/vulkan_renderer.*`, `src/app/hub_nav.cpp`)
- Removed `"Music"` from the hidden `$HOME` directory list in `Browser::scanLocalInto()`.
- Added `Browser::openMusic()` and a **Music** quick-location row right below **Videos** in the Files rail (`0=Home, 1=Videos, 2=Music, 3=Network, 4=Download folder, 5=Bookmarks, 6=Vault`), using a tightened 7-row layout below `"PLACES"` (`kFilesSubY`, `subHalfH(0.025f)`) and shifting the 7th item (Vault when unlocked) onto `kSettingsRail7HoverId` so it does not collide with Lock Vault (`9`).

### 3.3 Share Tag Probing & Immediate Tag Sync (`src/media/cover_art.*`, `src/app/music_queue.*`)
- **Immediate sync:** When `MediaEngine::open()` finishes for an audio track, `App::finishLoadMedia()` copies `sc.engine.audioTags()` (with `duration` fallback) into `MusicQueue` at once (`planMusicOpenQueue` -> `set(..., &tags)` / `updateTrackTags()`), so the active track always has real tags without waiting on background probing.
- **Probe order:** `musicProbeOrder(count, current)` probes the current track first, then neighbours alternating outward (`current+1, current-1, current+2, current-2, ...`).
- **Non-blocking cancellation:** `MusicQueue`'s background probe worker runs detached with generation-guarded `std::shared_ptr<Shared>` state and a per-run stop flag, so `set()`, `clear()`, and `~MusicQueue()` return immediately on the XR frame thread even when a remote share stalls.
- **Network shares (`smb://`, `sftp://`, `dav://`, `davs://`):** `probeRemoteAudioTags()` opens one track at a time (`gRemoteTagProbeMutex`) via `openRemoteMedia(..., smallReads=true)` with a 32 KiB `AVIOContext`, conservative probesize (`256 KiB`, `1 s`), a 10 s per-track deadline, and `nullptr` filename so FFmpeg logs never include share addresses or track names. `MusicQueue`'s probe worker checks `musicRemoteProbeShouldWait(uri)` (waiting while `netplay::busy()`, and for `smb://` also while `netplay::openStreams() > 0` to match `ThumbnailCache`'s SMB-lock rule) and passes `stop || musicRemoteProbeShouldWait(uri)` as its cancellation predicate so active media streams are never starved or stalled on `smbGlobalLock()`. Idle SFTP connections are dropped (`remoteDropIdleConns()`) when the probe thread finishes.
- **Vault paths:** Skipped by `MusicQueue`'s background probe (`VaultManager::isPrivatePath` / `.pvrv`), keeping existing vault behaviour intact until late-stage vault music support.

### 3.4 Network Error Pausing (`classifyMusicOpenFailure`, `src/app/app.cpp`)
- When opening a queued track fails (`fromQueue == true`), `classifyMusicOpenFailure(path, error)` returns:
  - `Cancelled`: no action.
  - `PauseLogin`: login missing or refused on a share -> pauses the queue (`musicNetworkPaused = true`), keeps the music screen open, and shows `"Share login required (queue paused)"` or `"Share login refused (queue paused)"`.
  - `PauseNetwork`: share connection/timeout/server error -> pauses the queue, keeps the music screen open, and shows `"Network error loading track (queue paused)"`.
  - `Skip`: local file failure, or remote file-specific error (corrupt container, missing file / 404, no audio stream, unsupported codec, file permission denied) -> skips to the next track with `"Skipped <name>: <why>"`, matching existing behaviour.
- Pressing Play/Pause (dock, `A`, or the screen's Play button) retries the paused track.

### 3.5 Flicker-Free Track Changes & Letterbox Skip (`src/app/app.cpp`)
- On queued track transitions (`fromQueue && sc.musicScreen && !sc.queue.empty()`), `App::loadMedia()` passes `keepMusic = true` to `renderer_.releaseVideoFrame(slot, keepMusic)` and skips `renderer_.clearVideo(slot)`, preserving the old cover texture until the new track posts its first frame.
- `ScreenState` caches `musicScreen`, `musicTags`, and `musicHeldPaused` so `App::updateMusicView()` keeps the music panel visible without touching `sc.engine` while `openThread` runs.
- `App::finishLoadMedia()` skips `letterboxDetector_.request()` whenever `sc.engine.audioOnly()` is true.

---

## 4. Stage 2 — As Built

### 4.1 Unified Music Dock & Transport Cleanup (`src/app/music_queue.hpp`, `src/gfx/vulkan_renderer.*`, `src/app/app.cpp`)
- **On-screen transport removed:** Removed the 5 round transport buttons (`kMusicShuffle`–`kMusicRepeat`) and repeat `"1"` badge from `MusicView` on the screen. Queue rows remain clickable with the trigger, and the freed area below the cover is given to the title / artist / album block (`computeMusicViewLayout`). A trigger press on an empty area still brings the dock back without dragging the music screen.
- **Music dock (`describeMusicDock`, `VulkanRenderer::setMusicDock`):** When a music screen is selected:
  - `SeekBack` / `SeekFwd` show `UiShape::SkipBack` / `UiShape::SkipFwd` (without `"10"`), tooltips `"Previous track"` / `"Next track"`, and run `musicPrevious()` / `musicNext()` (`planMusicPrevious`: within the first `3.0 s` steps to the previous track, past `3.0 s` restarts at `0.0`).
  - Left-middle pill (`CtrlButton::Recenter`) shows `Repeat: Off` / `Repeat: All` / `Repeat: One` with a `Repeat` icon and accent rim when active.
  - Right-top pill (`CtrlButton::FormatToggle`) shows `Shuffle: Off` / `Shuffle: On` with an accent rim when active (replacing 3D Format).
  - Right-middle pill (`CtrlButton::AudioToggle`) is hidden on music screens until stage 5 (`Minimize`).
  - D-pad keeps `±10 s` / volume and left stick keeps `±30 s` / distance.
- **Persisted Shuffle & Repeat (`src/ui/settings_menu.*`):** `music_shuffle` and `music_repeat` (`0=Off, 1=All, 2=One`) are saved in `settings.conf` and restored when opening a new music queue.

### 4.2 Bumper Hold-to-Resize vs Tap, Button Labels, Text Size & Haptics
- **Bumper tap vs hold (`BumperTapGate`, `src/app/app.cpp`, `src/ui/button_labels.cpp`):** Music screens allow `flatShiftOk`, so holding a bumper + moving the stick up/down resizes the screen (same rules as Play Folder video: moving a stick, holding the other bumper, holding past the tap window, or opening a menu spoils the tap). Clean bumper taps step tracks via `stepVideo()`. No SteamVR action names changed.
- **Floating button labels (`src/ui/button_labels.cpp`):** Music screens show `Previous Track` / `Next Track` above `Hold: Size` on bumpers (switching to `Release: Scrub · Distance` and `Size` on sticks during a bumper shift), `Select` on Trigger, and suppress `3D Format` / `Audio Track` chord labels.
- **Text Size (`computeMusicViewLayout`, `src/gfx/vulkan_renderer.cpp`):** `MusicView` text (track info, `"Queue"` header, queue info, row title/artist/duration/numbers) scales with `uiTextScale_` and clamps to panel/row bounds.
- **Hover haptics (`src/app/app.cpp`):** Hovering empty background space in `kMusicList` no longer triggers a haptic tick (only queue rows and interactive buttons do).

### 4.3 Adaptive Readable Music View (Stage 2b, `src/app/music_queue.hpp`, `src/gfx/vulkan_renderer.*`, `src/app/app.*`)
- **Visual-angle floor:** `computeMusicViewLayout(screenHeightM, distanceM, uiTextScale, prev)` computes the angular height of body text from the screen's real height in metres (`1.8 * scale`), its head distance (via `musicScreenEffectiveDistance`, accounting for screen pose and cylindrical curve), and `uiTextScale_`. Body text stays at or above `kMusicMinBodyAngleDeg * uiTextScale` (`0.92° * tScale`, ~`1.10°` at default `120%` Text Size).
- **Ordered simplification with hysteresis (`kMusicLayoutHysteresis = 0.08f`):**
  1. **Full (`MusicViewMode::Full`):** Reduces visible queue rows from `9` down to `5` while scaling rows and text up to keep body text above the angular floor.
  2. **Compact queue (`MusicViewMode::CompactQueue`):** Drops album on the left and row artist lines in the queue, showing `5` down to `4` taller single-line rows (and drops row duration if horizontal title space becomes tight).
  3. **Cover only (`MusicViewMode::CoverOnly`):** Hides the queue panel entirely and displays the album cover on the left with large track title (wrapping up to 2 lines) and artist across the right half of the screen.
  - Mode and row-count restorations require passing an 8% hysteresis margin so resizing slowly or slight head movement does not oscillate; `viewIndex == 0` updates the per-slot layout once per frame and `viewIndex == 1` reuses it so both eyes agree.
- **Locked hit tests, hover, scrolling & haptics:** `updatePointer()` hit-tests via `hitTestMusicView()` against the slot's current `MusicViewLayout` (`kMusicNone` in `CoverOnly`, and only drawn rows `0..visibleRows-1` in `Full`/`CompactQueue`). `App::updateMusicView()` syncs `sc.musicScroll` via `syncMusicQueueScroll()` with `renderer_.musicVisibleRows(slot)` and `renderer_.musicLayoutValid(slot)` so queue scrolling and auto-follow match the drawn rows, keep the active track visible when rows shrink or when leaving `CoverOnly` (including after track changes while hidden), and preserve manual scroll position when browsing away from the active track.

---

## 5. Verification & Privacy Rules

- **Headless tests:** `tools/music_test.cpp` (`build-pool/bin/music_test <scratch dir>`, setting `HOME` and `XDG_*` to a scratch directory) checks Play Folder rules for music (including cover-artwork albums and share order parity), `planMusicOpenQueue` single-file vs folder queue decisions, natural vs browser share order, local tag probing (`ffmpeg` CLI fixtures), `musicRemoteProbeShouldWait`, non-blocking `MusicQueue::clear()`/`~MusicQueue()` against a stalled local socket, `classifyMusicOpenFailure`, `~/Music` browser visibility, Stage 2 pure logic (`describeMusicDock`, `planMusicPrevious`, `BumperTapGate`, `musicQueueScrollTakesStick`, `buttonLabelText` on music screens, `computeMusicViewLayout` bounds across `uiTextScale_`, and `SettingsMenu` `music_shuffle`/`music_repeat` round-trips), and Stage 2b adaptive layout invariants (angular round-trip, curved-screen distance, `Full -> CompactQueue -> CoverOnly` simplification under height/distance changes, minimum visual angle across Text Size settings, 8% hysteresis stability, `hitTestMusicView` on reduced/hidden rows, and `clampMusicQueueScroll`/`followMusicQueueTrack`/`syncMusicQueueScroll`) (`App` itself requires Vulkan/OpenXR and is not run headless). `tools/nettest` (`music` section) verifies `probeRemoteAudioTags`, `MusicQueue` background probing, corrupt-file handling, `netplay::busy()` yielding, and `smb://` yielding while `netplay::openStreams() > 0` across SMB, SFTP, and WebDAV.
- **Privacy:** Logs pass through `log::shown` / `VaultManager::forLog`, `probeRemoteAudioTags` passes `nullptr` to FFmpeg, and `tools/nettest` `logs` + `log_redact_test` verify no file names, folder names, host addresses, usernames, or passwords leak into default logs.
