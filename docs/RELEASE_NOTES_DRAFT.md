# Release notes draft — next version

*Draft: the version number and date are added when the release is cut.*

## New

- **Clearer settings.** The pages have new names and every setting is where you would look for it:
  Screens, Room & Passthrough, Playback, Files & Web, Menus, Controllers, Plugins & Logs. Each page
  shows all its settings at once, one per line, in groups with a heading. Your settings stay as they
  were. The two lists for the video and audio track are gone from the settings: use **Tracks** on the
  control panel. The text size **Huge** is gone too: who used it now gets **Extra Large**.
- **A switch for all music features:** Settings › Playback › **Background Music** (on by default). Off: no
  music in the background, no side panel, no online lyrics. Music files still open from Files and
  play on a screen.
- **Passthrough on a button.** Press **Y** while something plays to see your real room, for example
  to grab a drink: everything pauses and the screens turn nearly transparent, 180° and 360° videos
  too. Press **Y** again and it all goes on where it was. Settings › **Room & Passthrough**
  sets how much of the screens stays, the dimming, and whether playback pauses.
  **Always Show Real Room** there (off by default) keeps the room around flat screens all the time.
- **Frame stepping.** While a video is paused, the two seek buttons beside Play step one frame back
  or forward; hold one to keep stepping. On by default; start the player with
  `PIXELVR_FRAME_STEP=0` to hide it.
  - Stepping back keeps going: the pictures before the shown one are kept and decoded ahead, so only
    the first step back after a pause may take a moment on 4K and 8K videos.
  - The dock works at once while a step is being decoded: Play, seek, the timeline, the other direction.
    Taps made meanwhile count.
- **Music player rework.**
  - Opening a single track plays just that track; **Play Folder** (Options menu on a track or
    folder card) queues the whole folder. `~/Music` now shows in Home and as a **Music** quick
    location in Files.
  - The music screen's own transport buttons are gone: the dock carries play/pause,
    previous/next, **Repeat** and **Shuffle** (remembered across sessions). A bumper tap steps
    tracks; holding a bumper + stick resizes the screen.
  - **Playlists:** `.m3u`, `.m3u8` and `.pls` files open as music queues. Files › **Playlists**
    lists player playlists (`~/Music/Playlists`) alongside linked external files (**Add to
    Playlists** on a playlist file). Queues can be edited (move / remove rows, **Play Next**,
    **Add to Queue**, **This playlist**); **Save** writes back in the original format and
    **Save as new...** creates a player playlist. Existing playlists in
    `~/.config/pixelvr/playlists` migrate on first use.
  - **Gapless playback:** the next track opens during the last 15 s and starts on the exact
    sample after the current one (local files and SMB, SFTP and WebDAV shares; FLAC, WAV, MP3,
    Opus, Vorbis and M4A). Vault tracks, web streams, videos in the queue and tracks of
    20 minutes or more keep the normal track change.
  - **Now Playing:** a format line under the title / artist / album (codec, bit depth and
    sample rate or bitrate, channels). Tracks without embedded art use a `cover.jpg` /
    `folder.jpg` (and similar) from their folder, on SFTP and WebDAV shares once the share is
    idle. Embedded lyrics and `.lrc` files next to the track show in a **Lyrics** tab next to
    the **Queue**, with the current line highlighted and stick scrolling. Not for vault tracks.
  - **Background music:** **Minimize** on the music dock keeps the queue playing in a compact
    mini-player without using one of the three screen slots. It plays on when you open a video,
    until you pause or stop it; with **Pause Playback** (Settings › Playback)
    on it stays paused after you put the headset back on.
  - **Music on a screen makes room:** open a video, a picture or a web page on the screen the
    music is on, and the music moves to the side panel and plays on. "Play on which screen?" shows
    the player with its cover and title there and says what will happen.
  - **The music panel next to the main menu:** Now Playing, Queue and Lyrics also show to the right
    of the main menu while music plays, on every page, so songs you add in Files appear there at
    once. The button at the right end of the menu's music strip slides the panel out or in, as on
    the dock. **Stop** is now left of the playback buttons, a little apart.
  - **A timeline in the main menu's music strip:** the strip at the bottom of the main menu now has
    the same layout as the one on the dock, with a seek bar and the time. Click or drag to seek.
  - **Clearer buttons:** the tabs of the side panel have an icon and a word each.
- **2D-to-3D (experimental).** On for videos on a new install, off after an update; the depth model is included (the
  download is about 12 MB larger). Turns eligible flat mono videos and flat pictures into
  stereo 3D: the dock's **3D: Off / On** pill toggles it, its gear opens six live comfort
  sliders, and the same values are in Settings › Screens › 2D to 3D.
  - **Videos:** on any video screen, one screen at a time; a paused video keeps its own depth
    map.
  - **Pictures** have their own switch, off by default (**Pictures** on that page, or the
    pill while a picture is shown). A picture shows flat at once and turns 3D a moment later;
    a running slideshow prepares the next one ahead. Animated, 180° / 360° and already stereo
    pictures stay as they are.
