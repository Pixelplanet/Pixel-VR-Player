# Fisheye and wide-angle VR video: research and build plan

Status: plan only, no product code yet. Written 2026-12-27. Meant for the release after the next one.

**Certainty marks:** **[O]** official document or source code, read directly. **[O~]** official page, but seen
only through a web search summary (the site was not reachable from the build machine). **[S]** several
independent projects or players agree. **[1]** a single claim. **[C]** our own conclusion. Numbers like (7)
point to the sources at the end. No code was copied; facts and formulas only.

## 1. Formats in real use

| Format | Comes from | Certainty |
|---|---|---|
| Fisheye 180 | converted files; `F180` names; passthrough tools | [S] (5, 8, 11) |
| Fisheye 190 | Canon RF 5.2 mm dual fisheye (EOS R5 / R5C) | lens angle [O~] (12), use [S] |
| Fisheye 200 | iZugar MKX200 3.8 mm (Micro Four Thirds, e.g. Z CAM); Insta360 EVO | [S] (13, 14); EVO [1] (10) |
| Fisheye 220 | iZugar MKX220 / "MKX22" 3.25 mm; "VRCA220" adapter lens (Z CAM K1 Pro) | [S] (7, 14); K1 Pro [1] |
| Equirect narrower than 180 | Canon RF-S 3.9 mm (144°, equidistant lens) | [O~] (15) |
| Equirect wider than 180 | nothing found in common use; container metadata can express it | [C] |
| Apple Immersive / wide-FOV (about 210°) | parametric projection in MV-HEVC; a different system | [O] (1), out of scope |

- Sizes: usually a 2:1 frame with two square eyes: 8192x4096, 7680x3840, 5760x2880, 5800x2900, 4096x2048
  [S] (9, 13, 16). These are the same sizes as VR180 equirect, so **the size never tells fisheye from
  equirect** [C].
- Camera originals differ: Canon records the pair in a 8192x4320 frame, with the eyes the wrong way round
  until converted [O~] (12), [1] (10). Canon's own tool exports equirect 180, not fisheye [O~] (12).
- Picture in the eye: a centred round picture inscribed in a square, black outside (or passthrough masks,
  section 7) [S] (9, 16).
- The angle is the lens angle across the circle's diameter: with a square eye, across the full width of the
  eye's half [S] (9, 10).
- Cropped circles (flat at top and bottom) exist in camera originals [1] (14). For eyes that are not square
  it is unclear which side carries the angle: shorter side ([1], one search summary of 18, not confirmed by a
  second search) or longer side ([1], 10).

## 2. 3D or 2D

- Fisheye files are nearly always 3D side by side, left eye first; lens names imply it [S] (6, 8).
- Top-bottom and mono exist (player tags `TB_180_FISHEYE`, `2D_190_FISHEYE` [O~] (19)); they are rare [C].
- Right eye first: raw Canon footage; files tagged `_RL` [S] (12, 16); containers can say so (section 5).
- Other packings (MV-HEVC second view, mesh per eye) need more than a new shader and are not planned [C].

## 3. File name tags

Tags are not case sensitive. HereSphere wants `_`, `-` or a space before a tag [O~] (7).

| Tag | Angle | More than a plain fisheye? | Who reads it |
|---|---|---|---|
| `FISHEYE` alone | 180 | no | DeoVR `_fisheye` [O~] (5); several [S] |
| `FISHEYE180/190/200/220`, `Fisheye_200`, `200_FISHEYE` | as written | no | DeoVR (190), Skybox [O~] (5, 19); others [S] (8, 16) |
| `F180`, `180F` | 180 | no | HereSphere [O~] (6, 7); [S] (8, 11) |
| `RF52` | 190 | DeoVR has an own mesh for it; a correction is unconfirmed [1] | DeoVR, HereSphere [O~] (5, 7) |
| `MKX200` | 200 | yes, DeoVR says "MKX lens correction" [O~] | DeoVR, HereSphere, SLR names [S] |
| `MKX220`, `MKX22` | 220 | yes [C, as MKX200] | HereSphere [O~] (6, 7); DeoVR tutorial [O~] (13) |
| `VRCA220` | 220 | yes, "VRCA lens correction" [O~] | DeoVR, HereSphere [O~] (5, 7) |
| `ALPHA` | none | passthrough mask in the corners (section 7) | DeoVR [O~] (5); [S] |

