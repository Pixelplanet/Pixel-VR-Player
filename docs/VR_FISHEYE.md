# Fisheye and wide-angle VR video: research and build plan

Status: plan only, no product code yet. Written and checked 2026-12-27. Meant for the release after the next one.

**Certainty marks:** **[O]** official document or source code, read directly (for other players: their code or
README says so, not that it is true of every file). **[O~]** seen only as a web search summary; the site was
not reachable from the build machine. **[S]** several independent projects agree. **[1]** a single claim.
**[C]** our own conclusion. Numbers like (7) point to the sources at the end. No code was copied; facts and
formulas only.

## 1. Formats in real use

| Format | Comes from | Certainty |
|---|---|---|
| Fisheye 180 | converted files; `F180` names | [S] (8, 9, 10) |
| Fisheye 190 | Canon RF 5.2 mm dual fisheye | lens angle [O~] (12) |
| Fisheye 200 | files named `MKX200` | name means 200 [S] (8, 10, 11, 17); lens data not found |
| Fisheye 220 | iZugar "MKX22" 3.25 mm; names `MKX220`, `VRCA220` | lens [O~] (14); names [S] (8, 10, 11, 17) |
| Equirect narrower than 180 | Canon RF-S 3.9 mm (144°, equidistant says Canon) | [O~] (15) |
| Equirect wider than 180 | nothing found in common use; container metadata can express it | [C] |
| Apple wide-FOV | parametric projection in MV-HEVC; a different system | [O~] (1), out of scope |

- Sizes: usually a 2:1 frame with two square eyes, e.g. 4080x2040 and 5800x2900 (11), 5760x2880 and
  7680x3840 (9, 16). VR180 equirect uses the same sizes, so **the size never tells fisheye from equirect** [C].
- Picture in the eye: a centred round picture inscribed in a square, black outside (or passthrough masks,
  section 7) [S] (9, 16).
- **The angle is measured across the circle.** With a square eye: across the eye's full width, as FFmpeg's
  `v360` fisheye [O] (24) and the players do [S] (8, 10, 17).
- For eyes that are not square the evidence is thin: circles cut flat at top and bottom exist in camera
  originals, and DeoVR is said to measure across the longer side [1] (10). We take the eye's **width** [C].
- Google VR180 camera files hold fisheye pictures with a lens mesh per eye [O] (23).

## 2. 3D or 2D

- Fisheye files are nearly always 3D side by side, left eye first [S] (8, 10, 11, 17). Lens names imply it in
  those players; a plain `fisheye190` does not in all of them (10).
- Top-bottom and mono exist and are rare [C].
- Right eye first: raw Canon footage in one player's preset [1] (10); files tagged `_RL` (9, 17).
- So the frame's shape should decide when the name has no layout word. The player already does this for
  180 names: side by side from 1.6:1, top-bottom up to 0.7:1, else mono.

## 3. File name tags

| Word | Angle | Read by |
|---|---|---|
| `fisheye` | 180 | [S] (8, 11, 17) |
| `fisheye190`, `fisheye200`, `fisheye220`, also `fisheye_190`, `190fisheye` | as written | [S] (8, 9, 10, 16, 17) |
| `fisheye` with the angle as the word right before or after it (`fisheye 200`, `220-fisheye`), and `200fisheye`, `220fisheye` | as written | as built: whole words, so `fisheye2000` and `defisheye` do not count |
| `f180`, `180f` | 180 | [S] (8, 10, 11, 16) |
| `rf52` | 190 | [S] (8, 10, 11, 17) |
| `mkx200` | 200 | [S] (8, 10, 11, 17) |
| `mkx220`, `mkx22` | 220 | [S] (8, 10, 11, 17); `mkx22` (10), HereSphere [O~] (7) |
| `vrca220` | 220 | [S] (8, 10, 11, 17) |
| `alpha` | none | passthrough mask in the corners (section 7); says nothing about the angle |

