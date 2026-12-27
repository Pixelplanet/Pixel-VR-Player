## Pixel VR Player v1.25.0: your room at a button press, a real music player, 2D to 3D

<!-- Draft: the version number, the tested SteamOS build and the date are final when the release is cut. -->

### 👁 See your room (passthrough)
- **New: press Y to see your real room.** Everything pauses and your screens turn nearly transparent, 180° and 360°
  videos too, for example to grab a drink. Press **Y** again and it all goes on where it was.
- Settings > **Room & Passthrough** sets how much of the screens stays visible, how much your room is dimmed, whether
  playback pauses, and whether the button is on at all.
- **Always Show Real Room** (off by default) keeps your room around flat screens all the time. 180° and 360° videos
  stay surrounded by black.
- The headset's cameras are black and white and a bit soft. That is enough for furniture and people, not for reading
  your phone.

### 🎵 Music
- **New: a music panel at your side.** Music opens in a panel to the right of the control panel instead of taking one
  of your three screens, and it keeps playing while you watch a video or look at pictures. The panel has **Now
  Playing**, **Queue** and **Lyrics**. It fades out with the controls, or stays when you pin it.
- A strip under the control panel and in the main menu shows the current track with a timeline and playback buttons.
- **Maximize** puts the music on a screen, with a new large player. **Minimize** sends it back to the panel.
- **Opening one track plays just that track.** **Play Folder** in its Options menu queues the whole folder. Before,
  opening a track always queued the whole folder.
- **Queue:** drag tracks into another order, remove them, or add more with **Play Next** and **Add to Queue**.
  **Shuffle** and **Repeat** are in the music panel and are remembered.
- **Playlists:** `.m3u`, `.m3u8` and `.pls` files open as a queue. Files > **Playlists** lists yours. **Save** writes a
  playlist back in its own format, **Save as new...** makes a new one.
- **Gapless playback** for local files and network shares (FLAC, WAV, MP3, Opus, Vorbis, M4A). Vault tracks, web
  streams and tracks of 20 minutes or more change the normal way.
- **Lyrics** come from the file itself or from an `.lrc` file next to it. Timed lyrics follow the song, and you can
  shift them if they are early or late.
- **Lyrics from the internet, only if you want them.** If a song has a title and an artist in its
  tags, an empty Lyrics tab has a **Search online** button. With
  Settings > Playback > **Look Up Lyrics Online** (off by default) the player looks them up by itself. It sends artist,
  title, album and length to lrclib.net, and never does that for vault files.
- Covers also come from a `cover.jpg` or `folder.jpg` in the track's folder. A line under the title shows the format,
  for example FLAC, 24 bit, 96 kHz.
- `~/Music` is now in Home and has its own place in Files.
- **You don't need any of this?** Turn off Settings > Playback > **Background Music**. Music files then open on a
  screen.

### 🕶 2D to 3D (experimental)
- **New: watch normal videos and pictures in 3D.** The player estimates the depth while you watch. Everything runs on
  the headset, nothing is uploaded.
- Turn it on or off with the **3D: Off / On** button on the control panel. You see it on flat 2D videos and pictures.
  The gear next to it opens six sliders for depth and comfort. The same settings are in Settings > Screens > **2D to 3D**.
- For videos it is on after a new install and **off after an update**. Pictures have their own switch, which is off.
- On these videos the button takes the place of the format button. To change a video's format, use **Tracks > Video
  Format...**, for example if a 3D video was not recognised.
- It works on one video screen at a time. It does not work on web pages such as YouTube, and videos that are already
  3D, 180° or 360° stay as they are.

### 🎬 Video
- **New: step through a paused video frame by frame.** While a video is paused, the two seek buttons next to Play go
  one frame back or forward. Hold one to keep going. The exact time and frame number appear below.
- **New: the screen itself follows while you scrub**, not just the small preview, so you see where you are going to
  land. In big videos you see fewer pictures on the way.
- **New screen sizes.** A single video now opens larger than before, up to 4.4 m wide, whatever its resolution. Very
  wide films no longer push the screens next to them out of view. When a second screen opens or closes, the screens go
  to a fitting size and distance. Holding a bumper and moving the stick still resizes a screen.
- **Swap Left and Right Eye** moved from the settings to the **3D / VR Format** menu, for the rare 3D video whose two
  pictures are the wrong way round. It applies to that video only and is remembered.
- "Play on which screen?" now shows your screens in their real places, and where the new one will open.
- If the hardware decoder keeps failing on a video, the player switches to software decoding by itself, as long as the
  headset is fast enough for that video. VP9 up to 1080p always uses software, because the hardware had errors with it.

### 🌐 Network shares
- **Bigger buffer:** videos from SMB, SFTP and WebDAV shares now read up to 256 MB ahead (before: 64 MB). Short skips
  forward and back come straight from memory.
- **Thumbnails now load while a network video plays.** Before, they waited until it stopped.
- Servers no longer disappear from Files > Network after the headset's Wi-Fi was asleep.
- A 3D or VR video from a share is now shown correctly, even if it has no thumbnail yet.

### 🖼 Pictures and Play Folder
- The filmstrip has larger pictures, stays open while the next video loads, and goes straight to the last one when you
  pick several quickly.
- The slideshow's progress bar is thinner and calmer.
- The control panel is narrower, so it covers less of your view.

### ⚙ Settings
- **Reworked from the ground up:** Screens, Room & Passthrough, Playback, Files & Web, Menus, Controllers, and Plugins
  & Logs. Each page shows all its settings at once, in groups with a heading.
- Settings with many or long options open a list to pick from.
- The slideshow settings are now under **Playback**, the switches for the logs under **Plugins & Logs**.
- The video and audio track lists are gone from the settings: use **Tracks** on the control panel. Your preferred
  languages are under **Playback**.
- The text size **Huge** is gone. If you used it, you now have **Extra Large**.
- **New defaults for new installs:** the screen is 3 m away and curved, the accent colour is red, slideshow pictures
  change every 10 s, and hidden controls stay hidden while you scrub, zoom, recenter or move a controller.

### 🛠 Fixes
- Fixed a greenish flash in the corner when a slideshow went to the next picture or clip.
- Fixed a faint dark line under the control panel and the main menu.
- Opening something on one screen no longer ends the folder playlist on the other screens, and a playlist's next video
  no longer closes menus or changes the selected screen.
- The "Free the Video Decoder?" question can no longer go unnoticed, and Play asks again while the decoder is in use.
- Thumbnails of local files that failed once are tried again.

### ⚠ After an update
- Your settings stay as they are, with three exceptions: **Default Screen Size** is gone, the text size **Huge** becomes
  **Extra Large**, and the old **Swap Left/Right Eye** switch is ignored. If you had it on, turn it on for each affected
  video in the 3D / VR Format menu.
- 2D to 3D is off after an update, so your videos stay flat until you turn it on.
- The download is larger: about 65 MB (v1.24.0: 39 MB). It now includes the model for 2D to 3D.
- To update, double-click **Update Pixel VR Player** on the headset's desktop.
- Tested on SteamOS 0.5.11.
