# Install, update and uninstall

[Back to the main page](../README.md) · [Guide](GUIDE.md)

- [Install](#install)
- [Installer options](#installer-options)
- [Start the player](#start-the-player)
- [Update](#update)
- [Uninstall](#uninstall)
- [Your data](#your-data)
- [If something goes wrong](#if-something-goes-wrong)

Pixel VR Player runs directly on the **Valve Steam Frame** (SteamOS). It needs no root access, and a PC only if you want to
install from one. The release has everything it needs, its own video decoder library included. Only the
[web pages](GUIDE.md#youtube-and-the-web-browser) need one more program (Chromium), which the player offers to install.

## Install

### One command

On the Steam Frame switch to **Desktop Mode**, open **Konsole** (or connect to the headset with SSH), paste this line and press
Enter:

```sh
curl -fsSL https://raw.githubusercontent.com/Pixelplanet/Pixel-VR-Player/main/tools/install.sh | sh
```

It downloads the latest release, installs it into `~/PixelVRPlayer` and adds **Pixel VR Player** to your Steam library. If it asks
to restart Steam, answer **y**: that marks it as a VR app, so it opens straight into the player. Run the same line again to update.

Prefer not to type anything? Choose one of these:

### Option A: With the headset's web browser (no typing, no PC)

1. On the Steam Frame switch to **Desktop Mode** and open the web browser.
2. Go to the [latest release](https://github.com/Pixelplanet/Pixel-VR-Player/releases/latest) and download **`pixelvr-linux-arm64.tar.gz`**.
3. Open your **Downloads** folder in Dolphin and double-click the `.tar.gz`. If you are asked which app to open it with, pick
   **Dolphin**. It opens like a folder (there is no "Extract" step).
4. Drag the **`PixelVRPlayer`** folder onto the **Desktop** (or right-click it > **Copy**, then right-click the Desktop > **Paste**).
5. Open the `PixelVRPlayer` folder on the Desktop and double-click **`Install Pixel VR Player`** (choose *Execute* if asked).
6. Wait for the message box and click **OK**. Switch back to **Gaming Mode**: **Pixel VR Player** is in your library under *Non-Steam*.

> **Right-click in Desktop Mode = press the thumbstick down (click it).**
>
> The `PixelVRPlayer` folder on the Desktop is only the installer. The app lives in `~/PixelVRPlayer`, so you can delete the
> Desktop folder afterwards. The install log is `~/PixelVRPlayer/logs/install.log`.

### Option B: USB drive or microSD card (no typing, no Developer Mode)

1. Download `pixelvr-linux-arm64.tar.gz` from the [Releases](https://github.com/Pixelplanet/Pixel-VR-Player/releases) page onto a
   USB drive or microSD card.
2. Plug it into your Steam Frame and switch to **Desktop Mode**.
3. Open the drive in Dolphin and double-click the `.tar.gz` (it opens like a folder). Then follow steps 4 to 6 of Option A: drag
   **`PixelVRPlayer`** onto the Desktop, double-click **`Install Pixel VR Player`** there, click **OK**, and go back to Gaming Mode.

### Option C: From your PC over Wi-Fi (needs SSH or Developer Mode)

If SSH is enabled, or Developer Mode is on and your headset is paired, get this repository (**Code** > **Download ZIP**) and run:

- **Windows:** double-click [`tools/install-from-pc.bat`](../tools/install-from-pc.bat) and enter your headset's IP address.
- **macOS / Linux:** run `./tools/install-from-pc.sh`.

The script connects over SSH, installs the app and adds it to your Steam library.

### Offline

Download `pixelvr-linux-arm64.tar.gz` from the [Releases](https://github.com/Pixelplanet/Pixel-VR-Player/releases) page, copy it to
the headset, extract it and run `./install.sh` from the extracted folder. You can also start `run.sh` in that folder without
installing anything.

## Installer options

| Option | Effect |
| --- | --- |
| `--dir DIR` | install somewhere other than `~/PixelVRPlayer` |
| `--version vX.Y.Z` | install a specific release instead of the latest |
| `--update` | always get the latest release from GitHub |
| `--no-steam` | skip the Steam library entry |
| `--restart-steam` | close Steam first, then open it again so the entry appears at once |
| `--uninstall` | remove the app and its Steam shortcut |
| `--force` | install even if the processor is not ARM64 |
| `--help` | show all options |

With the one-line command, options go behind `sh -s --`, as in the [uninstall command](#uninstall) below.

## Start the player

Start **Pixel VR Player** from your Steam library, or from a terminal:

```bash
~/PixelVRPlayer/run.sh                 # opens the in-headset file browser
~/PixelVRPlayer/run.sh /path/clip.mp4  # …or auto-play a specific clip
```

## Update

> [!IMPORTANT]
> **After the November 2026 SteamOS update (build 20261103 or newer) you need Pixel VR Player v1.11.0 or later.** That SteamOS
> update replaced the system's FFmpeg 7 with FFmpeg 8, and every earlier release fails to start on it
> (`libavformat.so.61: cannot open shared object file`). Since v1.11.0 the player brings its own FFmpeg, so later SteamOS updates
> cannot break it this way again.

An update replaces only the app. [Your data](#your-data) stays. Choose one way:

### 1. On the headset, without typing

1. Switch your Steam Frame to **Desktop Mode** (in the Power menu).
2. Double-click the **`Update Pixel VR Player`** icon on the Desktop. The updater downloads the latest release, checks it
   (SHA-256) and installs it over the old one.
3. When it says it is done, switch back to Gaming Mode and start the player.

You can also open `~/PixelVRPlayer` in Dolphin and double-click `update.sh`.

### 2. From your PC over Wi-Fi

- **Windows:** double-click [`tools/update-from-pc.bat`](../tools/update-from-pc.bat), enter your Steam Frame's IP address and press Enter.
- **macOS / Linux:** run `./tools/update-from-pc.sh` and enter your headset's IP address.

### 3. One command on the headset (Konsole or SSH)

```bash
~/PixelVRPlayer/update.sh
```

Or run the installer again:

```bash
curl -fsSL https://raw.githubusercontent.com/Pixelplanet/Pixel-VR-Player/main/tools/install.sh | sh
```

### 4. USB drive or microSD card (offline)

1. Download `pixelvr-linux-arm64.tar.gz` from the [Releases](https://github.com/Pixelplanet/Pixel-VR-Player/releases) page to a
   USB drive or microSD card.
2. Plug it into your Steam Frame and open it in Desktop Mode.
3. Open the archive, copy the `PixelVRPlayer` folder to the Desktop and double-click **`Install Pixel VR Player`** (or run
   `./install.sh` in it). It always updates `~/PixelVRPlayer`.

## Uninstall

### On the headset (Desktop Mode)

1. Open the **`PixelVRPlayer`** folder in your home folder.
2. Double-click **`Uninstall Pixel VR Player`**.
3. Answer `y` in the window that opens.

The same from a terminal (Konsole or SSH):

```bash
~/PixelVRPlayer/uninstall.sh
```

If the folder has no uninstaller (installs older than v1.19.1) or is already gone, this one command does the same:

```bash
curl -fsSL https://raw.githubusercontent.com/Pixelplanet/Pixel-VR-Player/main/tools/install.sh | sh -s -- --uninstall
```

This removes:

- the application folder (`~/PixelVRPlayer`; your `Funscripts` folder in it is kept)
- the shortcut in Steam's library (`shortcuts.vdf`)
- the player's Steam artwork in `~/.steam/steam/userdata/*/config/grid/`

**If you have files in the [vault](GUIDE.md#the-hidden-vault)**, the uninstaller says so and (from a terminal) asks whether to keep
the vault encrypted or to **decrypt it into `~/PixelVR Vault`** first. A kept vault stays encrypted: it opens again only with
`~/.config/pixelvr/vault.key` and your unlock combination, which stays written down in `~/PixelVRPlayer/logs/session.dat`.

### From your PC over Wi-Fi

- **Windows:** double-click [`tools/uninstall-from-pc.bat`](../tools/uninstall-from-pc.bat) and enter your headset's IP address.
- **macOS / Linux:** run `./tools/uninstall-from-pc.sh`.

This way nothing is asked about the vault: it stays on the headset, still encrypted. To decrypt it first, uninstall on the headset.

### Delete your data too

Uninstalling keeps your settings, thumbnails and vault, so you lose nothing if you install the player again.

> [!WARNING]
> `~/.config/pixelvr` holds `vault.key`. Without it the encrypted vault can never be opened again, not even with the right
> combination. Decrypt the vault first (uninstalling on the headset offers it) or move its files out in the player.

To erase all settings, thumbnails **and the vault** from the headset for good, run:

```bash
rm -rf ~/.config/pixelvr ~/.cache/pixelvr ~/.pixelvr_vault
```

If you moved the vault to the SD card, its folder `.pixelvr_vault` on the card stays. Delete it there too.

## Your data

Updating and uninstalling leave these alone. They are outside the application folder:

| What | Where |
| --- | --- |
| Settings | `~/.config/pixelvr` (`settings.conf` and others) |
| Network shares and their saved passwords | `~/.config/pixelvr/smb_shares.json` |
| Bookmarks | `~/.config/pixelvr/bookmarks.json` |
| Where you stopped watching, and the format chosen for a video | `~/.config/pixelvr/playback_state.tsv` |
| Your music playlists | `~/Music/Playlists` |
| Thumbnails | `~/.cache/pixelvr` |
| The encrypted vault | `~/.pixelvr_vault`, or `.pixelvr_vault` on the SD card if you moved it there |

## If something goes wrong

- **The install log** is `~/PixelVRPlayer/logs/install.log`.
- **The player's log** is `~/PixelVRPlayer/logs/run.log`. It names no files, folders, addresses or titles unless you turn on
  Settings > Plugins & Logs > **Detailed Logs**. Turn that off again before you share a log.
- **Something else?** Open an [issue](https://github.com/Pixelplanet/Pixel-VR-Player/issues) and say which version of the player and
  of SteamOS you have.

Building the player yourself is described in [BUILDING.md](BUILDING.md).