- **New defaults for a new install.** The screen is 3 m away and curved, with a
  red accent colour; pictures in a slideshow change every 10 s; scrubbing, zooming, recentering and moving a
  controller do not bring up the controls. After an update your settings stay as they were.
- **Screen sizes.** One video on its own is bigger (4.4 m wide at 3 m, about 80° of your view), whatever its
  resolution; wide films in a layout are no longer wider than 16:9 videos, so two or three stay in view. When a
  second screen opens, or only one is left, the screens go to their usual distance and size. **Default Screen
  Size** is gone from the settings: bumper + stick changes a screen's size.
- **Swap Left and Right Eye** is now in the **3D / VR Format** menu instead of the settings: for a 3D video whose
  two pictures are the wrong way round. It applies at once to that video only and is remembered for it.
- **Network discovery.** Files › **Network** finds SMB servers on the local network
  automatically (mDNS, with NetBIOS browsing and avahi as additional sources), including
  servers that vanished from the list after the headset's Wi-Fi slept.
- **Settings picker dialog.** Settings whose choices do not fit their line — more than
  four options, options with their own explanations, or names too long for the current
  Text Size — open a dialog that lists every option with its full explanation.

## Improved

- **VP9 up to 1080p is decoded on the CPU by default.** The Frame's VP9 hardware session
  reported decode errors and made short `.webm` clips jump back on the timeline; bigger VP9
  stays on the hardware decoder. For every codec, a hardware session that reports repeated
  decode errors (3 within 2 s) is replaced by software once, at the current position, and that
  file stays in software until the player restarts.
- **The slideshow progress bar** under a picture is thinner and dimmer, so it distracts less.
- **The music view adapts** to screen size, distance and Text Size (full queue → compact queue →
  cover only) and keeps the active track visible when rows shrink.
- **Track changes no longer flicker** to black. Share tracks show their tags and durations; a
  network or sign-in error pauses the queue on the affected row (Play retries it) instead of
  skipping through the queue; missing tracks are skipped consistently on every share type.
- **Playlist write-back preserves** the original format, row order, entry titles, durations and
  directives (`#EXTVLCOPT` / `#EXTGRP`, numbered PLS fields). PLS sections and keys are parsed
  case-insensitively, playlist file I/O no longer runs on the frame thread, and text playlists
  stay out of folder preview mosaics.
- **Play Folder:** album folders whose only images are cover artwork play as music directly, and
  share folders keep the browser's track order.
- **Dock polish:** the remaining/total time hover highlight is centred on the readout; the 3D
  settings gear is visible and its panel sized for the Text Size, with slider explanations
  wrapped instead of cut.
- **Files rail:** the PLACES/Home overlap is cleared and the Lock Vault spacing aligned.

## Fixed

- A faint dark line under the dock and hub (the compositor sampled a stale UI row just past the
  drawn area).
- Slideshow: a short greenish flash at the bottom right when stepping to the next picture or clip
  should be gone. A picture screen now keeps one screen image across slide changes (each slide draws
  into a part of it), nothing is submitted before it is drawn, and nothing waits for the whole
  graphics device on a slide change any more. With 2D to 3D on, the picture no longer flips flat for a
  moment until the new depth arrives: both eyes stay side by side, flat, until it does - also on the
  frame the first depth map arrives, which used to flip the layout flat for one frame and back. A
  side-by-side or top-bottom file opened on a screen that had 2D to 3D is no longer shown doubled
  (each eye saw both views while the depth state of the previous video was still set), and the screen
  number and the title pill are drawn in each eye's half while the depth map is on its way instead of
  once across the seam between the eyes.
- The same flash when 2D to 3D was switched on or off, or moved to another screen, should be gone too:
  a video screen now keeps its image as well, with room for both eyes from the start.
- Play Folder: opening something on one screen no longer ends the folder playlist of the other
  screens - each screen's folder queue ends only when something else opens on that screen. A step of
  a screen's folder playlist (the next video at a video's end, a bumper tap) no longer takes over the
  UI: it leaves the hub, the keyboard, an open dialog and the selected screen alone, and a step that
  fails says so on its own screen instead of opening Files. Opening the file that is already playing
  on its own from Files ends that screen's playlist like any other deliberate open - only a reload of
  it (a track or format change, the decoder-free reopen) keeps the playlist.
- The "Free the Video Decoder?" question (when something else holds the hardware decoder) can no
  longer go unseen: it shows over an open dialog, a press in the same instant does not answer it,
  and Play asks again while the video is stopped for this reason. Its text now says the video cannot
  play until the decoder is free. Showing over an open dialog no longer breaks that dialog: the
  question underneath keeps its own buttons and answers and comes back when this one is answered.
- The 3D panel's close button drew with the wrong pipeline bound, leaving ghost shapes on the
  dock.
- Background music hand-offs: Next / Previous while paused keeps the track paused, and the
  mini-player follows track changes and queue edits.
- Playlist and queue edge cases: a playlist that lost entries when opened can only be saved as
  new, linked appends add each track once, playlist identity survives migration and queue edits,
  and removing the playing row advances to the next one.
- Failed local thumbnails are retried on the cache worker.
- A paused seek to an empty position keeps the current picture instead of dropping it.