- A fisheye or lens word **wins over** `180`, `180x180` or `VR180` in the same name. One library server adds
  `_180_180x180_3dh_LR` to its fisheye files' names [O] (11), and `..._LR_180_FISHEYE_F180_alpha` is in use (9).
- DeoVR and HereSphere have their own lens corrections for some of these names (5, 7) [O~].

## 4. Lens curves

Plain equidistant: image radius `r = f * theta` (theta = angle from the lens axis).

**No usable measured curve was found for RF 5.2 mm, MKX200, MKX220 or VRCA220.** We use plain equidistant.
- One MIT preset for the RF 5.2 mm has all-zero distortion coefficients [1] (10).
- The public Gyroflow profile database is CC0-1.0, but no file name in it (9 821 files) is one of these
  lenses [O] (21).

The error of equidistant on the real lenses is **unknown**. For scale, the error if a lens followed another
ideal curve with the same circle edge (computed, degrees, + = drawn too far out):

| Real curve, lens angle | 60° | 80° | 90° | 95° | 100° |
|---|---|---|---|---|---|
| equisolid, 190 | +4.4 | +2.8 | +1.1 | 0 | outside |
| equisolid, 200 | +5.3 | +3.9 | +2.3 | +1.2 | 0 |
| equisolid, 220 | +7.1 | +6.3 | +5.0 | +4.0 | +2.9 |
| stereographic, 200 | -11.6 | -9.6 | -6.1 | -3.4 | 0 |
| **wrong angle only:** 190 shown as 180 | -3.2 | -4.2 | -4.7 | -5.0 | outside |
| 200 shown as 180 | -6.0 | -8.0 | -9.0 | -9.5 | -10.0 |

Today's behaviour (fisheye read as equirect) is far worse: one project computed 7.4° mean and 27° maximum on
a synthetic 190 grid [1] (9). Fisheye with the right angle removes the large errors [C].

## 5. Metadata: when can the angle come from the file?

| Carrier | What it can say | What FFmpeg 8.0 exports on the stream (2, 3) |
|---|---|---|
| MP4 `sv3d`/`equi` bounds (22) | equirect span, horizontal and vertical | `AV_SPHERICAL_EQUIRECTANGULAR[_TILE]` + `bound_*` |
| MP4 `sv3d`/`mshp` mesh (22, 23): Google VR180 cameras | the real lens shape per eye | **nothing** ("Unknown projection type") |
| MP4 `st3d` | 0 mono, 1 TB, 2 SBS; 3 custom, 4 right-left | only 0, 1, 2; 3 and 4 are dropped |
| Apple `vexu` | `proj`: `rect`, `equi`, `hequ`, `fish`, `prim`; `eyes`; `pack` | projection value; layout and invert flag |
| Apple `hfov` | horizontal field of view | `AVStereo3D.horizontal_field_of_view` (1/1000°) |
| Matroska `Projection` (4) | rectangular, equirect + bounds, cubemap, mesh | equirect and cubemap; **mesh is dropped** |
| Matroska `StereoMode` (4) | layout and eye order | `AVStereo3D.type` + `AV_STEREO3D_FLAG_INVERT` |
| old V1 XML `uuid` box | equirect, stereo left-right / top-bottom | equirectangular |

All [O]. The player ships FFmpeg 8.0 with patches to the V4L2 decoders only, so the demuxers are stock.

- None of the names in section 3 has a metadata form. **Only equirect bounds matter for this feature** [C].
- Real files mostly carry nothing, and what they carry is often wrong: one survey found every file with
  spherical metadata saying "equirectangular" without bounds (= 360) while all were 180 side-by-side pairs,
  and one pair marked 2D [1] (16).

**Gaps in our code** (`formatFromMetadata`, `stereo_detect.cpp`) that this feature closes:
1. Cropped equirect wider than 216° counts as 360 (220°: cropped share 0.389, the limit is 0.4).
2. Every other cropped span is dropped: 144° or 200° is stretched to 180.

