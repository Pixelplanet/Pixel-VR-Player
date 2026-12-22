# Pool sandbox build (x86_64 Debian, no GPU / VR / headset)

    tools/pool/setup.sh     # apt deps (CI list + distro FFmpeg dev); idempotent, ~70 s first run, instant after
    tools/pool/build.sh     # Release + -DPIXELVR_BUILD_TOOLS=ON into build-pool/, ~40 s on 6 cores (fetches OpenXR/cgltf/stb via git)

`build-pool/` is a build dir (git-ignored by the pool rules: never commit it). Extra args to build.sh go to
`cmake` configure. No source changes were needed for the x86 build.

## Differences from the headset release build
- Uses Debian trixie's FFmpeg 7.1 (system libav*), not the bundled FFmpeg 8.0 from `third_party/ffmpeg`
  (no `PIXELVR_EMBED_FFMPEG_DIR`): no V4L2-M2M dma-buf zero-copy decode, software decode only.
- x86_64, no GPU: the player compiles/links but cannot run (no Vulkan device / OpenXR runtime).
- PulseAudio dev files are installed but there is no sound server: "audio unavailable, video-only".

## Test tools run here (binaries in build-pool/bin)
| tool | result |
|---|---|
| `log_redact_test 2>/dev/null` | pass (exit 0, "all ok") |
| `ui_color_test` | pass (ALL OK) |
| `subtitle_pick_test` | pass (83 checks, 0 failed) |
| `power_monitor_test` | pass |
| `decoder_policy_test [<video>]` | pass (58 pure checks; 60 with a clip: opens + plays 1.5 s through the MediaEngine, optional 2nd arg = expected codec name) |
| `fileops_test <scratch dir under ~>` | pass (0 failures) |
| `vault_crypto_test <video> <scratch>` | pass (0 failures), with a 5 s clip made by `ffmpeg -f lavfi -i testsrc` |
| `subtitle_sources_test <video folder> <empty work folder>` | pass, via `tools/pool/subtitle_check.sh` (see below) |
| `depth3d_test --self-test` | pass (configure with `-DPIXELVR_ENABLE_DEPTH3D=ON`) |
| `tools/pool/install_check.sh` (script, no build needed) | pass: the 2D-to-3D files through package / install / update / uninstall |

`music_test` has timing checks ("... are cheap", under 1 ms) that fail when something else loads the CPU: run it alone.

Not run (need real files, servers or hardware): `remote_fs_test`, `smb_login_test` (network shares),
`letterbox_test`, `fs3d_test` (media files), `plugin_host_test`, `plugin_pentest`.
The test media needs the `ffmpeg` CLI (`sudo apt-get install ffmpeg`), which setup.sh does not install.

## Network tests
`tools/nettest/run.sh` starts private Samba / SFTP / WebDAV servers in the sandbox and runs the player's network
code against them (about 750 checks, ~3.5 min); see tools/nettest/README.md. It needs `sudo` for the servers.

## subtitle_sources_test: the right invocation
It takes two **folders**, not a video and a subtitle file: `subtitle_sources_test <folder with ONE video and its sidecars> <empty work folder> [--expect <text>]`.
The sidecars must be named like the video (`clip.mp4` + `clip.srt` / `clip.de.vtt` / `clip.ass`). It encrypts copies into the work folder
with a throwaway key and reads the sidecars back through the vault path. `tools/pool/subtitle_check.sh` does all of it (needs the `ffmpeg` CLI):
generates a 5 s clip and runs LF / CRLF / UTF-8 BOM / BOM+CRLF / non-ASCII `.srt`, `.vtt` (LF, CRLF) and `.ass`; all pass.

The earlier "FAIL, nothing found in 0-3600 s" was a bug in the *tool*, not the player and not x86/FFmpeg 7.1: the distro build has libass, so a
text track is drawn as a picture by libass's worker thread. `subtitleAt()` then returns no text unless called with `evenIfDrawn=true`, and
`subtitlePictureAt()` answers asynchronously unless called with `wait=true` (the player asks every frame, so it does not need to wait). The
tool called both with the defaults and scanned 14400 moments in microseconds. It now asks for the entries with `evenIfDrawn`, waits for the
picture, and prints both (`first entry at 1.00 s: Hello world; picture 304x66`).
