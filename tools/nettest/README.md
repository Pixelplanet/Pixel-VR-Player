# Network test harness (SMB, SFTP, WebDAV)

Runs the player's own network code against real servers, headlessly, and says PASS / FAIL for each check.
Use it whenever `src/net/*`, `src/ui/browser.cpp` (network parts), `MediaEngine`'s network opening or the
share logins change.

    tools/nettest/run.sh                     # everything, ~6.5 min (first run: + ~2 min for apt and the build)
    tools/nettest/run.sh --keep              # leave the servers running afterwards
    tools/nettest/run.sh --no-build          # use the net_test already built
    tools/nettest/run.sh --only delete,sort  # a part (login list sort play download robust thumbs pictures movies turn links delete logs)
    tools/nettest/run.sh --only music        # playlist reads, write-back, links, and tags on all shares
    tools/nettest/run.sh --targets sftp,dav  # some servers (smb-guest smb-secure smb-locked sftp dav)

Exit code: 0 = no check failed; otherwise the number of failed checks (at most 99; 100 = the harness itself could not run, 124 = timeout).
`KNOWN` lines (understood, left alone on purpose; none at the moment) and `INFO` lines (documented behaviour) do not count.

The servers listen on loopback addresses only (Samba on `lo`, sshd and Apache on 127.0.0.3-5). The test
user has a fixed password that is in this repository, so its login shell is `nologin` (or `false`) (SFTP only, no tunnels), its
password is locked whenever the servers are stopped (`servers.sh stop`, and so `run.sh`; `--keep` leaves them
running and the account usable), and `servers.sh clean` removes it. The servers should only run while a test does.