## 6. Detecting fisheye from the picture

Not done. Two discs with black corners are easy to see in a bright scene, but 180 equirect files with a
rounded mask pass the same test [1] (16), dark scenes and passthrough masks confuse it, and it cannot tell
180 from 200 [C].

## 7. Passthrough with a mask in the corners

- Fisheye side by side; name often has `alpha`. Each eye's mask is **red** shapes in the corners outside the
  circles [S] (16, 17). Geometry: the eye's picture at 40 %, the left eye's mask centred on the frame's top
  middle, the right eye's on its corner, wrapping round the edges [1] (17).
- Today such a file shows bent, with red blobs. A fisheye mapping that draws only inside the circle and never
  samples outside it **shows it correctly, without passthrough**. That is all we do now [C].

---

# Build plan

## 8. Model

`ProjectionMode` and the numbers 0 flat, 1 = 360, 2 = 180 stay. Beside them one small struct, meaningful
only with projection 2:

| `LensShape` field | Meaning |
|---|---|
| `fisheye` | false = equirect |
| `hAngle` | degrees; 0 = 180 |
| `vAngle` | degrees, equirect only; 0 = 180 |

So every `projection != 0` and `== 2` check keeps working. Set it wherever the projection is set (including
the resets to 0).

| Where | Change |
|---|---|
| `util/vr_names.hpp` | `lensFromName(fileName)`: section 3, on **whole words** of the file name only (last path part, no query; split at anything not a letter or digit), so `defisheye` or `rf520` do not count. A lens found makes `is_vr180_text` true and `is_vr360_text` false. `stereoFromName` stays as it is |
| `media/stereo_detect.cpp` | `FormatHint` gets `hAngle`, `vAngle`. Only when bounds are centred (left = right and top = bottom, within 1°) and the horizontal span is under 300°: projection 2, `hAngle = round(360 (1-l-r))`, `vAngle = round(180 (1-t-b))`. Otherwise exactly today's result |
| `app.cpp` | `detect_format`, `loadMedia`, `finishLoadMedia` carry the struct; `ScreenState` keeps it; `applyFormat` and `chooseFormat` take it (the bench call passes the current one); the menu (`refreshFormatMenu`, `chooseFormatRow`) as in section 12 |
| renderer | `setLensShape()` next to `setProjectionMode()`; `SpherePush` as in section 10 |
| `playback_memory` | section 11 |
| `thumbnail_cache`, `vrThumbnailCrop` | centre 90° x 50.6°. Fisheye: `90 / angle` of the eye's width, `50.6 / angle` of the same width upwards. Wide equirect: `90 / hAngle`, `50.6 / vAngle`. A lens in the name wins over metadata here too. Cache format unchanged; old cards stay (filmstrip cards are the same cards) |
| dock pill | `F190 3D` / `F190` for fisheye. Card badges stay `VR180 ...` |

No change: passthrough, look-around, zoom, recenter, Focus, subtitles, scrub preview (shows the whole frame),
glow (flat only), Play Folder (it uses `is_vr180_text`), plugins and the bench log (they keep saying `180`).
A still picture named like this is only left out of 2D-to-3D, as any VR name.

