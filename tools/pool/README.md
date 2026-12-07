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
| `fileops_test <scratch dir under ~>` | pass (0 failures) |
| `vault_crypto_test <video> <scratch>` | pass (0 failures), with a 5 s clip made by `ffmpeg -f lavfi -i testsrc` |
| `subtitle_sources_test <dir with video+.srt> <empty dir>` | **FAIL**: the .srt is found and decrypted (track selected) but no entry is returned by `subtitleAt` scanning 0-3600 s. Not investigated; test not modified. |

Not run (need real files, servers or hardware): `remote_fs_test`, `smb_login_test` (network shares),
`letterbox_test`, `fs3d_test` (media files), `plugin_host_test`, `plugin_pentest`.
The test media needs the `ffmpeg` CLI (`sudo apt-get install ffmpeg`), which setup.sh does not install.

## Network tests
`tools/nettest/run.sh` starts private Samba / SFTP / WebDAV servers in the sandbox and runs the player's network
code against them (about 750 checks, ~3.5 min); see tools/nettest/README.md. It needs `sudo` for the servers.
