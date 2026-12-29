# HDR videos on the SDR headset (design)

HDR10 (PQ) and HLG films look pale and flat because their signal is shown as if it were SDR. We convert them.

## 0. Decisions

- Convert **once per video frame**, in the resolve pass. Everything that reads the resolved picture then gets SDR.
- **Four small 1D curves plus a little shader arithmetic**, built by one C++ function and used by GPU and CPU. No 3D table.
- BT.2390 curve on the **largest channel**; 203 cd/m² (HDR reference white) becomes code 229, peaks reach 255.
- 180 / 360 direct path: average the taps, then convert once per eye pixel. Software path: keep the 8-bit upload, add a resolve pass.
- SDR uses the same shaders (same SPIR-V) and pipelines as today. A file without a PQ or HLG tag is never converted.
- Settings: "Fix HDR Colors" (on) and "HDR Brightness" (Darker / Normal / Brighter).

**Sources.** `www.itu.int` was blocked while this was written, so **no ITU PDF was opened**. Constants and formulas are
from BT.2100-3 (02/2025, table 4 = SMPTE ST 2084, table 5 = HLG), BT.2408 (203 cd/m²; latest seen in a web search:
2408-9, 03/2026), BT.2390 (EETF; a secondary source says recent editions moved it to BT.2408 Annex 5), BT.2087-0 and
BT.2407-0 (matrices). The PQ and HLG curves and the matrix agree exactly with the BSD library `colour-science` 0.4.7.
The EETF is written from memory (search results confirm only the knee start): **check it against the PDF**.

A second script, written separately from the constants of the standards (the matrix derived from the primaries), gave
the same matrix and worked numbers. It shares the EETF from memory, so it says nothing about that.

`tools/hdr_reference.py` (standard library only) computes the worked, table-error, banding and averaging numbers.

## 1. Every path from video pixels to a picture

| Path | Where | Conversion |
|---|---|---|
| Hardware, full-size resolve | `updateVideoDmabuf` -> `resolveFrame`, `resolve.frag` | **here** |
| Hardware, half-size resolve, and "held frame back to full size" | same; `renderLayersAfter` | **here** (same pipeline) |
| Flat screen, screen layer copy | `recordView`, `recordScreenCopy`, `video_quad.frag` | none: reads the resolve |
| Screen picker and music tile live preview, maximized music player's background | `recordView`, `video_quad.frag` | none: reads the resolve |
| Frosted glass, screen glow | `glass_rgba.frag`, `ambilight.frag` | none: read the resolve's mips |
| 180 / 360 direct from the decoder | `sphereVideoPath`, `video_sphere.frag` | **in the shader** (section 4) |
| Direct clip while seeking | `releaseVideoFrame(keepPicture)` | **here** (it runs the resolve) |
| Software decode: flat, sphere, glass, glow | `updateVideoTexture`; `quad.frag`, `sphere.frag`, `glass_nv12.frag`, `ambilight_nv12.frag` | **new resolve pass** (section 5); these shaders are not used for HDR |
| Frame stepping and live scrubbing | `frame_step.cpp`, `serveHwStep`, `DmabufCopier` | none of their own: frames go through the paths above. They must carry the tags |
| Slideshow video clips | `app_picture.cpp`, same two upload calls | as above |
| 2D to 3D input, hardware | depth grab in `resolveFrame` | none: copied from the converted resolve |
| 2D to 3D input, software | `App::depth3dNextInput` -> `nv12ToModelInput` | **CPU**, per model pixel (512x288). `Nv12Frame` (`depth3d.hpp`) is a third frame struct that must carry the tags |
| Video thumbnails (also network, vault; folder mosaics are made from them) | `ThumbnailCache::extractThumbnailAndMeta` | **CPU**, on the small picture |
| Timeline hover preview | `ScrubPreview`, `Decoder::decodeAt` | **CPU**, on the small picture |
| Music cards, cover art, pictures, web pages | `composeCardFrame`, `cover_art.cpp`, `picture_decoder.cpp`, `updateWebFrame` | none: SDR. HDR still pictures are out of scope |
| Black-bar and stereo detection | `letterbox.cpp`, `stereo_detect.cpp` | none: analysis only |