- A fisheye or lens tag **wins over** `180`, `180x180` or `VR180` in the same name; names such as
  `..._LR_180_FISHEYE_F180_alpha` are normal [S] (8, 9, 10).
- A lens tag implies side by side unless the name says otherwise [S] (6, 8).
- Layout words: `SBS`, `LR`, `3DH`; `TB`, `OverUnder`, `3DV` [O~] (5).

## 4. Lens curves

Plain equidistant: image radius `r = f * theta` (theta = angle from the lens axis).

**No usable measured curve was found for RF 5.2 mm, MKX200, MKX220 or VRCA220.** No coefficients are
proposed here.
- RF 5.2 mm: one careful write-up calls it close to linear and applies no correction [1] (20). An MIT preset
  uses all-zero coefficients, i.e. equidistant [1] (10).
- MKX / VRCA: DeoVR and HereSphere have built-in corrections, not published [C]. DeoVR also takes four user
  coefficients from a Gyroflow calibration [O~] (18).
- The public Gyroflow profile database is CC0-1.0, so usable, but no file name in it (about 9 800 entries) is
  one of these lenses [O] (21).

So the error of using equidistant on the real lenses is **unknown**. For scale, this is the error if a lens
followed another ideal curve with the same circle edge (computed here, degrees, + = drawn too far out):

| Real curve, lens angle | 60° | 80° | 90° | 95° | 100° |
|---|---|---|---|---|---|
| equisolid, 190 | +4.4 | +2.8 | +1.1 | 0 | outside |
| equisolid, 200 | +5.3 | +3.9 | +2.3 | +1.2 | 0 |
| equisolid, 220 | +7.1 | +6.3 | +5.0 | +4.0 | +2.9 |
| stereographic, 200 | -11.6 | -9.6 | -6.1 | -3.4 | 0 |
| **wrong angle only:** 190 shown as 180 | -3.2 | -4.2 | -4.7 | -5.0 | outside |
| 200 shown as 180 | -6.0 | -8.0 | -9.0 | -9.5 | -10.0 |

These are illustrations, not measurements. Today's behaviour (fisheye read as equirect) is far worse: one
project measured 7° mean and 27° maximum for a 190 file [1] (9). Fisheye with the right angle removes the
large errors; the lens curve is a second step [C].

## 5. Metadata: when can the angle come from the file?

| Carrier | What it can say | What FFmpeg 8.0 exports (2, 3) |
|---|---|---|
| MP4 `sv3d`/`equi` bounds (22) | equirect span, horizontal and vertical | `AV_SPHERICAL_EQUIRECTANGULAR[_TILE]` + `bound_*` |
| MP4 `sv3d`/`mshp` mesh (22, 23): Google VR180 cameras | the real lens shape per eye | **nothing** ("Unknown projection type") |
| MP4 `st3d` | 0 mono, 1 TB, 2 SBS; 3 custom, 4 right-left | only 0, 1, 2; 3 and 4 are dropped |
| `camm` track (23) | camera motion only, no projection | not relevant |
| Apple `vexu`/`proj` | `rect`, `equi`, `hequ`, `fish`, `prim` (parametric) | the matching `AVSphericalProjection` value |
| Apple `hfov` | horizontal field of view | `AVStereo3D.horizontal_field_of_view` (1/1000°) |
| Matroska `Projection` (4) | rectangular, equirect + bounds, cubemap, mesh | equirect and cubemap; **mesh is dropped** |
| Matroska `StereoMode` (4) | layout and eye order | `AVStereo3D.type` + `AV_STEREO3D_FLAG_INVERT` |
| old V1 XML `uuid` box | equirect, stereo left-right / top-bottom | equirectangular |

All [O]. `AVSphericalProjection` in 8.0: equirectangular, cubemap, tile, half equirectangular, rectilinear,
fisheye, parametric immersive. The sandbox's 7.1 has the same list up to fisheye; 7.1 lacks parametric [O].

- **The angle comes from the file only** with equirect bounds, or Apple `fish` / `hequ` / `equi` plus `hfov`.
  None of the lens names in section 3 has a metadata form [C].
- Real files mostly carry nothing, and what they carry is often wrong: one survey found 180 SBS files
  marked "equirectangular" without bounds (= 360), and one marked 2D [1] (16).

