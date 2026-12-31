<p align="center">
  <img src="assets/hero.png" width="100%" alt="Pixel VR Player" />
</p>

# Pixel VR Player

**A video player for the Valve Steam Frame.** It plays your films, 3D and VR videos, music and pictures, from the headset or from
your home network, on big screens around you. It runs on the headset itself, needs no PC, and is free and open source.

[Install](#installation) · [What it can do](#what-it-can-do) · [Controls](#controls) · [Guide](docs/GUIDE.md) · [Releases](https://github.com/Pixelplanet/Pixel-VR-Player/releases)

<p align="center">
  <img src="docs/screenshots/cinema.jpg" width="100%" alt="A film on a large curved screen with a soft glow around it, and the control panel open below" />
</p>

<sub>The pictures on this page are made with the player's own drawing code and made-up sample content.</sub>

## Installation

### Quick install: one command

On the Steam Frame switch to **Desktop Mode**, open **Konsole**, paste this line and press Enter:

```sh
curl -fsSL https://raw.githubusercontent.com/Pixelplanet/Pixel-VR-Player/main/tools/install.sh | sh
```

It installs the latest version and adds **Pixel VR Player** to your Steam library. If it asks to restart Steam, answer **y**.

**Prefer not to type?** You can also install with the
[headset's web browser](docs/INSTALL.md#option-a-with-the-headsets-web-browser-no-typing-no-pc), from a
[USB drive or microSD card](docs/INSTALL.md#option-b-usb-drive-or-microsd-card-no-typing-no-developer-mode), or
[from your PC](docs/INSTALL.md#option-c-from-your-pc-over-wi-fi-needs-ssh-or-developer-mode).

**To update,** double-click **`Update Pixel VR Player`** on the headset's desktop, or run the same line again. Your settings stay.
[More about updating](docs/INSTALL.md#update) and [uninstalling](docs/INSTALL.md#uninstall).

## What it can do

### Films on screens as big as you like

Watch on a flat or curved screen and make it as large as you want. Up to three screens can be open at the same time, each with its own
video, web page, pictures or music. The player finds subtitles and audio tracks, cuts off black bars and remembers where you stopped.
[More about screens](docs/GUIDE.md#screens)

<p align="center">
  <img src="docs/screenshots/screens.jpg" width="80%" alt="Three screens arranged together, two below and one above, each with a different video" />
</p>

### All your files in one menu

The main menu shows what is in your folders, with a small picture and the length for every video. Sort by name, date or size, choose one of
three views, and press **Y** on a file for more options. [More about files](docs/GUIDE.md#files)

<p align="center">
  <img src="docs/screenshots/files.jpg" width="80%" alt="The main menu with videos as small pictures, their resolution and length, and the power button next to the name" />
</p>

### 180°, 360° and 3D videos

VR and 3D videos open the right way in most cases, because the player looks at the name, the file and the picture. If one looks wrong, pick
the right format once and it is remembered. Fisheye videos (180° to 220°) straight from VR cameras work too.
[More about VR videos](docs/GUIDE.md#180-360-and-3d-videos)

<p align="center">
  <img src="docs/screenshots/vr-format.jpg" width="80%" alt="The 3D / VR Format menu with its formats and the Fisheye row" />
</p>

### HDR films in their real colors

HDR films no longer look pale and flat. The player converts their colors for the headset while they play, and you can make them darker or
brighter. [More about HDR](docs/GUIDE.md#hdr-and-tv-recordings)

<p align="center">
  <img src="docs/screenshots/hdr.jpg" width="80%" alt="The same HDR picture twice: pale without the conversion on the left, with full colors on the right" />
</p>

### Clean TV recordings and DVDs

Older recordings often show comb lines on everything that moves. The player removes them by itself while the video plays.

<p align="center">
  <img src="docs/screenshots/interlaced.jpg" width="80%" alt="Detail of a 1080i recording: comb lines on the left, cleaned up on the right" />
</p>

### Normal videos in 3D

The player can turn normal videos and pictures into 3D while you watch. It works on the headset itself, and nothing is uploaded. This is
experimental and works better in some scenes than in others. On a new install it is on for videos and off for pictures. To see a video flat,
press **3D: On** on the control panel, and it changes to **3D: Off**. [More about 2D to 3D](docs/GUIDE.md#2d-to-3d)

### Your home network and downloads

Play straight from a Windows PC, a NAS or a server. The player finds SMB servers by itself, and you can add SFTP and WebDAV. You can also
download files and whole folders, see how far every file is, and already play the ones that are finished.
[More about network shares](docs/GUIDE.md#network-shares) and [downloads](docs/GUIDE.md#downloads)

<p align="center">
  <img src="docs/screenshots/downloads.jpg" width="80%" alt="A folder download opened with its arrow: it shows how far each file is, and files that are not finished have buttons to pause and stop them" />
</p>

### Music while you watch or browse

Music plays in a panel at your side, with covers, a queue, lyrics and playlists. It keeps playing while you look at pictures or watch
something else, and tracks follow each other without a gap. [More about music](docs/GUIDE.md#music)

<p align="center">
  <img src="docs/screenshots/music.jpg" width="80%" alt="The control panel with the music strip below it and the music panel at the side" />
</p>

### Pictures and slideshows

Look at your photos on a big screen, one by one or as a slideshow. **Play Folder** plays everything in a folder, pictures or videos.
[More about pictures](docs/GUIDE.md#pictures-and-play-folder)

<p align="center">
  <img src="docs/screenshots/pictures.jpg" width="80%" alt="A photo on a screen, with a row of small pictures above the control panel" />
</p>

### YouTube, Plex, Jellyfin and the web

Open YouTube or any other web page on a screen. Films you start in Plex or Jellyfin play in the player itself, in full quality. Web pages need
Chromium, which the player offers to install. [More about the web browser](docs/GUIDE.md#youtube-and-the-web-browser)

### See your real room

Press **Y** and everything pauses while you see your room through the headset's cameras. Press it again to go on. You can also keep your room
around the screens all the time. [More about your real room](docs/GUIDE.md#your-real-room)

<p align="center">
  <img src="docs/screenshots/room.jpg" width="80%" alt="A screen floating in the middle of a living room (a drawn room)" />
</p>

### Watch together with friends

With the **Watch Together** plugin you and your friends watch the same video in step, each with your own copy. Friends on a PC can join too.
Another plugin moves script devices in time with the video. Plugins are extra: you only install what you want.
[Watch Together step by step](docs/GUIDE.md#watch-together) and [all plugins](docs/GUIDE.md#plugins)

<p align="center">
  <img src="docs/screenshots/plugins.jpg" width="80%" alt="Settings, Plugins & Logs, with the plugins Watch Together and Funscript devices" />
</p>

### A private vault

Keep private files in a hidden, encrypted place on the headset. It opens with a secret button combination and locks itself when you take the
headset off. [More about the vault](docs/GUIDE.md#the-hidden-vault)

## New in 1.31

[HDR colors](#hdr-films-in-their-real-colors), [fisheye videos](#180-360-and-3d-videos),
[clean TV recordings](#clean-tv-recordings-and-dvds), [folder downloads](#your-home-network-and-downloads) that show every file, and the
[Watch Together](#watch-together-with-friends) plugin are all new in this version. There is also:

- a **Close Player** button next to the name in the main menu
- **folders that remember** their own order and view
- an **Update** button for plugins
- a **new license:** the GNU GPL, version 3

All changes are on the [releases page](https://github.com/Pixelplanet/Pixel-VR-Player/releases).

## Controls

| Button | What it does |
| --- | --- |
| **Trigger** | choose what you point at; hold to drag |
| **A** | OK in menus; play and pause while watching |
| **B** | one step back; hides the controls while watching |
| **Menu** (right) | open or close the main menu |
| **View** (left) | show or hide the controls |
| **Y** | in menus: **Options** for the file you point at; while watching: see your real room |
| **X** | bring the screens and menus back in front of you |
| **Bumpers** | in menus: previous / next tab; while watching: previous / next video, picture or track of the folder or queue; hold and push a stick up or down to resize the screen |
| **D-pad** | in menus: move; while watching: volume, and 10 seconds back or forward |
| **Right stick** | left / right scrubs through the video, up / down moves the screen nearer or farther |
| **Left stick** | left / right skips 30 seconds, up / down moves the screen |
| **Stick click** | show or hide the names of the buttons next to the controllers |
| **Grip** | squeeze all the way to use the laser with that hand |

In 180° and 360° videos the sticks zoom instead of moving the screen: see
[180°, 360° and 3D videos](docs/GUIDE.md#180-360-and-3d-videos). You can change every button in the SteamVR settings:
see [Controllers](docs/GUIDE.md#controllers).

## Good to know

- **Only for the Steam Frame.** The player is made for this headset.
- **After the SteamOS update of November 2026** you need version 1.11.0 or newer. If an old version does not start any more,
  [update it](docs/INSTALL.md#update).
- **Videos in web pages** can stutter in very high resolutions, because the headset's video chip does not help there.
- **A few Dolby Vision files** cannot be shown in the right colors. The player tells you when you open one.
- **The script device plugin** was made without a real device to test it on.

**Need help or found a problem?** Look into the [guide](docs/GUIDE.md) and
[If something goes wrong](docs/INSTALL.md#if-something-goes-wrong), or open an
[issue](https://github.com/Pixelplanet/Pixel-VR-Player/issues).

## More

- [Guide](docs/GUIDE.md): how everything works
- [Install, update and uninstall](docs/INSTALL.md): every way, also offline
- [Building](docs/BUILDING.md): for developers
- [Plugins](https://github.com/Pixelplanet/Pixel-VR-Player-Plugins): the plugin repository

You are welcome to clone, build and look into the source code, and to contribute on GitHub. To support the work on the player, it will also be
available on **Steam**, where it installs and updates by itself.

## License

Pixel VR Player is free and open-source software. Since version 1.31.0 it is licensed under the
**[GNU General Public License, version 3](LICENSE)** (GPL-3.0-only): you may use, change, share and even sell it, but whoever passes it on,
changed or not, must pass on the source code under the same license.

- **Name and logo** are not part of that license. Versions that others change or sell need their own name and icon:
  **[TRADEMARKS.md](TRADEMARKS.md)**.
- **Plugins** and the kit for writing them (`plugins/`, `browser/mini_json.hpp`) stay under the **[MIT License](plugins/LICENSE)**, so a
  plugin of yours can have any license you like.
- **Version 1.30.0 and older** stay under the MIT License they were released with.

Copyright (C) 2026 Pixelplanet. The player comes without any warranty, as far as the law allows.

The licenses and credits of the libraries it uses (OpenXR, cgltf, stb, OpenVR, FreeType, FFmpeg, PulseAudio, Samba and others) are in
**[THIRD_PARTY_LICENSES.md](THIRD_PARTY_LICENSES.md)**.