The CPU pictures use `sws_scale` to **RGB48** (HDR only: the matrix the screen decodes with — the frame's tag, else
the stream's, else BT.2020 for an HDR picture, `hdrMatrixColorspace` — **and the frame's range**, both set by
`sws_setColorspaceDetails`), then the curves. SDR frames take today's `sws_scale` call, unchanged. (FFmpeg 8.0 here: its
10-bit limited-range expansion has a ~0.37 % slope quirk — Y=940 maps to 65283, not 65535 — worth up to ~1.3 output
codes; accepted.)

## 2. The conversion

Input: `R'G'B'` in 0..1, after the YCbCr matrix and range (the sampler, or the NV12 formula). Clamp to 0..1.

**1. To light.** PQ (`m1 = 2610/16384`, `m2 = 2523/32`, `c1 = 3424/4096`, `c2 = 2413/128`, `c3 = 2392/128`):
`L = 10000 * (max(E^(1/m2) - c1, 0) / (c2 - c3 E^(1/m2)))^(1/m1)` cd/m².
HLG (`a = 0.17883277`, `b = 1 - 4a`, `c = 0.5 - a ln(4a)`): scene light `E = E'^2/3` for `E' <= 0.5`, else
`(exp((E'-c)/a) + b)/12`; then for a 1000 cd/m² display (system gamma 1.2, no black lift):
`L = 1000 * Ys^0.2 * E`, `Ys = 0.2627 R + 0.6780 G + 0.0593 B`.

**2. Source peak `P`** (cd/m²). HLG: 1000. PQ: MaxCLL and the mastering display's maximum, each believed only in
100..10000; both: the smaller; one: that one; none: 1000. Then clamp to 400..4000. (At 203 or below the curve has no
meaning, and 400 keeps a safe distance; above 4000 the picture gets dim for the sake of a few pixels, which now clip.)

**3. Primaries** BT.2020 -> BT.709, in light (skipped for a BT.709-tagged file):

    R709 =  1.660491 R - 0.587641 G - 0.072850 B
    G709 = -0.124550 R + 1.132900 G - 0.008349 B
    B709 = -0.018151 R - 0.100579 G + 1.118730 B

**4. Colours outside BT.709** (our own soft limit, instead of clipping at zero). `Y = 0.2126 R + 0.7152 G + 0.0722 B`;
`Y <= 0`: black. For each channel `d = (Y - C)/Y` (1 = the channel is zero). If `d > t = 0.95`:
`x = (d - t)/(1 - t)`, `d' = t + (1 - t) x/(1 + x)`, `C = Y (1 - d')`. It stays above zero, keeps the order of values,
and changes only the offending channel.

**5. Brightness** `C = max(C * g, 0)`, `g` = 0.75 / 1 / 1.5 (section 8), and `P = P * g`.

**6. BT.2390 curve on `m = max(R, G, B)`**, target peak 203 cd/m² = SDR white, black 0 -> 0. With `I(L)` the inverse PQ:

    E1 = min(I(m) / I(P), 1);   top = I(203) / I(P);   KS = 1.5 top - 0.5
    E1 <= KS:  E2 = E1
    else:      t = (E1 - KS)/(1 - KS)
               E2 = (2t^3 - 3t^2 + 1) KS + (t^3 - 2t^2 + t)(1 - KS) + (-2t^3 + 3t^2) top
    m' = PQ(E2 * I(P));   every channel times m'/m

Why the largest channel: the ratios of R, G, B stay, so **no hue shift**, and no channel can exceed white, so nothing
clips afterwards. Per channel would turn bright orange yellow and wash highlights out. On luminance, a bright blue
(luminance 0.07 of its channel) would stay far above white and clip. The price: bright saturated colours come out a bit
darker, and highlights keep their colour instead of fading toward white. It is monotonic for every `P` and `g` used here.