**Gaps in our code today** (`formatFromMetadata`, `stereo_detect.cpp`):
1. Cropped equirect wider than about 216° counts as 360 (220°: cropped share 0.389, the limit is 0.4).
2. `AV_SPHERICAL_HALF_EQUIRECTANGULAR` and `AV_SPHERICAL_FISHEYE` are ignored.
3. The invert flag is ignored: a right-left Matroska file plays with swapped eyes.
4. Not metadata, but related: the size guess runs **before** metadata, and `_3DV` (top-bottom) is read as
   side by side because it contains `3d`.

## 6. Detecting fisheye from the picture (assessment only)

Two round pictures with black corners are easy to see in a bright scene, but **not reliable enough to switch
the format by itself** [C]:
- 180 equirect files with a rounded or soft mask pass the same "disc" test. One project reports every such
  disagreement it checked by eye was one of these [1] (16).
- Dark scenes, fades and logos between the circles give false answers either way; passthrough masks fill the
  corners; cropped circles are not discs.
- The picture cannot tell 180 from 190 or 200. That project reads a burned-in watermark for it (16).

## 7. Passthrough with a mask in the corners (assessment only)

- Fisheye SBS, usually 190°, name often ends `_alpha`. The mask of each eye is **red** shapes in the corners
  outside the circles, in several pieces [S] (9, 16, 17).
- Geometry from one project [1] (17): the mask is the eye's picture at 40 %; the left eye's mask is centred on
  the frame's top middle, the right eye's on its corner, wrapping round the edges.
- Today such a file shows bent, with red blobs. With a fisheye mapping that draws only inside the circle and
  never samples outside it, **it shows correctly, without passthrough**. That is all we need now [C].

---

# Build plan

## 8. Model

`ProjectionMode` and the numbers 0 flat, 1 = 360, 2 = 180 stay as they are. Three values are added next to
them:

| Value | Meaning |
|---|---|
| `lens` | 0 equirect, 1 fisheye (only with projection 2) |
| `hAngle` | degrees; 0 = the projection's own (360 or 180) |
| `vAngle` | degrees, equirect only; 0 = 180 |

So every `projection != 0` and `== 2` check keeps working. A 220° equirect is projection 2 with `hAngle` 220.
Keep them in one small struct (say `LensShape`) with pure functions in a header, as `vr_names.hpp`.

| Where | Change |
|---|---|
| `util/vr_names.hpp` | `lensFromName()`: the table in section 3, matched on whole words (split at anything not a letter or digit). `is_vr180_text` also says yes for lens words, so `x_MKX200.mp4` no longer opens flat. `rf52`, `mkx200` alone imply SBS in `stereoFromName`; `3dv` means TB |
| `media/stereo_detect.cpp` | `FormatHint` gets `lens`, `hAngle`, `vAngle`: bounds give the spans; `HALF_EQUIRECTANGULAR` = 180; `FISHEYE` = lens 1; `hfov` only with those two or equirect; invert flag = swap. `hfov` alone must not count as "mono" |
| `app.cpp` detection | `detect_format`, `loadMedia`, `finishLoad`, `looksImmersive` carry the struct; `ScreenState` gets it; applied with `applyFormat` |
| renderer | `setLensShape()` next to `setProjectionMode()`; `SpherePush` as in section 10 |
| `playback_memory` | section 11 |
| thumbnails | card / filmstrip crop for fisheye: width share `90 / hAngle`, height share `50.6 / hAngle` (the centre 90° x 50.6°). Wide equirect: divide by the real spans. No change to the cache file format; cards already cached keep the old crop |
| badges, dock pill | `F190 3D`, `F200` ... for fisheye; `VR180` / `VR360` unchanged |
| passthrough, look-around, zoom | no change (projection is still 2) |

**Order of trust**, per value (a higher source that says nothing does not block a lower one):

1. Chosen by hand and remembered.
2. Name. A lens or fisheye tag beats `180`. **A plain `180` name stays VR180 equirect**, whatever metadata says.
3. Metadata, only if it fits the frame: the eye left by the stereo split must have about the shape the claim
   needs (a "360 mono" claim on a 2:1 frame of two square eyes is rejected). Metadata may fill in the angle of
   a name that only says `fisheye`.
4. Size guess: VR180 **equirect** only, never fisheye.

Step 3 before 4 changes today's order, so it needs the fit rule and tests with wrongly tagged files.

