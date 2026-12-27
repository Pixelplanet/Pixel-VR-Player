# Pool sandbox build (x86_64 Debian, no GPU / VR / headset)

    tools/pool/setup.sh     # apt deps (CI list + distro FFmpeg dev); idempotent, ~70 s first run, instant after
    tools/pool/build.sh     # Release + -DPIXELVR_BUILD_TOOLS=ON into build-pool/, ~40 s on 6 cores (fetches OpenXR/cgltf/stb via git)

`build-pool/` is a build dir (git-ignored by the pool rules: never commit it). Extra args to build.sh go to
`cmake` configure. No source changes were needed for the x86 build.

## Running the tests: tools/pool/test.sh

    tools/pool/test.sh             # --full: every program and mode (the default)
    tools/pool/test.sh --quick     # the fast subset, for after every small change
    tools/pool/test.sh --only music picture ...   # just these programs
    tools/pool/test.sh --jobs N    # cores to use (default: nproc); --build builds first; --keep keeps the scratch dirs

The runner starts the programs in parallel (never more than the cores and memory allow: a program costs 1
core, one that renders with software Vulkan costs 2, and each carries its measured peak memory - the sum over
the running programs may not exceed three quarters of the RAM), gives each its own empty scratch HOME / XDG
folders under a fresh run dir (never the real ones) and PULSE_SERVER=unix:/nonexistent, and prints a table at
the end: program, exit code, seconds, checks / failed / skipped, then the FAIL lines of anything that went
wrong. The exit code is not 0 if a program failed, crashed, timed out, ran 0 checks, or skipped something it
does not skip in this sandbox today. Logs stay in the run dir (printed at the end) when something failed.
Ctrl-C (or SIGTERM) kills the running programs too, with their whole process tree, keeps the run dir and
exits 130.

`music_test` and `picture_test` have wall-clock checks ("... are cheap", under 1 ms; "returns at once",
under 50 ms) that must not see a loaded machine. They run in the solo lane: never next to a program that
renders with software Vulkan (while any solo job runs, the pool starts none and keeps one core of headroom).
They may share the lane with each other and with light programs when they fit with that headroom, like the
old hand-run script's wave did.

### --quick or --full

| | --quick | --full (default) |
|---|---|---|
| what | the fast programs + `music_test --quick` + `picture_test` + `music_shimmer_test --pictures` | everything (29 programs) |
| wall time here (6 cores, no build) | ~50 s | ~6 min |
| use it | after every small change, before committing | before pushing, after changes to rendering, audio, the vault or file handling |

Only in --full (all of it still runs in --full; nothing is deleted):
- `music_test`'s real-time gapless splice (~50 s of playing tones into a capture sink; `--quick` passes
  `--quick` to music_test, which skips that one section - the pure-logic gapless plan checks still run).
  A track change without a gap is only proven by hearing it, in real time.
- `picture_test` runs in the solo lane in both modes: its wall-clock checks must not run next to
  software Vulkan, and in --quick it overlaps `music_test --quick` (as the old hand-run script's wave
  did) rather than the rendering programs, which the lane keeps away.
- the `music_shimmer_test` modes `--check`, `--bar`, `--dock`, `--hub`, `--library`, `--stats`, `--headers`,
  `--lookaround`, `--settings` (software Vulkan at 2160 px per eye) and `slide_change_test` (use-after-free and images
  submitted before they were drawn).

Note: the old hand-run script started `music_shimmer_test --bar` / `--dock` *without* a directory, which
falls through to the measurement table and runs no checks; the runner passes each mode its scratch
directory, so `slideshowBar` and `dockPictures` run their checks now (they are also the reason those two
modes are only in --full).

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
| `fileops_test <scratch dir under ~>` | runs in `test.sh` as `fileops` (--quick and --full), 39 checks |
| `vault_crypto_test <video> <scratch>` | runs in `test.sh` as `vault` (--quick and --full), 16 checks; the runner makes the 5 s clip with ffmpeg |
| `subtitle_sources_test <video folder> <empty work folder>` | runs in `test.sh` as `subsrc` (--quick and --full), via `tools/pool/subtitle_check.sh` (see below), 8 sidecar variants |
| `depth3d_test --self-test` | pass (configure with `-DPIXELVR_ENABLE_DEPTH3D=ON`) |
| `tools/pool/install_check.sh` (script, no build needed) | pass: the 2D-to-3D files through package / install / update / uninstall |

`music_test` and `picture_test` have timing checks ("... are cheap", under 1 ms; "returns at once", under
50 ms) that fail when something else loads the CPU: run them alone, or through `tools/pool/test.sh`, whose
solo lane keeps rendering programs away from them. The `vault` and `subsrc` jobs need the ffmpeg CLI; without
it they exit 77 and the runner flags them.

## Coverage

    cmake -S . -B build-cov -G Ninja -DCMAKE_BUILD_TYPE=Release -DPIXELVR_BUILD_TOOLS=ON \
      -DPIXELVR_ENABLE_DEPTH3D=ON \
      -DCMAKE_CXX_FLAGS="--coverage -DPIXELVR_COVERAGE_BUILD" -DCMAKE_EXE_LINKER_FLAGS="--coverage"
    cmake --build build-cov -j"$(nproc)"

Run the programs from `build-cov/bin` (each with its own scratch HOME, as test.sh does), then `gcovr
--root . --object-directory build-cov --filter "$PWD/src/"`. `PIXELVR_COVERAGE_BUILD` makes
`music_shimmer_test` and `slide_change_test` call `__gcov_dump()` before their `std::_Exit` (which would
otherwise skip gcov's .gcda write); without the define those two builds are byte-for-byte the normal ones.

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