**7. Output curve:** `C/203`, clamped to 0..1, through the **inverse sRGB curve** (`12.92 v`, else
`1.055 v^(1/2.4) - 0.055`). The video shaders decode with sRGB next, so the light on the headset is exactly what step 6 gave.

**8. Dithering** (resolve passes only): add `(bayer4x4 - 7.5)/16/255`. The pattern is fixed in video pixels, so it is
the same in both eyes and never moves. Black and white stay exact. The direct path has none: a pattern fixed to eye
pixels would differ between the eyes.

**What "normal film brightness" becomes:** 26 cd/m² (an 18 % grey card) -> code 100, as in an SDR film; 100 -> 186;
203 (white paper) -> 229; 1000 -> 255. The tone curve leaves light unchanged up to a knee that depends on the peak
(input light, Normal): 143 cd/m² for P = 400, 88 for P = 1000, 40 for P = 4000. So films with a high peak are
compressed from much darker levels on (row 15). "Brighter" moves the knee down too (47 cd/m² at P = 1000).

### Worked numbers (PQ signal unless said; BT.2020; P = 1000; Normal; before dithering)

| # | Input | `R'G'B'` | Output | 8-bit |
|---|---|---|---|---|
| 1 | black | 0, 0, 0 | 0, 0, 0 | 0 0 0 |
| 2 | grey 1 cd/m² | 0.1499 | 0.0603 | 15 |
| 3 | grey 5 | 0.2478 | 0.1704 | 43 |
| 4 | grey 26 | 0.3800 | 0.3931 | 100 |
| 5 | grey 100 | 0.5081 | 0.7284 | 186 |
| 6 | reference white 203 | 0.5807 | 0.8980 | 229 |
| 7 | grey 400 | 0.6526 | 0.9794 | 250 |
| 8 | peak 1000 / 10000 | 0.7518 / 1 | 1.0 | 255 |
| 9 | red 203 | 0.5807, 0, 0 | 0.9659, 0.0082, 0.0279 | 246 2 7 |
| 10 | green 203 | 0, 0.5807, 0 | 0.0165, 0.9189, 0.0607 | 4 234 15 |
| 11 | blue 203 | 0, 0, 0.5807 | 0.0011, 0.0058, 0.9169 | 0 1 234 |
| 12 | red 1000 | 0.7518, 0, 0 | 1.0, 0.0089, 0.0302 | 255 2 8 |
| 13 | warm (600, 300, 80) | 0.6963, 0.6219, 0.4859 | 0.9998, 0.6052, 0.2705 | 255 154 69 |
| 14 | skin-like (90, 60, 45) | 0.4975, 0.4578, 0.4303 | 0.7581, 0.5584, 0.4912 | 193 142 125 |
| 15 | grey 203 / 1000, P = 4000 | 0.5807 / 0.7518 | 0.8154 / 0.9796 | 208 / 250 |
| 16 | grey 26, Darker / Brighter | 0.3800 | 0.3425 / 0.4756 | 87 / 121 |
| 17 | grey 203, Darker / Brighter | 0.5807 | 0.8540 / 0.9329 | 218 / 238 |
| 18 | HLG grey 0.25 / 0.5 / 0.75 / 1 | | 0.2409 / 0.5368 / 0.8981 / 1.0 | 61 / 137 / 229 / 255 |
| 19 | HLG red 0.75 | 0.75, 0, 0 | 0.9358, 0.0077, 0.0260 | 239 2 7 |

Sanity check against Debian's FFmpeg 7.1 (not the truth): `zscale` + `tonemap=mobius` gave greys 15, 44, 101, 180,
214, 235, 250 for rows 2-8; `libplacebo` `bt.2390` is brighter (26, 56, 116, 199, 249, 255, 255).

## 3. How it runs on the GPU

Measured with `tools/hdr_reference.py --curves` / `--lut` (error against the formulas, in 8-bit output codes):