## 9. What changes for users (behaviour)

- Names with `fisheye`, `F180` or a lens word now open as fisheye. Today `fisheye` opens as VR180 equirect.
- A file whose format was once chosen by hand keeps that choice.

## 10. Shaders (`video_sphere.frag` and `sphere.frag`, same maths)

**Push constants** are 128 bytes, the size every Vulkan device must support, so do not grow them. Repack
`mode`: `x` = 1 (360), 2 (equirect front), 3 (fisheye); `y` = stereo + 4 * swap + 8 * eye; `z`, `w` = the
horizontal and vertical angle in radians.

```
d = normalize(vDir)                      // forward = -z, up = +y
d = rotate d about y by +-shift/2        // Focus, by the displayed eye; same as today's lon += shift/2
fisheye:  theta = atan(length(d.xy), -d.z)          // 0 .. pi, fine behind the viewer
          dir   = d.xy / length(d.xy)               // (0,0) if the length is 0
          q     = dir * theta / (angle / 2)         // |q| = 1 is the circle's edge
          p     = (0.5 + q.x/2, 0.5 - q.y/2)        // square eye; else shrink along the longer side
equirect: p = (lon / hAngle + 0.5, 0.5 - lat / vAngle); outside [0,1] = black; wrap u only for 360
texture  = eyeOrigin + p * eyeSize                  // eye = source eye after swap
```

- The circle is inscribed in the eye's shorter side, centred. For square eyes this is the whole eye [C].
- A ray more than 90° off axis is still valid for `angle > 180`: no hemisphere test.
- Outside the circle: black. Soft edge over the last 1° inside it, plus one screen pixel of anti-aliasing.
- **Margins:** clamp every tap radially to `|q| <= 1 - m`, `m` = at least 2 luma texels (4:2:0 chroma), and
  also inside the eye's rectangle by 1 texel. This keeps taps off the other eye and off the red masks.
- **Supersampling:** take `dFdx(p)`, `dFdy(p)` before any early return. `p` is continuous everywhere that is
  drawn, so no wrap fix is needed (unlike `lon`). Same 1 / 4 / 8 tap rule. With mips (CPU upload path),
  widen the radial margin to half the footprint.
- Equirect with `hAngle = vAngle = 180` or 360 must give the same pixels as today.
- Room for later: a radius polynomial `q = g(theta)` for one lens, if a licensed or self-made calibration
  appears.

## 11. Playback memory

The present reader drops a whole line with more than 8 fields (and its next save erases it), so **no new
field**. Put the lens into the projection field:

`2` (as now), `2f190` (fisheye 190), `2e220x180` (equirect span, only if ever chosen by hand).

The present version reads `2f190` as 2 (`stoi` stops at the letter; checked here with today's
`playback_memory.cpp`), so it keeps position, layout, subtitle and swap. If it then saves, the lens is lost
and nothing else. Old files load unchanged. Picking a `VR180` row stores `2`, which beats a fisheye name.

## 12. User interface

One new row in **3D / VR Format**, shown where the VR rows are shown:

`Fisheye: Off` -> `180°` -> `190°` -> `200°` -> `220°` -> `Off`

- It applies at once and the menu stays, like "Swap Left and Right Eye", so the result can be judged.
- Turning it on from a flat format gives 180 with the layout guessed from the frame; from a VR format it keeps
  the layout. Coming from a file with a known angle, the first press shows that angle.
- Choosing any `VR180` / `VR360` row turns it off.
- At most 12 rows (today 11). Row height does not depend on Text Size; 12 rows make a panel about 1.00 m high
  inside the hub's 1.12 m [C, from `actionMenuHalfSize`]. Check the pictures at 90 and 140 %.
- A separate `Angle` row (shown only for fisheye) is the alternative: fewer presses, but 13 rows and only
  about 5 cm of room. Not recommended.
- Pill: `F190 3D` / `F190`. No UI for wide equirect: it comes from metadata only.

## 13. Tests

Pure functions (`tools/picture_test.cpp`, `music_test.cpp`):
- Names: every row of section 3, in the middle and at the end; `..._180_FISHEYE`; plain `180` unchanged;
  look-alikes (`1800`, `rf520`, `IMG_3600.jpg`); `3dh`, `3dv`.
- Mapping there and back (the same formula in a header): direction -> `p` -> direction, angles 180 to 220,
  including 100° off axis, the centre and the edge.