**Order of trust** (today's order, with the angle added):

1. Chosen by hand and remembered.
2. Name. A lens word: fisheye with its angle. Else the 180 / 360 rules as today.
3. Size guess: VR180 **equirect** only, never fisheye. Also by shape: two views side by side (tag or picture check), 2600 or more high, 1.80 to 2.20 wide (`vr180PairShape`).
4. Metadata, as today (only when the name states no layout).
5. Equirect bounds set `hAngle` / `vAngle` of a file the size guess (3) made immersive, when the name
   detect gave Flat (no VR word at all) and the metadata says projection 2 with bounds. A name that
   already says VR180 / VR360 keeps its angle: the bounds do not override it. (As built: stricter than
   first written here — "no lens word, 180 or 360" became "the name detect gave Flat", so a name with
   some other VR word but no angle also keeps the plain 180.) A still-flat file with such bounds is
   immersive by step 4.

**Do not move metadata above the size guess.** A normal 5760x2880 VR180 file wrongly marked "360" (section 5)
opens correctly today only because the guess comes first, and the frame shape cannot expose the lie: 2:1 is
right for 360 mono too.

**Plex / Jellyfin** plays have no file name in their address, so no name tag works there today. The Fisheye row
(section 12) does. Matching the server's file name is a later change, for all tags.

## 9. What changes for users

- Names with `fisheye`, `F180` or a lens word open as fisheye. Today `fisheye` and `F180` open as VR180
  equirect, and `MKX200` or `RF52` alone usually open flat.
- Equirect files with centred bounds other than 180 show at their real size.
- A format once chosen by hand stays. Plain 180 / 360 names, size guesses, files without bounds and flat 3D
  do not change.

## 10. Shaders (`video_sphere.frag` and `sphere.frag`, same maths)

**Push constants** are 128 bytes, the size every Vulkan device must support; do not grow them. `mode.x` =
1 (360), 2 (equirect front), 3 (fisheye); `mode.y` = `2 * stereo + sourceEye`; `mode.z`, `mode.w` = the
horizontal and vertical angle in radians (fisheye: `z` only). The CPU applies swap (`sourceEye = view ^ swap`)
and puts this view's signed half Focus shift in `range.w` (`+` left view, `-` right).

```
d = normalize(vDir)                       // forward = -z, up = +y
s = range.w                               // same as today's lon += s
d = (d.x cos s - d.z sin s,  d.y,  d.x sin s + d.z cos s)

fisheye:  len   = length(d.xy)
          theta = atan(len, -d.z)         // 0 .. pi, fine behind the viewer
          dir   = len > 0 ? d.xy / len : (0, 0)
          p     = (0.5 + dir.x theta / angle,  0.5 - dir.y theta / angle * eyeW / eyeH)
          black if theta > angle / 2, or p outside [0, 1]

equirect: p = (lon / hAngle + 0.5,  0.5 - lat / vAngle);  black outside [0, 1];  wrap u only for 360
         (the vertical bound is tested only when vAngle is not 180: for the plain 180 and 360 it is
         inert, and skipping it keeps those two bit for bit identical to before)

texture = eyeOrigin + p * eyeSize         // eyeW, eyeH: this eye's size in texels
```

- Test `theta` for the outside, not the distance in `p`: straight behind, `dir` is 0 and `p` is the centre.
- Rays more than 90° off axis are valid for `angle > 180`: no hemisphere test.
- Soft edge over the last 1° inside the circle.
- **Margins:** clamp every tap to a circle 2 luma texels inside the edge (4:2:0 chroma), and keep today's
  1-texel clamp to the eye's rectangle. This keeps taps off the other eye and off the red masks.
- **Supersampling:** take `dFdx(p)`, `dFdy(p)` before any early return. `p` is continuous wherever something
  is drawn, so it needs no wrap fix. Same 1 / 4 / 8 tap rule. With mips (CPU upload path), widen the margin
  to half the footprint.
- Equirect 180 x 180 and 360 x 180 must give today's pixels (test within 1/255).

Check values, `p.x` for a ray to the right (square eye; `p.y` for a ray up is `1 - p.x`):

| Angle | 0° | 45° | 90° | 95° |
|---|---|---|---|---|
| 180 | 0.5 | 0.7500 | 1.0000 | outside |
| 190 | 0.5 | 0.7368 | 0.9737 | 1.0000 |
| 200 | 0.5 | 0.7250 | 0.9500 | 0.9750 |
| 220 | 0.5 | 0.7045 | 0.9091 | 0.9318 |

Equirect has the same `p.x` for the same horizontal span (at 0° latitude).

## 11. Playback memory

The present reader drops a whole line with more than 8 fields (and its next save erases it), so **no new
field**. The lens goes into the projection field: `2` (as now) or `2f190` (fisheye 190).

The present version reads `2f190` as 2 (`std::stoi` stops at the letter), so it keeps position, layout,
subtitle and swap. If it then saves, the lens is lost and nothing else. Old files load unchanged. A `VR180` row
stores `2`, which beats a fisheye name. Wide equirect comes from metadata only and is not stored: a remembered
`2` plays with the span the file states (when the name says no VR word), so a `VR180` row or Fisheye back to Off changes
only the layout.

## 12. User interface

One new row in **3D / VR Format**, after the VR rows (shown where they are) and before Swap:

`Fisheye: Off` -> `180°` -> `190°` -> `200°` -> `220°` -> `Off`

- It shows what the file plays as (not playing: what is remembered, else what its name says).
- It applies at once and the menu stays, like Swap. Stored like Swap: never for vault files or a
  Plex / Jellyfin play.
- `Off` is VR180 equirect. Turning it on keeps the layout of a VR format or of 3D SBS / TB; from 2D the frame's
  shape decides (not playing: the name's layout, else side by side).
- Choosing any `VR180` / `VR360` row turns it off; a flat row too.
- So a top-bottom fisheye is chosen as `3D TB`, then `Fisheye`.
- At most 12 rows (today 11): a panel of about 1.00 m inside the hub's 1.12 m (`actionMenuHalfSize`, row pitch
  6.8 cm, not scaled by Text Size). As built and measured with the laser hit-test at Text Size 90, 105, 120
  and 140 %: the glass is 0.88 m wide and 0.998 m tall (half-height 0.499 m), centred, all twelve rows
  hittable in order inside it, and the row pitch identical at every Text Size.

## 13. Tests

Pure functions (`tools/picture_test.cpp`, `music_test.cpp`):
- Names: every row of section 3, in the middle and at the end; `..._180_180x180_3dh_LR` added to a lens name;
  plain `180` unchanged; look-alikes (`1800`, `rf520`, `defisheye`, `IMG_3600.jpg`); a folder called `MKX200`.
- Mapping there and back (the same formula in a header): direction -> `p` -> direction, angles 180 to 220,
  including 100° off axis, the centre, the edge and straight behind; the table above.
- Metadata: centred bounds for 144, 180, 220; off-centre bounds and no bounds give today's result.
- Order of trust: 5760x2880 marked "360" without bounds stays VR180; a lens name with bounds.
- Memory: `2f190` round trip; old lines unchanged; a swap-only line.
- Thumbnail crop shares.

Rendered pictures (real renderer, software Vulkan, as `music_shimmer_test --swap`; test frames drawn by the
test or made with FFmpeg). As built (`music_shimmer_test --fisheye`, job j-20261227-200027-1e26):
- A synthetic frame whose luma encodes the direction (smooth in lon / lat, a different function per eye,
  neutral chroma), rendered twice: as the case's mapping and as the 360 equirectangular reference. Every
  sampled pixel must show the same colour in both (within a few 1/255 bytes), which checks the mapping
  direction by direction without re-deriving the colour chain. Sampled as whole pixels at 7 directions
  around the view centre over 9 head poses (view centres at 0, 60, 85, 90, 95, 135, 180 degrees off axis
  and +/-45 up) plus two poses at the mapping's own edge: over 60 directions per eye per case, including
  85-95 degrees off axis.
- Fisheye 180 / 190 / 200 / 220, mono / side by side / top-bottom; the soft edge over the last degree
  (the reference darkened by the factor, a loose bound within ~2 texels of the circle where the shader
  pulls its taps inside); black outside the circle and outside the picture; the left eye never shows the
  right eye's picture (where the two eyes' colours differ clearly); swap, Focus both ways, zoom 0.55 and
  1.8, tilt + pan, a recenter, and non-square eye pictures (wide: the circle cut top and bottom; tall:
  black bands).