| Option | Per pixel | Error | Verdict |
|---|---|---|---|
| (a) formulas in the shader | about 13 `pow` | none | costly, and a second copy for the CPU |
| (b) 3D table 33³ / 65³, hardware filtering | 1 fetch | up to 20 / 10 (greys too: highlights come out dim) | **no** |
| (b') same with tetrahedral steps | 4 fetches | greys under 1; colours up to 17 / 7 | no |
| (c) **four 1D curves + arithmetic** | 7 fetches (HLG 8), no `pow`/`exp`/`log` | about 0.25 | **chosen** |

(b) fails because "largest channel" has a crease along the grey diagonal and the colour matrix works in light, not
in the signal the table is indexed by.

**The curves:** one `1024 x 1` `R16G16B16A16_SFLOAT` texture (8 KB, linear filter) per screen.
`x4(v) = sqrt(sqrt(v))` spreads the entries toward dark values. All light is in units of 203 cd/m².

| Channel | Index | Value |
|---|---|---|
| R: to light | signal `E'` | PQ: `g * L/203`; HLG: scene light `E` |
| G: tone scale | `x4(m/128)` | `T(m)/m` (step 6 with `P*g`); 1 at index 0 |
| B: encode | `x4(C)` | inverse sRGB of `C` |
| A: HLG system gamma | `x4(Ys)` | `g * (1000/203) * Ys^0.2` |

    c = R(s.r), R(s.g), R(s.b)                 // 3 fetches
    if HLG:    c *= A(x4(dot(c, lum2020)))     // 1 fetch
    if BT2020: c = to709 * c
    c = softGamut(c);  c = max(c, 0)           // step 4, arithmetic
    c *= G(x4(max3(c) / 128))                  // 1 fetch
    out = B(x4(clamp(c, 0, 1)))                // 3 fetches

Because `g` is inside the curves, the shader needs only two flags (HLG, BT.2020). The code lives in
`shaders/tone_map.glsl` (include it; add it to the `DEPENDS` in `CompileShaders.cmake`) and, line for line, in
`src/media/hdr_tone.{hpp,cpp}`, which also builds the curves and has the exact formulas for tests. Building is 3000 to
4000 values: done on the render thread when a screen's tags or the brightness change.

**Pipelines** (built when the first HDR frame needs them): `resolve.frag` with `HDR` (set 1 = curves; flags as a
push constant); the same with `HDR_NV12`; `video_sphere.frag` with `HDR`. Each needs its **own pipeline layout** (the
extra set), and the direct draw must bind set 1. The direct flags go in `conversion.zw` (z = HLG, w = BT.2020), which
must be **written on every such draw**: `fillCommon` copies `v.conversion`, which can still hold a YCbCr coefficient
from a software frame. The
direct pipeline also needs a single-sample twin (`createYcbcrSingleSample`, `wantSingleSampleEye`, `eyePipeline`), and
`sphereVideoPath` picks SDR or HDR.

Build them with `VARIANTS`, as for `picture_quad`, so the SDR SPIR-V does not change. `CompileShaders.cmake` takes
**one macro per variant**, hence `HDR_NV12` (it implies `HDR`), not two macros. Put the include and its `#extension`
line inside `#ifdef HDR`.

**Lifetime:** `destroyYcbcr` frees the hardware pipelines. It also runs when a slot goes from software to hardware
frames, so it must not leave the software path with freed curves, resolve image or pipelines. The curve texture lives
in `VideoSlot` and is destroyed only at slot teardown, after `destroyYcbcr` — never with the video resources: the HDR
pipelines built on the curve set layout and its immutable sampler live on across a software detour.

**Per converted pixel:** 7 curve fetches (HLG 8), the decoder fetch as today, no `pow` / `exp` / `log`; 8 `sqrt` on
scalars (HLG 10) for `x4`, a few divisions in the soft limit.

**Cost per second** (curve fetches; the decoder fetch stays as it is):

| Case | Pixels/s | Curve fetches/s |
|---|---|---|
| 4K60 flat, full size (3840x2160) | 498 M | 3.5 G |
| 4K60 flat, half size (small screen) | 124 M | 0.9 G |
| 8K30 flat, full size (7680x4320) | 995 M | 7.0 G |
| 180 / 360 direct (2 x 2160² eye pixels at 72 Hz) | 670 M | 4.7 G |
| the same at 144 Hz | 1.34 G | 9.4 G |
| software resolve, 4K30 (plus luma and chroma fetch) | 249 M | 1.7 G |

The curves fit in the texture cache, but **nothing here is measured on an Adreno**. If the headset misses frames, the
fallback is a 65³ table (1 fetch) for the direct path only, accepting its error.

**Mips:** only level 0 is converted; the chain is blitted from SDR pixels as today.

**Half-size resolve** (the usual case for a 4K film on a normal screen): its one bilinear fetch averages 2x2 PQ values
before converting. Mid-contrast texture hardly changes, but sharp high-contrast edges and dots get darker than in an SDR
film: a pixel half black, half white paper (203) comes out as 59 (an SDR film today: 114); half black, half 1000 cd/m²
as 98 (SDR: 127). One dot in four: 14 and 25. Accepted to keep the saving; look for thin or dim stars, text and sparks
on the headset. If it shows, turn the half size off for HDR (4x the pixels, 3.5 instead of 0.9 G fetches/s at 4K60).

## 4. 180 / 360 (direct path)

| Choice | Extra per eye pixel | Picture |
|---|---|---|
| convert every tap (up to 8) | 7 fetches **per tap**, up to 56 | exact |
| average the signal, then convert | 7 fetches | fine bright detail goes dim |
| **average the 4th power of the signal, then convert** | 7 fetches + 2 multiplies per tap | close up to 203; brighter bright detail comes out too bright |
| resolve the whole frame instead | 33 M pixels + 133 MB written per 8K frame | exact, throws away what the direct path saves |

Results (P = 1000, 8-bit code; "exact" = convert each tap, then average the light):

| Taps | exact | signal average | 4th power |
|---|---|---|---|
| half black, half 203 | 168 | 59 | 170 |
| one 203 in four | 122 | 14 | 117 |
| half black, half 1000 | 188 | 98 | 246 |
| one 1000 in four | 137 | 25 | 202 |

Chosen: the third. Above 203 it behaves like filtering the light first and converting afterwards, so small bright
lights look bolder than on the flat screen path, and they visibly dim when a seek switches to the resolved picture.
If the owner dislikes that: before squaring, limit each tap to the signal that converts to grey code 250 (about 400
cd/m² at P = 1000; computed on the CPU, one `min` per tap). Then the last two rows give 213 and 150.

Per tap: `q = s*s; sum += q*q` (no `soften`, no `toLinear`, so HDR saves 3 `pow` per tap). Then
`s = sqrt(sqrt(sum/n))`, `toneMap(s)`, `soften`, and `toLinear` if the flag says so (3 `pow` per eye pixel, as SDR with
one tap today). With one tap this equals converting the tap. SDR runs today's shader.

**Switching back to flat.** A direct frame is never resolved, so the resolve image does not hold it. When the
projection returns to Flat before the next frame arrives (paused, or an XR frame between two film frames),
`renderLayersBefore` resolves the held frame once into the resolve image first, as `releaseVideoFrame` does for a
seek (full size with the flat mip chain, `importW/H` set for a later re-conversion, `frameSerial_` bumped so the
screen's layer copies it). Without that the flat screen would bind the slot's NV12 descriptor set, which the
hardware path never wrote — a validation error, and a crash on some drivers. Every reader also refuses that bind on
its own: a hardware frame with nothing resolved draws no picture rather than the never-written set (screen copy,
in-scene screens and their glow, the glass backdrop, the live preview, the music screen). A film opened directly in
180/360 has no resolve target yet; the switch creates it. After the switch the slot reads as a held hardware
picture again (`directActive` off), so a setting change re-resolves it in the call (section 6), and a return to
180/360 before the next frame draws the resolved copy on the sphere.

## 5. Software path

It serves VP9 10-bit, stepping in software, a busy or refused hardware decoder, and frame-sequential 3D.
`copyVideoToNv12` cuts 10 bits to 8, and `swscale` dithers while doing it (seen with FFmpeg 7.1: ordered 2x2). One 8-bit PQ step is
up to 3.4 output codes around 100 cd/m² (10-bit: under 1), so the dither shows as a very fine grain, not as bands.
**Keep the 8-bit upload.** A 16-bit upload would double the staging and stepping buffers; do it only if the headset
shows a problem.

**Add a resolve pass** for HDR software frames rather than converting in four shaders: run it at the end of
`updateVideoTexture` (luma + chroma, level 0 -> `resolveImage`, mips for flat screens, full size). `resolveFrame` is
written for an imported image, so this is its own small recording (the upload command buffer will do).

- The RGBA reader pipelines and `resolveSet` (with its depth bindings, `writeDepthDescriptors`) must then exist without a
  dma-buf: split their creation out of `createYcbcrPipeline`.
- Replace every inline `usingDmabuf && resolveImage != VK_NULL_HANDLE` test with `videoResolved(v)`, meaning "the resolve
  image holds the current picture" (today: screen layers, the live previews, glass, and the `vkDeviceWaitIdle` in
  `createDepthResources`; `sphereVideoPath` tests `usingDmabuf` too). An SDR software frame must make it false again.
- Set `drmUvScaleX/Y` to 1 here: readers of a resolved picture get them as the crop in `conversion.xy`.

## 6. Tags and changes

`VideoFrame` and `DrmVideoFrame` get `HdrInfo { transfer (none / PQ / HLG); bool bt2020; int peak }`, default none.
One function fills it, and `hdrMatrixColorspace` picks the matrix, used by `process_video`, `FrameStep`'s
`Decoder::convert` and the CPU pictures (`scaleVideoToRgba`).
`Nv12Frame` gets it too. `DmabufCopier` copies the whole struct, so stepping copies keep it.

- **Transfer and primaries.** PQ = `smpte2084`, HLG = `arib-std-b67`; anything else is SDR. Software decoder: the
  frame's tag, else the stream's. Hardware decoder: **the stream's first**, else the frame's (the V4L2 wrapper copies
  the driver's values, and V4L2 has no HLG value at all).
- **SEI 147 wins over the header.** An HLG file may say "BT.2020 10-bit" in the header and "really HLG" in SEI 147
  (alternative transfer). Checked with FFmpeg 7.1 and an x265 clip: the stream says `bt2020-10`, software frames say
  `arib-std-b67`. So on hardware the stream tag alone would leave it pale. The override (`hdrApplyHlgSei`) also
  re-evaluates the primaries with HLG: untagged primaries become BT.2020 (before, `bt2020` was computed while the
  transfer was still "none" and stayed false).
- Primaries untagged with PQ / HLG: BT.2020. PQ tagged BT.709: skip step 3. Other tags: treat as BT.709.
- Matrix untagged with PQ / HLG: BT.2020, whatever its size; untagged SDR keeps today's guess (10-bit UHD: BT.2020,
  else BT.709). The CPU pictures use the same rule, not the primaries', so thumbnails and the screen agree.
- **Peak**, first found: stream side data (`MASTERING_DISPLAY_METADATA`, `CONTENT_LIGHT_LEVEL`: MKV / MP4 boxes);
  the first frame's side data (software decoders only); for HEVC on hardware, SEI 137 / 144 in the first packets
  (extend the `fpsei` scan, which today reads only payload 45, only at 40 fps and more; also read 147). Else 1000.
  Scan only seekable HEVC whose header says PQ, HLG, BT.2020 10 / 12-bit or nothing on a 10-bit stream, in the same
  pass as the 3D scan: SDR files tagged BT.709 open as fast as today.
  An x265 clip made here has the values **only** in frame side data, so the scan is worth having. AV1 on hardware
  without container values: 1000.
- **Mid-file:** a change of transfer or primaries in the frames rebuilds the curves and switches pipeline (on
  hardware the stream's tag stays, where it has one). The peak is fixed at
  open (no pumping).
- **Playlists, gapless:** every frame carries its own tags and the default is none, so SDR files and cards after an
  HDR film are untouched. **Three screens:** each has its own tags and curve texture.
- **Switch or brightness changed**: `setHdrConversion` marks every slot's curves dirty and bumps `frameSerial_`; the
  curves are rebuilt and the resolve re-run **on the next frame that screen is given** (a playing film: its next frame).
  A **held hardware picture** (a paused film, its decoder image still imported) is re-resolved **in the setting call
  itself** — App::run calls it on the frame thread, the same thread that presents and renders, so the change shows at
  once, which is the natural way to compare brightness steps. A **direct screen** (`directMode`) has nothing to
  resolve: the call updates `hdrConvert` and the curves, and it picks the change up on its next draw. Once switched
  back to flat it is resolved at the switch (section 4) and counts as a held hardware picture again, so the call
  re-resolves it. A held
  **software** picture, or one released for a seek, keeps its old conversion until its next frame (its decoder image
  is not kept around to re-resolve from). Off = today's pipelines from then on. The 2D-to-3D input and the hover
  preview read both settings the next time they are asked for, so they follow at once.
- **BT.2020 without a PQ / HLG tag** is SDR: today its wide colours are shown as BT.709 (a bit less colourful). Leave it.
- Chroma position stays "midpoint" as today (HDR10 is usually top-left: half a pixel of colour; not this change).
- Log one line without names: transfer, primaries, peak, and where the peak came from.

## 7. Dolby Vision without a base layer

Recognise: stream side data `AV_PKT_DATA_DOVI_CONF` with `dv_bl_signal_compatibility_id == 0` and `dv_profile` 5 or 10.
Do not convert, whatever the other tags say (check this first). Other profiles play through their base layer by its
tags (7 and 8.1: PQ; 8.4: HLG; 8.2: SDR).
Today such a file is decoded as ordinary YCbCr, so the colours are expected to be badly wrong (often green and
purple; no sample was available). It is cheap to say so, once, in the screen's title pill (`setScreenTitle`,
after the open has cleared its "Loading" text):
**"This Dolby Vision video can't be shown with the right colors."**

## 8. Settings (Screens page, group "Picture")

| Row | Values | Line below |
|---|---|---|
| **Fix HDR Colors** | On (default) / Off | Stops HDR films from looking pale and flat. |
| **HDR Brightness** (greyed when off: "Turn on Fix HDR Colors") | Darker / **Normal** / Brighter | How bright HDR films look. |

Not "HDR Videos: Off": that reads as if HDR videos would not play.

Keys `hdr_videos`, `hdr_brightness` (-1, 0, 1). A brightness row is worth it: films differ a lot in how dark they are
graded, and only the headset shows whether 203 is right. It is cheap (it only rebuilds the curves).

**Soften Highlights** stays as it is and works on the converted picture, like on any SDR film. With both on,
highlights are eased twice (white paper 229 -> 222, peak 255 -> 234); that is what the user asked for.

**Small pictures:** thumbnails are always converted, at Normal (they are cached). The hover preview follows both
settings. Thumbnails cached before this change stay pale, so a made thumbnail carries an `hdr` mark. It is **not** extra
bytes after the hints as first planned: the path is stored as trailing bytes, and an old reader would read the mark as
part of the path. Instead the `.meta` magic becomes `PVR3` (was `PVR2`) with the mark in the header; a reader that does
not know `PVR3` refuses the file and the thumbnail is made again, which is safe. The mark is written for every newly
made video thumbnail (not only HDR-sourced ones), so a re-made entry is never invalidated in a loop. When an HDR file is
opened whose cached entry lacks the mark, `noteHdrVideoOpened` invalidates it once; folder mosaics follow when they are
next made. On a share the entry is keyed by its listing: it is checked in memory, so only when the file browser has read
it since the start.

## 9. Tests (`tools/hdr_test.cpp` and `tools/hdr_render_test.cpp`, added to `tools/pool/test.sh`)

- Exact C++ function against the worked table (0.0002). Curves against the exact function (0.5 code), PQ and HLG, P =
  400 / 1000 / 4000, all brightness steps.
- Grey and pure-colour ramps never go down; no NaN or negative over a 33³ sweep of inputs; black is 0; grey stays
  grey (equal channels).
- Peak rules: missing, 0, 50, 10000, 65535, MaxCLL above the mastering maximum.
- Tags from generated clips: HDR10 and HLG in MKV / MP4 (`setparams=...` then libx265), with and without
  master-display / max-cll (checks the SEI scan), a PQ clip with **no matrix tag** (decoded as BT.2020 whatever its
  size), an SEI 147 clip whose header has **no primaries tag** (the stream's primaries become BT.2020 with HLG), and
  an SDR BT.2020 clip that must stay "none". Dolby Vision: the detection function with made-up records (no clip can be
  made). The matrix rule and the SEI 147 override are also unit-tested with made-up frames and parameters.
- Rendering, as built in `tools/hdr_render_test.cpp` (runs on any Vulkan device): the real renderer, every picture the
  compositor would get read back and compared with the CPU conversion. Covered: the software path (PQ grey, HLG grey,
  colour bars, the three brightness steps, the setting off, an SDR frame bit for bit identical with the setting on and
  off); the hardware path through the P010 hook below (PQ grey, colour bars, the three brightness steps, the setting
  off, a tag-less P010 frame bit for bit identical, hardware -> software -> hardware on one screen with the curve
  objects checked to survive the detour); a paused frame re-resolved at full size when the screen grows (HDR and SDR);
  the direct 360 sphere (PQ grey, HLG grey, PQ red through the BT.2020 matrix, the setting off); a held hardware
  frame, flat and direct, follows brightness and on/off rendered with no new frame; flat -> 360 -> flat with no new
  frame shows the held frame resolved on the flat screen (also over a mid-stream format change that dropped the
  resolve target) and follows the setting from there. Lavapipe has no DRM
  modifiers, so `updateVideoDmabuf` is split into "import" and `presentVideoImage`, and the test hands in an uploaded
  P010 image through `updateVideoP010Test` (`PIXELVR_P010_TEST=1` enables the YCbCr conversion without the dma-buf
  extensions) — lavapipe samples it fine. `PIXELVR_TEST_VALIDATION=1` adds the Khronos validation layer when it is
  installed. Not covered: the 1 / 4 / 8-tap footprints as such, glass / glow / 180 software drawables. Note: lavapipe's
  sampler conversion sits about 2 codes below the ideal decode, so the hardware-path tolerances allow that (a missing
  conversion is ~80 codes off).
- Switch off / on / brightness: verified on the next presented frame and, for a held hardware picture, in the setting
  call itself (section 6) — the render test renders those cases with no new frame; a held software picture keeps its
  old conversion until its next frame.
- **SDR unchanged:** existing `.spv` files byte-identical (checked after every step); an SDR frame reads back the same
  with the switch on and off, on both paths; an SDR thumbnail is byte-identical (`picture_test`). All `music_shimmer_test`
  modes pass in the full suite (they render SDR pictures; there is no HDR-specific golden mode).
- Settings rows are found by the laser at every Text Size: `music_shimmer_test --settings` passes in the full suite
  (48 checks); `ui_color_test` covers the new rows' labels and config keys.

Build order: 1) `hdr_tone` + tags + their tests; 2) resolve and software pass; 3) direct sphere; 4) small pictures,
settings, Dolby Vision message.

## 10. For the owner, on the headset

1. An HDR film you know: do faces, skies and dark scenes look like a good SDR version? Which brightness step?
2. Bright lights, fire, neon: natural colour, or too strong / too flat?
3. Smooth skies and dark gradients: any stripes or grain? Also in a VP9 HDR file (software).
4. 4K60 HDR, 8K HDR and 8K HDR 180 / 360: still smooth? Check the GPU time in the performance overlay.
5. 180 / 360 HDR: tiny lights steady when you move your head, and not too bold? Does the picture change visibly on a
   seek? Flat 4K: are thin bright details (stars, sparks, text) still there?
6. A Dolby Vision profile 5 file, if you have one: does the message appear?

Left out: HDR10+ and Dolby Vision dynamic data, profile 5 conversion, scene-by-scene peak detection, HDR still
pictures, 16-bit software upload, output in HDR (the display is SDR).