- Metadata: bounds for 144, 180, 220, 360; half equirect; fisheye + `hfov`; `hfov` alone; invert flag; a
  claim that does not fit the frame.
- Order of trust: each pair of sources in conflict.
- Memory: `2f190` round trip; old lines unchanged; a swap-only line; a broken suffix.
- Thumbnail crop shares.

Rendered pictures (real renderer, software Vulkan, as `music_shimmer_test --swap`; test frames drawn by the
test or made with FFmpeg):
- A fisheye pair with coloured rings every 10° and spokes: check colours along known view directions, also at
  95° and 100° (yawed view), and black just past the edge.
- Left eye red, right eye blue, corners green: no green and no other eye anywhere, also minified; swap.
- Top-bottom and mono fisheye; Focus shift direction; 8x minified without sparkle.
- 180 and 360 equirect before and after: identical pixels. Wide and narrow equirect spans.
- Format menu at Text Size 90 and 140 %.

## 14. Left out

Lens correction curves; Apple parametric and MV-HEVC second view; VR180 mesh (`mshp`) parsing; passthrough
from the packed mask; guessing fisheye from the picture; cropped or off-centre circles and per-lens centre
adjustment; EAC and cubemaps; photos.

## 15. Only real files in the headset can judge

- Whether plain equidistant looks right for `MKX200`, `MKX220`, `VRCA220`, `RF52` (straight lines, depth
  near the edge).
- Whether the circle really is inscribed, and whether any files people have are cropped.
- The soft edge, and how the depth looks beyond 90° (two side by side lenses give almost none there).
- Frame rate at 8K with the new shader on the device.

## Sources

1. https://developer.apple.com/videos/play/wwdc2025/297/ (Apple projected media; search summary)
2. https://github.com/FFmpeg/FFmpeg/blob/n8.0/libavutil/spherical.h and `stereo3d.h`
3. https://github.com/FFmpeg/FFmpeg/blob/n8.0/libavformat/mov.c and `matroskadec.c`
4. https://github.com/ietf-wg-cellar/matroska-specification/blob/master/ebml_matroska.xml
5. https://deovr.com/app/doc , copies https://old.deovr.com/app/doc and
   https://note.com/deovr_japan/n/n656d19999f74 (search summaries)
6. https://heresphere.itch.io/heresphere-vr-video-player-quest-2/devlog/397826/update-v07-released
   (search summary)
7. https://heresphere.com/faq/ (search summary)
8. https://github.com/fetzu/iina-plugin-vr2d (MIT)
9. https://github.com/zerochocobo/Thru3D-Media-Server (licence unclear; notes and names only)
10. https://github.com/silverqsy/VR180-Silver-Bullet (MIT), https://github.com/TheWiseWolfHolo/viewarc-ios (MIT)
11. https://github.com/xbapps/xbvr (no licence file detected; names only)
12. https://www.usa.canon.com/support/p/rf5-2mm-f2-8-l-dual-fisheye ,
    https://www.usa.canon.com/cameras/eos-vr-system/eos-vr-system-info (search summaries)
13. https://deovr.com/blog/12-workshop-zcam-k2-pro-camera-6k-200-fov-fish-eye-stitching-in-mistika-boutique
    (search summary)
14. https://www.thefisheyelist.com/lens/izugar-3-8mm-f2-8-mkx200-fisheye-lens/ ,
    https://www.thefisheyelist.com/lens/izugar-3-25mm-mkx22-fisheye-mft/ (search summaries)
15. https://www.canon-europe.com/lenses/rf-s-3-9mm-f3-5-stm-dual-fisheye-lens/specifications/ (search summary)
16. https://github.com/skeel-x/vrQualityTags (AGPL-3.0; read its README only)
17. https://github.com/remotesojourner/frameplayerx (Apache-2.0)
18. https://deovr.com/blog/260- (search summary)
19. https://skybox.xyz/support/How-to-Adjust-2D&3D&VR-Video-Formats (search summary)
20. https://paulbourke.net/stereoscopy/canondualfisheye/ (search summary)
21. https://github.com/gyroflow/lens_profiles (CC0-1.0)
22. https://github.com/google/spatial-media/blob/master/docs/spherical-video-v2-rfc.md
23. https://github.com/google/spatial-media/blob/master/docs/vr180.md