- Equirectangular spans 220x180, 200x140 and 144x144 against the same reference, black outside the span.
- The 3D / VR Format dialog with all twelve rows at Text Size 90 / 105 / 120 / 140 %: the renderer's own
  laser hit-test for where the glass and every row are, a render for that it is drawn, pictures (.ppm).
- Not done from this list: the FFmpeg `v360=output=fisheye` cross-check (the differential against the
  360 reference covers the mapping; FFmpeg's own fisheye convention was not verified), coloured rings and
  spokes (the smooth direction encoding replaces them), and the 8x minified sparkle check.

## 14. Left out

Lens correction curves; Apple projected media (`hequ`, `fish`, `prim`, `hfov`; MV-HEVC's second view is not
decoded); VR180 mesh (`mshp`); passthrough from the packed mask; guessing fisheye from the picture; cropped
circles with black sides or an off-centre circle; names that only say `190` / `200` / `220`; EAC and cubemaps;
photos.

Seen on the way, separate fixes, not part of this:
- Right-left files (Matroska, `vexu`): the invert flag is ignored, so the eyes are swapped. A fix must not swap
  again for people who already set Swap by hand.
- `_3DV` (top-bottom) is read as side by side, because it contains `3d`.
- Squeezed eyes (half-SBS / half-TB files, non-square pixels): the sphere path measures the circle across the
  eye's coded width (section 10, `eyeW` / `eyeH` in texels), so the 960x1920 half of a 1920x1920 pair draws
  stretched. The half-layout meaning is dropped in the flat path too; a fix needs the eye's display aspect
  plumbed to the shader.

## 15. Only real files in the headset can judge

- Whether plain equidistant looks right for `MKX200`, `MKX220`, `VRCA220`, `RF52` (straight lines, depth
  near the edge).
- Whether the circle really fills the eye's width, and whether people's files are cropped.
- The soft edge, and how depth looks beyond 90° (two side by side lenses give almost none there).
- Frame rate at 8K with the new shader on the device.

## Sources

1. https://developer.apple.com/videos/play/wwdc2025/297/ (search summary)
2. https://github.com/FFmpeg/FFmpeg/blob/n8.0/libavutil/spherical.h and `stereo3d.h`
3. https://github.com/FFmpeg/FFmpeg/blob/n8.0/libavformat/mov.c , `matroskadec.c`, `matroska.h`
4. https://github.com/ietf-wg-cellar/matroska-specification/blob/master/ebml_matroska.xml
5. https://deovr.com/app/doc (search summary)
7. https://heresphere.com/faq/ (search summary)
8. https://github.com/fetzu/iina-plugin-vr2d (MIT)
9. https://github.com/zerochocobo/Thru3D-Media-Server (licence unclear; notes and names only)
10. https://github.com/silverqsy/VR180-Silver-Bullet (MIT), https://github.com/TheWiseWolfHolo/viewarc-ios (MIT)
11. https://github.com/xbapps/xbvr (no licence file detected; names and behaviour only; issue 1660)
12. https://asia.canon/en/consumer/rf5-2mm-f-2-8l-dual-fisheye/specification (search summary)
14. https://photorumors.com/2017/09/23/new-izugar-3-25mm-220-degree-fisheye-lens-for-mft-systems/amp/
    (search summary)
15. https://www.usa.canon.com/newsroom/2024/20240610-vr-lens (search summary)
16. https://github.com/skeel-x/vrQualityTags (AGPL-3.0; read its README only)
17. https://github.com/remotesojourner/frameplayerx (Apache-2.0)
21. https://github.com/gyroflow/lens_profiles (CC0-1.0)
22. https://github.com/google/spatial-media/blob/master/docs/spherical-video-v2-rfc.md
23. https://github.com/google/spatial-media/blob/master/docs/vr180.md
24. https://github.com/FFmpeg/FFmpeg/blob/n8.0/libavfilter/vf_v360.c

(Numbers 6, 13 and 18 to 20 of the first version are no longer used.)
