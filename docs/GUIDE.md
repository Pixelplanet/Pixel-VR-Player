# Guide

[Back to the main page](../README.md) · [Install, update and uninstall](INSTALL.md)

How each part of Pixel VR Player works. Names in **bold** are written as you see them in the player.

- [The main menu](#the-main-menu)
- [Files](#files)
- [Controllers](#controllers)
- [Watching a video](#watching-a-video)
- [Screens](#screens)
- [180°, 360° and 3D videos](#180-360-and-3d-videos)
- [HDR and TV recordings](#hdr-and-tv-recordings)
- [2D to 3D](#2d-to-3d)
- [Your real room](#your-real-room)
- [Downloads](#downloads)
- [Network shares](#network-shares)
- [YouTube and the web browser](#youtube-and-the-web-browser)
- [Plex and Jellyfin](#plex-and-jellyfin)
- [Music](#music)
- [Pictures and Play Folder](#pictures-and-play-folder)
- [Plugins](#plugins)
- [Watch Together](#watch-together)
- [Script devices (Funscript)](#script-devices-funscript)
- [The hidden vault](#the-hidden-vault)
- [Settings](#settings)
- [What it plays](#what-it-plays)

## The main menu

Press **Menu** on the right controller to open or close the main menu. On its left side are **Files**, **Downloads**, **Settings**
and your web shortcuts (**YouTube** and **Browser** at first). The bumpers switch between them.

The power button next to the PIXEL VR name closes the player. If a download is still running, you can choose **Finish Downloads,
Then Close**.

## Files

The list on the left under PLACES takes you to **Home**, **Videos**, **Music**, **Playlists**, **Network**, your download folder and
**Bookmarks**.

- **Order:** press **Name**, **Newest** or **Largest** at the top. Press the same one again to turn the order around.
- **View:** **Large**, **Grid** or **List**. Which columns the list shows is up to you: Settings > Files & Web > List View Columns.
- **Every folder remembers its own order and view.** A folder you have not changed is sorted by name from A to Z.
- **+ Folder** makes a new folder, **Bookmark** keeps the open one in **Bookmarks**.

Point at a file or folder and press **Y** for its **Options**. Depending on what it is you find there:

- **Play**, **Open**, [**Play Folder**](#pictures-and-play-folder)
- **Download** or **Download Folder** (on network shares)
- **3D / VR Format**
- **Move**, **Copy**, **Rename**, **Delete**
- for music: **Add to Playlist**, **Play Next**, **Add to Queue**
- **Add to Bookmarks**, or **Bookmark This Folder** for a file

Moving or copying a video takes its subtitles and scripts along when they have the same name.

## Controllers

The [table on the main page](../README.md#controls) shows the default buttons. Three ways to see them in the headset:

- **Button Labels** float next to the controller buttons. Click a stick to hide or show them (also in Settings > Controllers).
- **Settings > Controllers > Controller Buttons** lists every button as it is set right now.
- **SteamVR Settings > Controllers > Show Binding On Controllers in VR** shows them on the controllers.

To change a button, use **Manage Controller Bindings** in the SteamVR settings. Chords, long presses and double presses work too.
These actions have no button at first, so you can give them one: Mute, Stop, Bookmarks, Next Screen, Previous Screen, Back 30 s,
Forward 30 s, Lock Screens, Audio Track and 3D Format.

## Watching a video

Open a video in **Files**. The control panel appears below it. **View** on the left controller or **B** hides it, and the trigger
brings it back.

- **Timeline:** point at it for a small preview, click to jump, or hold and drag. The right stick scrubs too, and the picture on the
  screen follows.
- **The time** switches between the total length and the time left when you click it.
- **Tracks** lets you choose the audio track and subtitles. Subtitles come from the video itself or from a file with the same name
  next to it (`.srt`, `.ass`, `.ssa`, `.vtt`, `.sup`). Your favourite languages are in Settings > Playback.
- **Loop** repeats the video.
- **Frame by frame:** pause the video. The two buttons next to Play now go one picture back or forward. Hold one to keep going. Time
  and frame number appear below.
- **Where you stopped** is remembered, also for videos on network shares.
- **Black bars** in the film are cut off by themselves (Settings > Screens > Remove Black Bars).
- **Taking the headset off pauses** the video. Livestreams go on, unless you turn on **Pause Livestreams Too** (Settings > Playback).

**"Free the Video Decoder?"** A video that plays in Steam's own menu, for example on a store page, can keep the headset's video decoder
busy. The player notices it and offers **Free Decoder**. That restarts a part of Steam, and Steam redraws its window.

## Screens

Up to **three screens** can be open at the same time, with videos, pictures, web pages or music. Open a second video and the player asks
**Play on which screen?**

- **Arrange** on the control panel puts them **Side by side**, **Two below, one above**, **Stacked** or as **Main + sides**, on a curved
  or a flat wall. **Snap edges** closes the gaps between them.
- **Unlock** the screens to move them yourself: hold the trigger on a screen and drag. While you hold it, the stick changes distance
  and size. **Lock** them again when you are done.
- **Size:** hold a bumper and push the stick up or down.
- **Distance:** push a stick up or down.
- **Curve** goes from flat to **IMAX Wrap**. The default for new screens is in Settings > Screens.
- **Sound:** each screen has its own volume, and you can let the sound follow the screen you select.
- **X** brings everything back in front of you.

The soft light around the screens is **Screen Glow** (Settings > Screens): **Off**, **Subtle**, **Medium** or **Strong**.

A 180° or 360° video fills everything around you, so it always plays alone.

## 180°, 360° and 3D videos

The player usually finds out by itself how a video has to be shown: from its name, from the information in the file, or from the
picture. If it looks wrong, open the **3D / VR Format** menu with the format button on the control panel. If that button says **3D: Off**
or **3D: On**, use **Tracks** > **Video Format...** instead.

| Choice | For |
| --- | --- |
| **2D** | normal videos |
| **3D SBS**, **3D TB**, **3D FS** | 3D films on a screen: the two pictures side by side, on top of each other, or one after the other |
| **VR180**, **VR180 3D** | half around you |
| **VR360**, **VR360 3D**, **VR360 SBS** | all around you, in 2D, 3D top-bottom or 3D side by side |
| **Fisheye** | round pictures straight from a VR camera: **180°**, **190°**, **200°** or **220°** |
| **Swap Left and Right Eye** | 3D that looks inside out |

Your choice is remembered for that video. For videos in the vault it is not stored.

While you watch a 180° or 360° video:

| Control | What it does |
| --- | --- |
| Stick up / down | zoom |
| Right stick left / right | scrub |
| Left stick left / right | skip 30 seconds |
| Hold a bumper and use the stick | turn and tilt the picture |
| Hold a grip lightly and push a stick up / down (3D only) | **Focus**: up moves the picture farther away, for close-ups that are hard to look at. It starts at 0 with every video |
| **Reset Horizon** on the control panel | puts the picture straight again |

**Names that are understood.** If you name files yourself, one of these words in the name is enough:

| In the name | Shown as |
| --- | --- |
| `360` | 360° |
| `180`, `vr180`, `180x180` | 180° |
| `fisheye`, `fisheye190`, `fisheye200`, `fisheye220`, `rf52`, `mkx200`, `mkx220`, `vrca220` | fisheye with that angle |
| `sbs`, `_lr` | 3D, side by side |
| `_tb`, `_ou`, `3DV` | 3D, top-bottom |

More on fisheye videos: [VR_FISHEYE.md](VR_FISHEYE.md).

## HDR and TV recordings

**HDR films** (HDR10 and HLG) are converted for the headset's display while they play, so they do not look pale and flat. In
Settings > Screens you can turn **Fix HDR Colors** off or choose with **HDR Brightness** between **Darker**, **Normal** and
**Brighter**. A few Dolby Vision files cannot be converted. The player tells you when you open one.

**TV recordings, DVDs and camcorder videos** are often interlaced, which shows as fine comb lines on everything that moves. The player
cleans them up while they play. There is nothing to turn on.

## 2D to 3D

The player can show normal flat videos and pictures in 3D. It guesses how far away things are, on the headset itself. Nothing is
uploaded. This is experimental, so some scenes work better than others.

- The **3D: Off / On** button on the control panel switches it for the video or picture on the screen.
- The gear next to it opens six sliders: **Depth**, **Screen distance**, **Pop-out limit**, **Background depth**, **Smoothness** and
  **Edge softness**. Lower **Depth** or **Pop-out limit** if your eyes feel strained. You see each change at once.
- The same settings are in Settings > Screens > **2D to 3D**, with one switch for **Videos** and one for **Pictures**.
- On a new install it is on for videos and off for pictures. If you updated from a version without it, it starts switched off.
- Only one screen at a time plays a video in 3D. Turning it on for another screen moves it there. Any number of screens can show
  pictures in 3D.
- Videos and pictures that are already 3D, 180° or 360° stay as they are, and so do web pages and animated pictures.

How it works inside: [2D_TO_3D_PROTOTYPE.md](2D_TO_3D_PROTOTYPE.md).

## Your real room

Press **Y** while you watch or listen: everything pauses, your screens turn nearly transparent, and you see your real room through the
headset's cameras. Press **Y** again and it all goes on. This works in 180° and 360° videos too.

**Settings > Room & Passthrough** has:

- **Pause Playback**, **Screens Stay Visible** and **Dim Your Room** for the Y button, and a switch for the button itself.
- **Always Show Real Room** keeps your room around the screens all the time (off by default), and **Real Room Dimming** makes it
  darker. 180° and 360° videos stay surrounded by black.
- **Room Color** for the drawn room: **Midnight**, **Black**, **Slate** or **Warm**.

The cameras are black and white and a bit soft. That is enough for furniture and people, not for reading your phone. The player never gets
the camera picture: SteamVR puts it behind the player's own picture.

## Downloads

Files on [network shares](#network-shares) can be saved on the headset, and so can films from [Plex and Jellyfin](#plex-and-jellyfin), with
the download button on their pages. For a share, point at a file or folder on a share, press
**Y** and choose **Download** or **Download Folder**. The **Downloads** tab in the main menu shows how far everything is.

- **Open a folder with its arrow** to see each file with its own bar.
- **Pause, resume or stop** the whole download or single files while the others go on, with the buttons on their lines or with
  **Y**. A file you resume comes right after the one that is running.
- **Long lists:** point at the list and push the stick up or down to scroll, or grab the bar on the right with the trigger.
- **Play a finished file** while the rest of its folder is still loading.
- **Stop asks** what to do with the files that are already finished: **Keep Files** or **Delete Files**.
- **Open Folder** takes you to the files. **Retry** and **Fetch Missing Files** help after an error.
- **Pause All**, **Stop Active** and **Clear Completed** are at the bottom.

Where downloads go is set in Settings > Files & Web > **Download Folder**: one of the usual folders, the SD card, or any other folder.

## Network shares

**Files** > **Network** shows the SMB servers (Windows, Samba, NAS) that the player finds on your home network, next to the shares you
added yourself. It looks for them in the background, also after the headset's Wi-Fi was asleep.

To add one by hand, choose **+ Add Network Share** and pick **SMB**, **SFTP**, **WebDAV** or **WebDAV (https)**. Enter the address, then
sign in as a guest or with a user name and password. You decide whether the password is saved.

Videos from a share are read up to 256 MB ahead, so short jumps come straight from memory. Press **Y** on a share to edit or delete it.

For developers: servers are found with mDNS (DNS-SD), which the player asks directly, with NetBIOS and avahi as additional sources.

## YouTube and the web browser

A web page opens on a screen like a video. You can move it, resize it, arrange it and open several.

- **It needs Chromium** from Flathub (`org.chromium.Chromium`, in the Discover store). If it is missing, the player offers to install
  it (about 185 MB).
- **Your sign-ins** from Chromium in Desktop Mode work here too, as long as that Chromium is closed.
- **The laser is the mouse.** The trigger clicks, the stick scrolls and **B** goes back. Click a text field and the keyboard opens.
- **The full browser** has tabs, an address bar, your Chromium bookmarks and fullscreen.
- **The control panel works on the page's video:** play, pause, skip and timeline, with a **LIVE** mark for livestreams.
- **Private:** turn on Settings > Files & Web > **Private Browsing** to always open the full browser incognito.

Videos in web pages are decoded by the processor and not by the video chip. Very high resolutions or several web videos at once can stutter.

**Shortcuts.** Settings > Files & Web > **Shortcuts** decides which pages the main menu shows. YouTube, Netflix, Disney+, Prime Video,
Twitch, Plex, Jellyfin, YouTube Music and Browser are prepared, and you can add your own, up to 10 in all. The menu shows the first five
that are switched on. Drag a shortcut by its handle to change the order.

## Plex and Jellyfin

Turn on the **Plex** or **Jellyfin** shortcut (Settings > Files & Web > Shortcuts) and choose a film on the page as you always do. The player
then plays the original file itself, with full quality and all audio and subtitle tracks. Your server only converts what the player cannot
decode.

- **Stop** brings you back to the same page, and your server knows where you stopped.
- **The next episode** starts by itself. A tap on a bumper goes to the previous or next one.
- **Skip Intro** and **Skip Credits** appear when your server knows where they are. The right bumper presses them.

Jellyfin asks for your server's address the first time.

## Music

A track opens in the **music panel** at the right of the control panel and keeps playing while you watch a video or look at pictures. The
panel has **Now Playing**, **Queue** and **Lyrics**. It fades out with the controls, or stays when you pin it.

- **One track or many:** opening a track plays just that track. **Play Folder** in its Options (**Y**) queues the whole folder.
  **Music** under PLACES opens `~/Music`.
- **The strip** under the control panel and the main menu shows the cover, the track and the most important buttons.
- **On a screen:** **Maximize** shows the music on a screen with a large player, **Minimize** sends it back to the panel. If you open a
  video, picture or web page on that screen, the music moves to the panel by itself.
- **Buttons** while music is on a screen: **A** pauses, a tap on a bumper goes to the previous or next track, the D-pad skips 10 seconds
  and changes the volume, the left stick skips 30 seconds.
- **Shuffle** and **Repeat** are remembered.
- **Headset off:** with **Pause Playback** on (Settings > Playback > When You Take the Headset Off), the music stays paused when you put the
  headset on again.

**No gaps between tracks.** The next track is opened during the last 15 seconds and starts exactly where the last one ends. This works for
FLAC, WAV, MP3, Opus, Vorbis and M4A, on the headset and on network shares. Vault tracks, web streams, videos in the queue and tracks of 20
minutes or more change the normal way.

**Covers and details.** Under the title you see the format, for example FLAC, 24 bit, 96 kHz. A track without a cover of its own uses
`cover.jpg`, `folder.jpg`, `front.jpg`, `cover.png` or `album.jpg` from its folder. On SFTP and WebDAV shares that picture appears once the
share is not busy.

**Lyrics** come from the track itself or from an `.lrc` file with the same name next to it. Timed lyrics follow the song. You can scroll
them with the stick and shift them if they are early or late. If there are none, **Search online** looks for them. With Settings >
Playback > **Look Up Lyrics Online** (off by default) the player does that by itself. It sends the artist, title, album and length to
lrclib.net. Lyrics are not for vault tracks: nothing about them is ever sent.

**Playlists.** `.m3u`, `.m3u8` and `.pls` files open as a queue. **Playlists** in Files shows yours.

- The queue shows the playlist's name, and **Edited** after a change. **Save** writes it back in its own format and keeps order, titles
  and lengths, also while Shuffle is on.
- **Save as new...** makes a new playlist in `~/Music/Playlists`. If some entries of a playlist could not be opened, this is the only
  way to save, so that nothing gets lost in the original.
- **Add to Playlist** in the Options of a track or folder adds it to a playlist. A track is never added twice.
- **Add to Playlists** in the Options of a playlist file keeps a link to it, also on a network share. If the file cannot be reached, it is
  marked **unavailable**.
- Playlists never keep passwords or vault files. `.m3u8` files that are video streams open as a video.
- Playlists from old versions (`~/.config/pixelvr/playlists`) move over when you first open **Playlists**. Their tracks stay where they
  are. If a name is already taken, the old one gets `(imported 1)` or another number behind it.

**You don't need any of this?** Turn off Settings > Playback > **Background Music**. Then there is no music in the background, no side panel
and no online lyrics. Music files still open on a screen. Turn it on again and everything is back.

Vault music plays only on a screen, never in the panel.

## Pictures and Play Folder

Pictures open on a screen like a video, from the headset, the vault and network shares. The whole folder comes along.

- **Next and previous:** the control panel, a tap on a bumper, the stick, or the row of small pictures above the control panel.
- **Slideshow:** press **A**. How long each picture stays and whether GIFs and clips repeat is set in Settings > Playback.
- **Turn a picture** with the round buttons in its lower corners. It stays turned. A JPEG gets the usual orientation mark in the file, and
  the picture itself is not changed. For other formats, files that cannot be written and vault pictures, the player remembers it.
- **In 3D:** the **3D: Off / On** button works on flat pictures too, see [2D to 3D](#2d-to-3d). `.webm` clips in a slideshow follow the
  switch for videos.
- 180° and 360° pictures are shown flat.

**Play Folder** is in the Options (**Y**) of a picture, a video, a track or a folder. It plays the pictures as a slideshow, the videos one
after the other, flat and 180° / 360° mixed, or the music as a queue. If there is more than one kind, it asks what you want. A folder that
holds one film counts as that film.

## Plugins

Plugins add things that not everybody needs. Open **Settings** > **Plugins & Logs** > **Install Plugins**, choose one and install it. New
plugins start switched off: turn on **Enabled** on the plugin's page. When there is a newer version, an **Update** button appears on the
plugin's row.

| Plugin | What it does |
| --- | --- |
| **Watch Together** | plays the same video in step with friends |
| **Funscript devices** | moves script devices in time with the video |
| **Sync with MultiFunPlayer / XBVR (DeoVR protocol)** | lets these programs on your PC follow the player |

A plugin learns nothing about vault videos unless you turn on **Use With Vault Videos** on its page. You can also install a `.pvrplugin`
file: open it in **Files**. All plugins are in the
[plugin repository](https://github.com/Pixelplanet/Pixel-VR-Player-Plugins). How to write one is in [BUILDING.md](BUILDING.md#plugins).

## Watch Together

Watch the same video at the same time with friends who are somewhere else. **Everyone needs their own copy of the video.** Only play, pause
and jumps are sent, never the video.

1. Install **Watch Together** (Settings > Plugins & Logs > Install Plugins) and turn on **Enabled**.
2. On the plugin's page look at **Room (tell your friends)**. All of you need the same room name and the same **Server**. The one that is
   already filled in is fine.
3. Enter **Your name**, up to 16 letters.
4. Choose **Join room**. Let everyone join before you start.
5. Everyone opens their own copy of the video. From now on play, pause and jumps reach everyone in the room.
6. When you are done, choose **Leave room**.

**Friends on a PC** can join with the free program Syncplay and VLC or mpv: same server, same port, same room. They should be in the
room before you start, because Syncplay can send everyone back to the beginning when it opens a video late.

Good to know:

- **Who sees what:** the server and the others see your name, the room, and the length and position of your video. The server also sees your
  internet address. Nobody sees the file's name.
- **Never shared:** vault videos, music, pictures and web pages.
- If your copy has another length than your friends' copies, the player tells you. It may be another version of the film.
- If you take the headset off and your player pauses, it pauses for everyone.
- After a restart of the player you are not in the room any more. Join again.
- **Your own server** works too. Fill in **Server** and, if it has one, **Server password**. On your home network the connection may be
  unencrypted, on the internet it has to be encrypted.

## Script devices (Funscript)

The **Funscript devices** plugin plays `.funscript` files that have the same name as the video. Put them next to the video or into the folder
`~/PixelVRPlayer/Funscripts` on the headset. The plugin needs the free program **Intiface Central** on a PC or phone in the same network.

1. Install the plugin and turn on **Enabled**.
2. Start the server in Intiface Central and connect your devices there.
3. On the plugin's page choose **Find Intiface on the network**, or type its address, then **Scan for devices**.

**Stop all devices** stops everything at once. It stays stopped until you press **Resume after Stop** or open another video. **Sync offset**
helps if the device is early or late.

> This plugin was made without a real device to test it on. Please [tell us](https://github.com/Pixelplanet/Pixel-VR-Player/issues)
> how it works with yours.

## The hidden vault

The vault is an encrypted place for private files on the headset (`~/.pixelvr_vault`). It is not listed anywhere, and normal browsing
never shows it.

<details>
<summary><b>How to open it</b> (click to show)</summary>

There is no keyboard and no PIN window, so nobody sees that you open it:

1. Squeeze the **grip** of one controller all the way until it clicks (**Full Press**), and keep holding it.
2. Enter the six buttons of the factory combination:

> *The Swedish pop sensation that won Eurovision in 1974 with "Waterloo"...*
> *...followed by the two classic axes of the 2D Cartesian plane.*

<details>
<summary><i>Just show me the buttons</i></summary>

Hold the grip clicked and press:

> **`A` → `B` → `B` → `A` → `X` → `Y`**

You have 2.5 seconds for each step. The controller rumbles a little with each button.

</details>

**Vault** now appears under PLACES in Files, and **Settings** has a **Vault** page.

- **Your own combination:** Settings > Vault > **Unlock Combination**. If you forget it, it is written down on the headset in
  `~/PixelVRPlayer/logs/session.dat`.
- **Combo Feedback** sets how the controllers rumble while you enter it.
- **It locks itself** when you take the headset off. **When Nothing Happens** also locks it after 2, 5 or 10 minutes.
- **To lock it yourself,** enter the same combination again or press **Lock Vault** in the menu. Everything it showed is wiped from memory.
- **Encrypted:** the files are encrypted (AES-256) and have random names. Their thumbnails are encrypted too.
- **Put files in and take them out** with **Move**, **Copy** and **Move to Vault** in the Options (**Y**). They are encrypted on the way in
  and decrypted on the way out. Matching subtitles and scripts travel with a video.
- **The browser** opens incognito while the vault is open, unless you turn off **Private Browsing While Open**.
- **On the SD card:** **Vault Location** moves the vault to the card and back. The key and the combination stay on the headset. Without the
  card the vault asks for it, and pulling the card out locks the vault.
- **Updating or uninstalling** the player never deletes the vault. Read [this part](INSTALL.md#delete-your-data-too) before you delete
  the player's settings: without its key the vault can never be opened again.

</details>

## Settings

<p align="center">
  <img src="screenshots/settings.jpg" width="80%" alt="A page of the player's settings, with its sections on the left and rows with switches and choices" />
</p>

A line under each setting says what it does. If a setting has many choices, it opens a list that explains
each one.

| Section | What you find there |
| --- | --- |
| **Screens** | distance and curve of new screens, black bars, HDR, 2D to 3D, the glow around the screens |
| **Room & Passthrough** | the Y button, your real room, the color of the drawn room |
| **Playback** | what happens when you take the headset off, languages, subtitles, slideshow, music, lyrics |
| **Files & Web** | download folder, list columns, web shortcuts, private browsing |
| **Menus** | text size, colors, transparency, distance and curve of the menus, when hidden controls come back |
| **Controllers** | button list, labels, laser, rumble, keyboard layout |
| **Plugins & Logs** | plugins, and logs for finding problems |

## What it plays

- **Video:** `.mp4`, `.mkv`, `.mov`, `.webm`, `.m4v`, `.avi`, `.ts`, `.m2ts`, `.mts`, `.wmv`, `.flv`, `.mpg`, `.mpeg`, `.vob`, `.divx`,
  `.xvid`, `.asf`, `.3gp`, `.ogv`, `.f4v` and `.m3u8` streams
- **Music:** `.mp3`, `.flac`, `.m4a`, `.aac`, `.ogg`, `.opus`, `.wav`, `.wma`, `.alac`, `.aiff`, `.ape`, `.mka`
- **Pictures:** `.jpg`, `.png`, `.gif`, `.webp`, `.avif`, `.heic`, `.heif`
- **Subtitles:** `.srt`, `.ass`, `.ssa`, `.vtt`, `.sup`, and the ones inside a video
- **Playlists:** `.m3u`, `.m3u8`, `.pls`

H.264, HEVC, AV1 and VP9 videos use the headset's video chip where it can handle them. Everything else is decoded by the processor, which has
its limits with very large videos. The details are in [BUILDING.md](BUILDING.md#codecs).
