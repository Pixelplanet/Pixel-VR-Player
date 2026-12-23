# The music library (parked)

*Parked on 2026-12-23: built and tested, but it needs more work, so the player is released without it. The
code stays in the tree, compiles in every build and its tests run. This page is what to know to bring it back;
the design is in [MUSIC_PLAYER.md](MUSIC_PLAYER.md), stage 7.*

## What is parked

The hub's **Music** tab, the side panel's **Library** tab with **Full Library**, the index with its scans,
**Recently played**, the album covers on disk, and *Add to / Remove from Music Library* in a folder's Options.

Not parked: playing music, background music with the side panel (Now Playing, Queue, Lyrics) and the strip,
queues, playlists (in Files > **Playlists**), gapless playback, online lyrics, the **Music** switch in Settings.

## How it is switched

- `cmake -DPIXELVR_MUSIC_LIBRARY=ON` builds the player with it. The default, and every release, is OFF.
- The option only sets the default of `musicLibraryAvailable()` (`src/app/music_library_switch.hpp`).
  Everything of the library asks that, or `SettingsMenu::musicLibraryOn()` (and *Music* is on). Both states are
  in every build, so the tests check both; nothing in the player changes it while it runs.
- Without it no index thread starts and nothing is noted as played.

## Files of a build with the library

A player without the library removes at each start what one with it left: `~/.config/pixelvr/music_history.tsv`
and `music_library.lock`, `~/.cache/pixelvr/music_index.tsv` and `music-covers/`. They name songs and what was
played, and without the index nobody would take a file out of them that moves into the vault. The list of library
folders the user made (`~/.config/pixelvr/music-roots.txt`) stays for later, until something moves into the vault:
then it goes too (`removeMusicLibraryFiles`).

The section and sort order of the tab (`music_library_section`, `music_album_sort`, `music_playlist_sort`) leave
`settings.conf` with the next save.

## Bringing it back

1. Turn the option's default to ON.
2. Put the texts below back into the README and the release notes.
3. Run `music_library_test`, `music_index_test` and `music_shimmer_test --library <dir>` (they turn it on
   themselves) and look at the open points.

The side panel's tab row needs nothing: with Library it has four tabs instead of three, and the first one says
"Playing", so that all the words fit (`musicPanelTabCount`, `musicPanelTabLabel`; `music_shimmer_test --headers <dir>`
draws both).

## Open points

- **The screen flickered when the Music tab was opened** (found in the headset). The hub's closing animation did
  not count the Music page as a page of the hub: Files shrank and faded away for 150 ms, then Music popped up.
  Fixed (`PanelFlags::hub()` in `vulkan_renderer.hpp` is the one list of pages; `music_shimmer_test --check` goes
  through all of them), but not yet looked at in the headset. No other page had it.
- Album covers share the texture slots of the cards in Files, one upload a frame: going back from Music to
  Files uploads the thumbnails on view again, one after the other.
- The first use in the headset asked for more work on the library as a whole; what exactly is still to be decided.
- The headset checklist of stage 7 in MUSIC_PLAYER.md was not done.

## Texts

### README, section Music

Instead of the sentence about **Playlists** in Files:

> **Playlists** is on the hub's **Music** tab, with your albums, artists and what you played last (in Files when
> music is switched off, see below). It shows linked files alongside player playlists and marks missing or offline
> links as **unavailable**; open a playlist to start it at any song. **Music > Folders** lists the folders the
> library reads: add folders of the headset, a drive or a network share there or with Options in Files. Removing one
> deletes no file. **Search music** on that tab finds artists, albums, playlists and songs. While music plays, the
> side panel's **Library** tab has the same library in small.

The switch: "... turns the music features off: no Music tab, no side panel, no scanning, no list of what you played
and no online lyrics."

### Release notes

- **Music library.** The hub has a new **Music** tab with **Playlists**, **Recent**, **Albums**,
  **Artists** and **Folders**. It reads `~/Music` and the folders you add: on the headset, on a
  drive or on a network share.
  - **Play** plays an album, artist or playlist in order, **Shuffle** mixes it. The hub stays open
    while the music starts.
  - **Search music** finds artists, albums, playlists and songs; a song found this way plays only
    itself.
  - The music side panel has a **Library** tab with the same library in small, and **Full Library**
    opens the hub at the same place.
  - Vault files never show up in it.
- The **Music** switch: "Off: no Music tab, no side panel, no scanning, no list of what you played, no online
  lyrics. Music files still open from Files, and nothing is deleted."
- **Playlists:** "Music › **Playlists** lists player playlists ...; it is in Files only while Music is switched
  off."
