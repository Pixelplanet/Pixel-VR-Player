# Network test harness (SMB, SFTP, WebDAV)

Runs the player's own network code against real servers, headlessly, and says PASS / FAIL for each check.
Use it whenever `src/net/*`, `src/ui/browser.cpp` (network parts), `MediaEngine`'s network opening or the
share logins change.

    tools/nettest/run.sh                     # everything, ~90 s (first run: + ~2 min for apt and the build)
    tools/nettest/run.sh --keep              # leave the servers running afterwards
    tools/nettest/run.sh --no-build          # use the net_test already built
    tools/nettest/run.sh --only delete,sort  # a part (login list sort play download robust delete logs)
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
`Filme & Mehr ü` (a share name with spaces, `&` and a non-ASCII letter); SFTP and WebDAV (user + password). The password is awkward on purpose: `P@ss w0rd:#%20&"é\'x`.
The player side runs with a scratch `HOME` (`$NT_DIR/home-run`): shares, `smb_shares.json` and `known_hosts`
are written there; a real user's files are never touched. Proxy variables are cleared (all traffic is loopback).

## The test tree

Besides the tree below, the SMB share `hostile` (`mangled names = no`, so the server lists names as they are)
holds a file `evil;<line break>!touch nt-pwned-marker #.txt` (also inside a folder): `download/hostile` checks
that the player refuses it and that smbclient never runs the `!` line (marker file in net_test's directory).

Same on every server: folders and files with fixed modification dates (`touch -d`) and sizes from 5 bytes
up; names with a space, `#`, `%` (also a literal `%20`), `'`, `(1995)`, `&`, `é ü 日本`, a decomposed `é`
(macOS style), `;`, `"`, `*`, `?`, `[ ] { } $ ~ @` and a backtick, a leading dot (hidden) and a 210-character
one (the names with `" * ? < > | :` are not testable over SMB: Samba, like Windows, shows them as 8.3 names);
300 files in one folder (listing time); 4 nested levels (`deep/a/b/c/d/`), an empty folder, a folder with a `Subs` folder,
two folders with the same date (tie order), `Link Holder` with a symlink to a folder and one to a file
(SMB and SFTP; not on WebDAV), `Locked (root owned)` (the test user may read it, not delete from it), and
three 3-second 320x240 videos made by ffmpeg: h264 mp4, hevc mkv, and an mp4 with its index at the end.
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
- **sort**: Name / Newest / Largest, normal and reversed, on four servers: folders first, videos before other
  files, ties A-Z (also reversed); expected orders come from the files on disk.
- **play**: `MediaEngine` opens h264 / hevc / moov-at-end videos and the odd names over each protocol, reports
  size, duration and codec, decodes frames with a real picture and seeks to the middle (software decode).
- **download**: files (odd names, 210 characters) and a nested folder with a hidden file arrive byte for byte;
  a missing file fails cleanly; no `.part` left over.
- **robust**: `openRemoteMedia` reads (straight and 46 random seeks) equal the file; unreachable servers and
  missing folders give a message at once and never a sign-in question; play + browse + folder download at
  the same time (libsmbclient is shared between them); the folder size shown before a download (SMB).
- **links**: `smbScanLinks` on the Samba variants (see "Symlinks over SMB").
- **delete**: a file; odd names (each removes exactly that file); folders with odd names; a nested folder with
  hidden files and folders; no permission (folder and file; the message, nothing blocked, no sign-in asked);
  the read-only share; SFTP symlinks are never followed; refused while a download of it is queued; a
  download of something being deleted is not started; one delete at a time.
- **logs**: the whole run's log (stderr) is captured: none of the tree's names, host addresses, the user
  name, the passwords or the served paths may appear; then a sweep with `PIXELVR_LOG_DETAILED=1` shows that
  hosts and names do appear then (and still no password).

## KNOWN / INFO lines

- `INFO delete/smb-*: symlink to a folder inside a deleted folder`: records what happens. Samba presents
  a link as the folder (or file) it points to; `smbScanLinks` can often still tell (see "Symlinks over SMB"). Deleting the folder that holds
  the links empties the folder they point to, **deletes the file a file-link points to**, and then fails on
  the holder ("the folder is not empty"): the links stay, dangling. SFTP removes only the links (checked).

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
Not wired into any dialog.

## Sanitizers

    tools/nettest/run.sh --asan      # AddressSanitizer + UBSan, build in build-pool-asan (first build ~3 min)
    tools/nettest/run.sh --tsan      # ThreadSanitizer, build in build-pool-tsan (~150 s run)

Both run the whole suite; `log/sanitizers` fails if the player's log holds a sanitizer report, and a report
that stops the program is echoed by `run.sh`. Last runs: ASan+UBSan 573 passed, no report; TSan 564 passed (older tree),
no report. TSan needs `tsan.supp`: FFmpeg's libraries are not built with TSan, so without it it reports
5 races between `MediaEngine`'s decode thread and `open()` that sit inside libavcodec / libavutil (not
network code). To see them, set `TSAN_OPTIONS=second_deadlock_stack=1` yourself (run.sh then skips the file).

## What it cannot cover

- Real NAS quirks (Synology / QNAP / Windows SMB, Nextcloud, Jellyfin's WebDAV, SMB1 servers, DFS, a server
  that stalls instead of refusing: the unreachable checks use closed ports, which fail at once).
- The Frame's hardware decoder (V4L2 dma-buf), audio, subtitles from the network (not tested here), the VR UI
  (the "refused while the file is playing" guard lives in `App`: reported as SKIP), thumbnails of network
  files (the cache is local-only today).
- Whether symlinks on a *real* Windows / NAS server can be detected: only Samba variants are tested (see "Symlinks over SMB").
- Stopping or pausing a transfer in the middle, `davs://` (TLS) and digest authentication, AppleDouble
  files from macOS servers.
- The vault (no vault is set up; log checks cover only the default and detailed logging).
- Samba `guest` shares are written to by anonymous users only when the files are world-writable (as on a
  public NAS share); the harness makes them so.

## Run times (x86_64 sandbox, 6 cores)

First run on a bare box: apt ~2 min + player build ~1 min. After that `run.sh` takes ~2 min (130 s): login 15 s
(failed sign-ins are slow, and each check waits for the servers' logs), listing 2 s, sort < 1 s, play ~80 s
(3-second videos decode in real time: 5 shares x 25 opens), download 5 s, robust 8 s, delete 4 s, logs 6 s.
`--only` / `--targets` run a part in seconds.

## Debugging a failure

`run.sh --keep --only <part> --targets <server>` then look at `$NT_DIR/player-default.log` (the player's
log of the run), `$NT_DIR/logs/{smbd.log,sshd.log,apache-access.log}` (Samba is at `log level = 1
auth_audit:3`; raise it in `servers.sh`). `PIXELVR_LOG_DETAILED=1 build-pool/bin/net_test ...` shows names
and addresses in the player log. `servers.sh stop` ends the servers; `servers.sh clean` removes everything.