Needs Debian / Ubuntu, `sudo` without a password (or root: the servers switch to the test user per login),
and loopback networking. `setup.sh` installs `samba smbclient openssh-server apache2 apache2-utils ffmpeg`
(and `tools/pool/setup.sh` does the player's own build dependencies). Nothing under `/etc` is changed; the
only system change is one unix user, `pvrtester` (removed by `servers.sh clean`). Everything else is in
`/tmp/pvr-nettest` (`NT_DIR` to move it). Docker is not used.

## Pieces

| file | what |
|---|---|
| `servers.sh start\|stop\|status\|clean` | private Samba (SMB2/3, `127.0.0.1:445`), OpenSSH (`127.0.0.3:2222`, also reachable as `127.0.0.5`), Apache mod_dav with basic auth (`127.0.0.4:8080`). Idempotent. Logs in `$NT_DIR/logs`. |
| `link_probe.cpp` | prints what libsmbclient shows for each entry of a folder (symlink research). |
| `make_tree.sh` | the test tree, built once and copied afresh per server (the tests delete and download). |
| `net_test.cpp` | the test program (`build-pool/bin/net_test`, CMake option `PIXELVR_BUILD_TOOLS`). |
| `run.sh` | setup, build, servers, tree, test, stop. |
| `common.sh` | addresses, ports, user, password (all can be overridden with `NT_*` variables). |

Servers and shares: SMB `guest` (anonymous, public), `secure` (user + password), `locked` (read-only share),
`Filme & Mehr ü` (a share name with spaces, `&` and a non-ASCII letter), `dots-hidden` / `dots-shown` (hidden files, below),
`cancel-lab` (80 folders, reached through a slow relay), the symlink lab shares (see "Symlinks over SMB"); SFTP and WebDAV (user + password). The password is awkward on purpose: `P@ss w0rd:#%20&"é\'x`.
The player side runs with a scratch `HOME` (`$NT_DIR/home-run`): shares, `smb_shares.json` and `known_hosts`
are written there; a real user's files are never touched. Proxy variables are cleared (all traffic is loopback).

## The test tree

Besides the tree below, the SMB share `hostile` (`mangled names = no`, so the server lists names as they are)
holds a file `evil;<line break>!touch nt-pwned-marker #.txt` (also inside a folder): `download/hostile` checks
that the player refuses it and that smbclient never runs the `!` line (marker file in net_test's directory).
It also holds `x" "nt-quote-marker` next to a file `x` (smbclient cannot escape a `"`: passed on, it would save
`x` as `./nt-quote-marker`, a local name the server chose), `semi;bang!.txt` (a `;` name goes to smbclient on
stdin, where a `!` is refused) and a `;` name under five 200-character folders (a stdin line of 1024 bytes or
more would be split): all three are refused with a status that says why, and nothing is written.

Same on every server: folders and files with fixed modification dates (`touch -d`) and sizes from 5 bytes
up; names with a space, `#`, `%` (also a literal `%20`), `'`, `(1995)`, `&`, `é ü 日本`, a decomposed `é`
(macOS style), `;`, `"`, `*`, `?`, `[ ] { } $ ~ @` and a backtick, a leading dot (hidden) and a 210-character
one (the names with `" * ? < > | :` are not testable over SMB: Samba, like Windows, shows them as 8.3 names);
300 files in one folder (listing time); 4 nested levels (`deep/a/b/c/d/`), an empty folder, a folder with a `Subs` folder,
two folders with the same date (tie order), `Link Holder` with a symlink to a folder and one to a file
(SMB and SFTP; not on WebDAV), `Locked (root owned)` (the test user may read it, not delete from it), and
three 3-second 320x240 videos made by ffmpeg: h264 mp4, hevc mkv, and an mp4 with its index at the end.
For network thumbnails: `Long Clips` (40 s 720p h264 mp4 at 3 Mbit/s with the index first and with it last,
40 s 720p hevc mkv, 20 s 4K h264 at 20 Mbit/s; noise keeps the encoder at a realistic rate, ~90 MB in all,
cached in `$NT_DIR/media`), `No Cues` (the hevc clip remuxed through a pipe: an mkv without cues, as a
stream recorder writes it) and `Thumb Change` (a video the test replaces).
Each test derives its expectations by walking the served copy on disk, so adding a name needs no test change.

## What is checked

- **login**: nothing saved -> "needs a user name and password" (nothing listed); user name but no password
  -> asks, and for SMB / WebDAV sends nothing (counted in the server's own log; SFTP may use a key, so it is
  tried); a wrong saved password -> "not accepted" and **never sent again** (counted again after 5 more
  tries); a wrong password typed in the sign-in gets exactly one more try; the right one opens, is saved,
  and `smb_shares.json` holds no plain password and is 0600; Cancel goes back one folder. SFTP host keys:
  first use is trusted and remembered in `known_hosts`; a different key for a known host is refused.
- **list**: every folder of the tree, recursively, on all 5 shares: names, folder or file, address, size,
  modification time (files and folders: the 1.23 fix), video flag, nothing missing or extra, hidden files
  skipped, empty folder, entering 5 levels with `activate()` and the up row, symlinks, the network list.
  Hidden files on SMB are what the **server** marks hidden (FILE_ATTRIBUTE_HIDDEN, from `smbc_readdirplus2` in the
  same pass as names, sizes and dates): `list/hidden` on `dots-hidden` (`hide dot files = yes`, Samba's default:
  dot-files not listed) and `dots-shown` (`= no`: `.dotfile.txt` and `.dotdir` listed); on both, a name matched by
  `hide files` and a file with the hidden attribute stored in `user.DOSATTRIB` (0x22) are not listed. Local, SFTP
  and WebDAV listings hide names starting with a dot.
- **sort**: Name / Newest / Largest, normal and reversed, on four servers: folders first, videos before other
  files, ties A-Z (also reversed); expected orders come from the files on disk.
- **play**: `MediaEngine` opens h264 / hevc / moov-at-end videos and the odd names over each protocol, reports
  size, duration and codec, decodes frames with a real picture and seeks to the middle (software decode).
- **pictures**: the `Pictures` folder over each protocol: its JPEG (EXIF orientation 6), PNG and 3-frame GIF
  are listed, decoded, turned and thumbnailed (upright size, no duration, the right cards); a `.webm` clip is
  listed with them as a video row, joins the slideshow's list (`FolderMediaKind::PicturesAndClips`) but not the
  pictures-only one, and opens through the video path a slideshow uses (320x240, 2 s, frames); a cancelled
  picture read stops at once and the error text carries no name.
- **music** covers share-relative PLS playback, duplicate rows, missing tracks, and tag probes.
  Write-back checks M3U, M3U8, and PLS replacement on SMB, SFTP, and WebDAV. It checks read-only
  locations, the in-place fallback, and availability of external playlist links.
- **turn**: a picture turned by the user is kept for good (docs/PICTURE_VIEWER.md 6.5). In a `Turn Test` folder
  the test makes in each served copy: `writePictureOrientation` adds an Exif block to a plain JPEG (rewrite) and
  edits the tag of a tagged one in place; the on-disk orientation, the unchanged picture data, the kept
  modification time (not over WebDAV: a PUT sets it), no `.pvtmp` left, and a read back through the decoder are
  checked. A file of another size or date is refused as changed; nothing is written while a network video is
  open; a PNG is refused; `PictureOrientationService` writes through its worker; a thumbnail is turned after
  `invalidate`. The read-only share is refused cleanly (the player keeps the turn). A small in-process WebDAV
  server checks `If-Match` / `If-Unmodified-Since`, 412 (changed), 403/405/423 (read-only), 500 and a dead server.
- **download**: files (odd names, 210 characters) and a nested folder with a hidden file arrive byte for byte;
  a missing file fails cleanly; no `.part` left over.
- **robust**: `openRemoteMedia` reads (straight and 46 random seeks) equal the file; unreachable servers and
  missing folders give a message at once and never a sign-in question; play + browse + folder download at
  the same time (libsmbclient is shared between them); the folder size shown before a download (SMB).
- **thumbs** (network thumbnails, `ThumbnailCache::requestRemote` / `requestRemoteFolder`, asked for every
  frame the way `App` does): a picture with a real image, 320x240, 3 s, 25 fps for every video in the top
  folder on 5 shares (h264, hevc mkv, moov at the end, odd names); the long clips: their resolution and
  duration, and what each costs (bytes over the network, time, jumps: `INFO thumbs/cost`, must stay under a
  fifth of the file); the mkv without cues gives its first keyframe (under 7.5% read, not a read-through to
  ~10%); after a restart all come from the disk cache and nothing is opened; a replaced file
  (other size and date) and a touched one (only the date) get a new thumbnail, the old one leaves the disk;
  a user name without password sends nothing (SFTP: one key try), a wrong saved password is tried once and
  never again (server logs), the right one saved later brings the thumbnails; nothing is fetched while a
  network video plays (`netplay::busy()`), the SFTP / WebDAV ones come while it is paused (buffer full) but no
  SMB one is opened until it is closed (its connect would hold the SMB lock a seek needs), and a
  thumbnail being made stops when one starts and is made afterwards. A video that takes 2.5 s to open (an
  in-process server answers late): busy from before the open, nothing fetched meanwhile, one stream counted;
  a failed open leaves none. Local and network side by side: network cards do not wait behind 400 local
  files asked for once (a folder that was left; they are dropped after 10 s), 12 visible local cards go
  first, and a local and a network thumbnail are never decoded at the same time. A server sending 100 kB/s
  (deadline and retry shortened for the test): the thumbnail is given up at the deadline, tried once more,
  then left until the file changes. The decode slot the two workers share: a network thumbnail that waits
  6 s for a long local decode (a named pipe the local worker reads from) is not past its 2.5 s deadline; a
  server that stalls while FFmpeg probes a TS (its reads give the slot back) does not keep a visible local
  card waiting (0.1 s, not the deadline); a TS cut out of a stream, whose I pictures are not IDR and carry
  no recovery point (nothing in it counts as a keyframe), gets a thumbnail, locally and over WebDAV. A
  server that stops sending (an
  in-process HTTP server that holds reads after 1.5 MB, played by a real `MediaEngine`): the stalled read and
  then the empty buffer keep `netplay::busy()` true, nothing is fetched. An SMB port that takes the
  connection and never answers: a thumbnail open or folder listing holds the SMB lock (and the player's exit)
  for ~5 s, not libsmbclient's 20 s, and counts as a network failure (not tried again at once). The queue: a
  file no longer asked for is dropped after 10 s, an unreadable file is tried again only once it changed,
  the SSH connection kept for the next SFTP thumbnail closes 20 s after the work ends (sshd log). Quitting
  while a thumbnail's read is stalled (a WebDAV server that stops sending; a TCP relay to sshd that stops
  passing data): under 3 s (WebDAV) and 9 s (SFTP; its small reads time out after 4 s), not curl's 30 s
  low-speed limit or the SSH connection's 15 s. The disk cache (sparse fake entries): network thumbnails
  not shown for 40 days are removed at start, local ones of that age stay, and over 1 GB the least recently
  shown go (also at start: during a session the cache may grow past it).
  Folder cards: the largest video
  directly in each folder (none without one), one listing per folder, from the disk after a restart
  (no listing), listed again when the folder's date changes or its note is older than a day. Vault shares (WebDAV, the SMB login share and
  SFTP, in a child process with its own HOME and log `player-vault.log`, real `VaultManager` unlock / lock):
  locked, nothing is asked for (the servers' logs); unlocked, thumbnails stored encrypted under keyed names
  in the vault's thumbnail folder (nothing in the normal cache, folder notes encrypted too; SFTP: one login
  per file, no connection kept); locked again, nothing left in memory (files and the folder card, its
  video included) and asking does nothing; locked while a thumbnail's read is held by the server: it stops
  (not a failure) and nothing of it is kept; the log says nothing about them.
  `thumbs/hidden`: the network folder card picks the largest video the server does not hide (`.dotbig.mkv` on
  `dots-shown`, `plain.mp4` on `dots-hidden`; never `attr hidden.mkv`, the largest, hidden by its attribute).
- **links**: `smbScanLinks` on the Samba variants (see "Symlinks over SMB").
- **delete**: a file; odd names (each removes exactly that file); folders with odd names; a nested folder with
  hidden files and folders; no permission (folder and file; the message, nothing blocked, no sign-in asked);
  the read-only share; SFTP symlinks are never followed; refused while a download of it is queued; a
  download of something being deleted is not started; one delete at a time.
  The SMB folder question (`delete/question`, texts word for word: see "The SMB folder delete" below), only for SMB
  folders; `delete/links/<variant>/<share>`: the check, the question, the result and what survives on every Samba
  variant (below); `Link Holder` through the check; `delete/cancel`: Cancel while the check walks 80 folders through
  a relay that delays every request ends the walk at once, nothing more reaches the server, no delete starts.
- **logs**: the whole run's log (stderr) is captured: none of the tree's names, host addresses, the user
  name, the passwords or the served paths may appear; then a sweep with `PIXELVR_LOG_DETAILED=1` shows that
  hosts and names do appear then (and still no password).

## KNOWN / INFO lines

- `INFO delete/smb-*: symlink to a folder / file inside a deleted folder`: records what happens (checked too). The
  link to a folder (its target is beside `Link Holder`) is found by the check and kept: the folder it points to is
  intact. The link to a file has the id, size and date of the file (a "maybe": a hard link looks the same): it is kept
  too (on Samba deleting a file symlink deletes the file it points to), so the result is "Deleted, except 2 items
  (kept)" and `notes.txt` is intact. SFTP removes only the links (checked).
- `INFO delete/links/*wide/wide`, `INFO delete/links/smb1/*`: what the delete did where links cannot be detected
  (it depends on the listing order, so it is recorded, not compared).

## Symlinks over SMB (can the player see them?)

Deleting a folder over SMB also deletes what server-side links inside it point to (Samba follows them and lists
them as ordinary entries). Investigation with Samba 4.22.11 (Debian 13) and libsmbclient 4.22.11. Tools: `servers.sh`
starts five Samba instances (`LINK_VARIANTS`, shares `<variant>-links` / `-nofollow` / `-wide` over the tree
`$NT_DIR/data/smb-links` made by `make_tree.sh`: a real file / folder, a hard link, links to a folder and a file inside,
to a folder beside it, to a folder elsewhere in the share, to a folder and file *outside* the share, a loop (`.`), a
loop pair and a dangling link); `link_probe.cpp` prints what libsmbclient shows per entry
(`g++ -std=c++17 tools/nettest/link_probe.cpp $(pkg-config --cflags --libs smbclient)`); `run.sh --only links` checks the detector.
libsmbclient reuses a connection by host + share name, **not by port**: two servers on one host need different share names.

What libsmbclient shows (smbc_readdir type, readdirplus2 attrs, smbc_stat, `system.dos_attr.*`, `system.*`):

| setup (Samba) | link in the listing? | what a link looks like | detectable? |
|---|---|---|---|
| default (`follow symlinks = yes`, `wide links = no`) | links inside the share: yes, as FILE / DIR; links outside the share, dangling and loop-pairs: **hidden** | type DIR/FILE, attrs 0x10/0x80 (no 0x400), st_mode regular (0100644 / 040755), nlink same as normal (always 1 files, 2 folders: faked), **st_ino = the target's inode**, same size and times as the target; xattrs identical to the target's (`system.dos_attr.mode` is st_mode, `INODE:` same as st_ino); no S_ISLNK, no SMBC_LINK | **partly**: a link to a folder is found by its repeated folder id when the target is in the walked folder, an ancestor (loops), or beside it (parent folder). A file link whose target is visible shows the same id + size + date (but so does a hard link: "maybe"). A link to a folder / file elsewhere in the share: not detectable |
| `follow symlinks = no` | **links not listed at all** (also not openable) | -- | no; deleting the folder then fails at the end: "the folder is not empty" (links are left, nothing outside is touched) |
| `smb3 unix extensions = yes` (with or without follow) | same as default | libsmbclient does not negotiate the SMB3 POSIX extensions: no difference | same as default |
| `wide links = yes` alone | like default (Samba ignores it without the next line) | | same as default |
| `wide links = yes` + `allow insecure wide links = yes` | also links outside the share (folder + file) | same as default; target folder outside: unique id | links outside: only a file link whose target is also visible; folders outside: **not detectable**; this is the dangerous setup for the delete |
| SMB1 only (`client min protocol = NT1` in `$HOME/.smb/smb.conf`; unix extensions on) | same entries as default | no file ids (libsmbclient makes an inode from the **name**), no S_ISLNK, no uid/mode from the unix extensions: **identical to a real entry** | **no**; and a loop is walked to the depth limit through every branch (hence `maxItems`) |
| Windows-style: reparse attribute 0x400 (simulated: Samba never sets it for a link, so `user.DOSATTRIB` 0x410 / 0x420 is stored on plain entries of the share `reparse`) | yes | `readdirplus2` `attrs & 0x400`. Not visible through `smbc_readdir` (type stays DIR / FILE) nor `smbc_stat` / `smbc_getxattr` (they carry the mode, not the DOS attributes) | **yes, reliably** (needs `smbc_readdirplus2`) |

The SMB2 libsmbclient never shows a reparse attribute for Samba links. Common setups:

- **Synology / QNAP / TrueNAS / any Samba with default settings**: the first row. Samba's own defaults are `follow symlinks = yes`,
  `wide links = no` ([smb.conf follow symlinks / wide links, via Samba list threads](https://lists.samba.org/archive/samba/2018-March/214141.html)).
  I could not confirm from vendor documentation what Synology, QNAP or TrueNAS change (UIs for "wide links" / "follow symlinks" exist on some); the
  harness only tests Samba itself. Result: links to a folder in the same folder tree or beside it are detectable, links elsewhere are not.
- **Windows Server**: not tested (no Windows here). Per MS-FSCC a symlink / junction is a reparse point and a directory listing reports
  FILE_ATTRIBUTE_REPARSE_POINT (0x400) for the link itself; Windows servers hand a *symlink* to the client as a "Symbolic Link Error Response"
  when it is opened ([MS-SMB2 2.2.2.2.1](https://learn.microsoft.com/en-us/openspecs/windows_protocols/ms-smb2/f15ae37d-a787-4bf2-9940-025a8c9c0022)),
  so a client that does not evaluate it (Samba's libsmbclient does not) does not follow it, and a delete removes only the link.
  Junctions are resolved by the server inside the share. [Microsoft: symlinks are interpreted by the client](https://www.microsoft.com/en-us/windows-server/blog/2005/10/28/smb2-protocol-what-is-a-symbolic-link).
  The 0x400 part of this is what the simulated `reparse` share checks (that libsmbclient passes the bit on); the Windows behaviour itself is from the specs, unverified here.
  `smb_delete_tree` already deletes a `SMBC_LINK` as the link; for Windows nothing follows, so a warning is only needed for Samba.

### The detector (`smbScanLinks`, `src/ui/browser.cpp`)

Walks a folder like `smb_delete_tree` (depth 24, lock per folder, cancellable) with `smbc_readdirplus2` and counts: entries; links by the reparse
attribute; links by a **repeated folder id** (a folder has one name; confirmed by identical content because btrfs / ZFS volumes under one share
can repeat an id); "maybe" = file ids seen twice with the same size and date. The folder itself, its parent and the parent's entries are
registered first, so a link to the parent or a sibling is found. A link found is not entered (no loops). `run.sh --only links` asserts per
variant what is found and, for the cases above, that it is **not** (default share: `link_far`; `follow symlinks = no`; SMB1; links outside).
`progress` (optional) counts the entries for the "checking" display; `linkPaths` / `keepPaths` say what a delete must leave.

### The SMB folder delete (`Browser::startDeleteCheck`, `networkDeleteQuestion`, `App` "Delete")

Delete on an SMB folder starts `smbScanLinks` on a thread of its own (limit 100,000 entries; the SMB lock per call; the
same guards as the delete: one delete at a time, not while a download reads it, no login known to be missing or
refused). The question shows "Checking the folder... (N items)" meanwhile; Cancel (or closing it) stops the walk,
Yes waits. Then, for example:

    "withlinks/" and 13 items in it are deleted permanently.
    This folder contains 3 links to other folders. They are kept, so what they point to is not deleted.
    Links on the server can't always be detected: what they point to is deleted too.

The last line is on every SMB folder question (files, SFTP and WebDAV questions are unchanged: SFTP never follows links,
WebDAV deletes on the server). "(empty) is deleted permanently." for an empty folder; a check that failed says
"It could not be checked for links (<why>)." and the delete is still offered. The delete skips the detected links
(never entered, never removed) and a folder inside that one of them shares its id with (which of the two names is the
link cannot be told), leaves the folders holding them, and says "Deleted, except 3 links (kept)". "Maybe" links (same
file id, size and date: a hard link or a file symlink, which of the names is the link cannot be told) are kept too, every name
inside the folder; the question gets "N files appear twice under different names (a link or a second name of the same file).
They are kept." (1: "... Both names are kept.") before the last line, and the result counts them: "Deleted, except 5 items (kept)". What `delete/links` asserts on the lab (`withlinks/` deleted):

| Samba setup | check | result | what the links point to |
|---|---|---|---|
| default / smb3 unix extensions (`-links`, and `-wide` without "allow insecure wide links") | 13 items, 3 links kept (`loop`, `link_sibling`, the `link_dir` / `realdir` pair; `realdir/sub/up` is inside the kept pair) + 3 names of one file (`real.txt`, `hardlink.txt`, `link_file`) | "Deleted, except 6 items (kept)" | sibling `plain/` and `realdir/` intact; outside the share intact (link hidden); **`link_far` (elsewhere in the share): its folder is deleted** |
| `follow symlinks = no` | 6 items, no links (none listed) | "Could not delete ...: the folder is not empty" (stops at the first folder holding a hidden link) | all intact |
| insecure wide links (`-wide` with "allow insecure wide links") | 16 items, 3 links kept | "Could not delete ...: a link on the server could not be removed" (Samba refuses to remove a wide link, after its contents went) | kept ones intact; **the undetectable link it stopped at (`link_far` or `link_out_dir`, by listing order) is emptied first** |
| SMB1 | fails: "the folders are nested too deep" (no ids; the loop is followed) | "Could not delete ...: the folders are nested too deep" | **followed links are emptied (here `plain/` via `link_sibling`)**; outside the share intact |

## Sanitizers

    tools/nettest/run.sh --asan      # AddressSanitizer + UBSan, build in build-pool-asan (first build ~3 min)
    tools/nettest/run.sh --tsan      # ThreadSanitizer, build in build-pool-tsan (~150 s run)

Both run the whole suite; `log/sanitizers` fails if the player's log holds a sanitizer report, and a report
that stops the program is echoed by `run.sh`. Last runs: ASan+UBSan 573 passed, no report; TSan 564 passed (older tree),
no report; `--only download,thumbs`: ASan+UBSan 398 passed, TSan 398 passed, no report in the player logs;
after the SMB delete check / hidden files change: `--asan --only list,links,delete` 396 passed, `--asan --only thumbs` 283 passed, no report. TSan needs `tsan.supp`: FFmpeg's libraries are not built with TSan, so without it it reports
5 races between `MediaEngine`'s decode thread and `open()` that sit inside libavcodec / libavutil (not
network code). To see them, set `TSAN_OPTIONS=second_deadlock_stack=1` yourself (run.sh then skips the file).

## What it cannot cover

- Real NAS quirks (Synology / QNAP / Windows SMB, Nextcloud, Jellyfin's WebDAV, SMB1 servers, DFS). A server
  that stalls instead of refusing is only simulated for thumbnails and `netplay` (`thumbs/stall`,
  `thumbs/hung server`, `thumbs/quit`, `thumbs/deadline`, `thumbs/slot`); the other unreachable checks use closed ports,
  which fail at once.
- The Frame's hardware decoder (V4L2 dma-buf), audio, subtitles from the network (not tested here), the VR UI
  (the "refused while the file is playing" guard lives in `App`: reported as SKIP). Network thumbnails are
  tested through `ThumbnailCache` as `App` calls it; the cards themselves (renderer) are not.
- Timing of network thumbnails on a real LAN / NAS (here: loopback, so the numbers below are bytes, jumps and
  CPU time, not network latency).
- Whether symlinks on a *real* Windows / NAS server can be detected: only Samba variants are tested (see "Symlinks over SMB").
- The delete question itself on screen (`App` and the renderer): its texts come from `networkDeleteQuestion`, which is checked.
- Stopping or pausing a transfer in the middle, `davs://` (TLS) and digest authentication, AppleDouble
  files from macOS servers.
- The vault, except vault-share thumbnails (`thumbs/vault`).
- Samba `guest` shares are written to by anonymous users only when the files are world-writable (as on a
  public NAS share); the harness makes them so.

## Run times (x86_64 sandbox, 6 cores)

First run on a bare box: apt ~2 min + player build ~1 min. After that `run.sh` takes ~6.5 min (388 s, 1063 checks): login 12 s
(failed sign-ins are slow, and each check waits for the servers' logs), listing 2 s, sort < 1 s, play ~90 s
(3-second videos decode in real time: 5 shares x 25 opens), download 5 s, robust 7 s, thumbs ~242 s (waits
for the playback pause, the login checks, the stall / hung-server timeouts, the 10 s queue drops, the
deadline retries and the 20 s SFTP idle close; the vault child runs three shares), links < 1 s, delete 12 s
(the delete lab on five Samba setups, the cancel relay), logs 7 s.
`--only` / `--targets` run a part in seconds.

## Network thumbnails: what one costs

`INFO thumbs/cost` lines (loopback, x86_64; per thumbnail: bytes that came over the network, read-ahead
included, time from open to picture, jumps the reader made). Small reads: SMB 64 KiB requests, SFTP 64 KiB
with 1..8 in flight, WebDAV ranges of 256 KiB growing to 4 MB; the frame is a keyframe ~10% in (3..30 s),
as for local files, or the first keyframe when the file's index does not reach that far (an mkv without cues).

| file (size) | SMB | SFTP | WebDAV | jumps |
|---|---|---|---|---|
| 720p h264, index first (15.1 MB) | 192 KiB, 0.02 s | 192 KiB, 0.04 s | 512 KiB, 0.01 s | 1 |
| 720p h264, index last (15.1 MB) | 218 KiB, 0.02 s | 218 KiB, 0.01 s | 538 KiB, 0.02 s | 2 |
| 720p hevc mkv (10.2 MB) | 128 KiB, 0.02 s | 128 KiB, 0.01 s | 512 KiB, 0.01 s | 4 |
| 4K h264 20 Mbit/s (49.2 MB) | 358 KiB, 0.03 s | 384 KiB, 0.03 s | 1024 KiB, 0.03 s | 1 |
| 720p hevc mkv without cues (10.2 MB) | 292 KiB, 0.03 s | 576 KiB, 0.02 s | 256 KiB, 0.02 s | 1 |

The thumbnail decoder takes one keyframe: slice threads only (frame threads read and decoded one more frame
before the first came out), non-key frames skipped, no reordering delay (a decoder that holds the keyframe
back is drained). That took the 4K file from 486 to 358 KiB (SMB; SFTP 512 to 384) and the hevc mkv from 192
to 128 KiB; local thumbnails came out byte for byte the same (15 files: h264 with B-frames and open GOP,
HEVC 8 / 10-bit, VP9, AV1, MPEG-2, TS) with ~40% less CPU (11 files: 0.42-0.50 s before, 0.26-0.28 s now).
Matroska reads its cues on the first seek: a seek to before the start loads them (one jump more for the
hevc mkv, fewer bytes). Without cues FFmpeg would read through to the seek target (~10% of the file, more on
SFTP); the first keyframe is read twice instead (a byte seek back to it after the cue check).
H.264 in which nothing counts as a keyframe (I pictures that are not IDR, no recovery point): after 50
packets without a picture every picture is decoded, and the next I picture comes out (the 7.2 MB test TS over
WebDAV: 2.8 MB; 9 MB if the whole 300-packet keyframe pass ran first). If such a stream uses more than one
reference frame, FFmpeg puts out no picture in any mode (no thumbnail, as before the keyframe-only decoder).
When the container's header gives size, frame rate and duration (mp4, these mkv), FFmpeg's stream probe is
skipped over the network: it decoded the first frames, one more keyframe (4K: 1176 KiB before that, 486 KiB).
WebDAV fetches at least 256 KiB per jump, hence its larger numbers (fewer, bigger requests). A 3-second
320x240 file is read whole (~100 KB); 18-20 of them take 0.1-0.3 s per share. The cost grows with the
keyframe: an 8K file's is several MB. SFTP reuses the previous thumbnail's connection (a handshake each was
0.14 s here: 20 files 2.7 s before, 0.26 s now). SMB opens a connection per file (as playback does).

## Debugging a failure

`run.sh --keep --only <part> --targets <server>` then look at `$NT_DIR/player-default.log` (the player's
log of the run), `$NT_DIR/logs/{smbd.log,sshd.log,apache-access.log}` (Samba is at `log level = 1
auth_audit:3`; raise it in `servers.sh`). `PIXELVR_LOG_DETAILED=1 build-pool/bin/net_test ...` shows names
and addresses in the player log. `servers.sh stop` ends the servers; `servers.sh clean` removes everything.
