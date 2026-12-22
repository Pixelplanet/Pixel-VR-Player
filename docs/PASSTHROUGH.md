# Passthrough

Shows your real room around the flat screens, through the headset's own cameras. Off by default.
Built 2026-12-22, **not yet looked at in the headset**: see the checklist at the end.

## What it does

**Settings > Display & Cinema**

| Row | Values | Notes |
|---|---|---|
| Passthrough | Off / On | Default Off. Not a "Room": it is its own switch. |
| Passthrough Dimming | 0 to 90 %, steps of 10 | Default 30 %. Shown only while Passthrough is on. |
| Room | Midnight, Black, Slate, Warm | As before. Shown only while Passthrough is off, because it has no effect otherwise. |

The page holds 12 cards at most, and with 2D to 3D it already had 11. So Room and Passthrough Dimming share one place, next to
Passthrough: you always see the one that does something.

| What you see | Passthrough on |
|---|---|
| Flat videos, pictures, browser, music, the empty hub | Your room, dimmed |
| 180 and 360 videos and pictures | Solid black, also behind you in a 180 video |
| Opening or closing 180 / 360, switching on or off | A fade of a quarter of a second |
| The next file while 180 / 360 plays | Black until it is open; only a flat one brings the room back |
| Screens, controllers, Solid menus | Opaque, as always |
| Frosted and Glass menus, the dock's tooltips and hints | A darker backing, more of it the less the room is dimmed |
| Screen Glow | The same halo, over the room |

If the headset's software does not offer passthrough, the row is greyed out with the reason and the Room colors stay. If it offers
passthrough but then refuses it, the app goes back to solid for that run and writes one log line. Your choice stays saved.
Only a real refusal counts: the blend mode's own error, or a frame that fails with it and works without. A frame that fails for
another reason does not switch passthrough off.

With the setting off, nothing changes: the same background color, the same mode, no extra drawing.

## Limits

- The built-in cameras are black and white and soft. You see furniture and people, not text on a phone.
- The app never receives the camera picture. It cannot store or send it, and it cannot blur or sharpen it either.
- Screens are always in front of the room. A very big or far screen looks like a window through your wall.
- Glass menus are also darker in front of a video while passthrough is on: the app cannot tell what is behind which part.
- How much battery it uses is unknown until it is measured (below).

## How it works

- `src/xr/passthrough_blend.hpp` decides everything, without any headset code: blend mode, background color and opacity, the fade,
  the menus' backing.
- `XrContext` asks for the environment blend modes once at start. While the room is visible, frames are submitted with
  `ALPHA_BLEND` and the eye layer carries `XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT`; otherwise `OPAQUE` and no flag.
  Only public OpenXR is used.
- The eye picture is **premultiplied**: the pipelines blend "over" with alpha adding up as coverage. The background is black at
  the dimming's opacity (30 % dimming = alpha 0.3). Anything new drawn into the eye pass must either write alpha 1 or use a
  blended pipeline; `passthrough_test` checks this.
- Saved as `passthrough=0|1` and `passthrough_dimming=0..90` in `settings.conf`. Damaged values are corrected.

## Tests without a headset

- `passthrough_test`: all combinations of setting, headset support, content, dimming and Room; off gives exactly the old values;
  fades; opening one file after another; what counts as a refusal; premultiplied math; text contrast on Frosted and Glass, also
  on the pills outside the dock; the alpha written by the eye-pass shaders (read from the sources).
- `ui_color_test`: the two rows, saving, damaged values, the greyed-out row, 12 cards and label widths at every Text Size.

## Checklist for the headset

First: `pixelvr --xrext` ends with `passthrough: possible (ALPHA_BLEND offered)`.

1. Switch Passthrough on. Does the room show, dimmed evenly in both eyes? Does 0 % look like the room and 90 % almost black?
2. Edges of the screens, the glow, the laser, the controllers and their labels: no dark or bright outline.
3. Video, pictures, browser and Solid menus: nothing of the room shines through.
4. Frosted and Glass menus and the music panel in a bright room: is all text easy to read? Too dark?
5. Open a 180 and a 360 video and close them again: a short clean change, no flash of the bright room, black behind you in 180.
   Also step through a folder of 180 videos whose names do not say so: black during every "Loading...".
6. SteamVR's own camera view (double press on the Steam button) while Passthrough is on, and back.
7. Steam menu open and closed; headset off and on again.
8. Switch it off: everything exactly as before.

### Power measurement

`pixelvr --bench` knows `passthrough 0|1` and `dim <0-90>` (a bench always starts with passthrough off). Example, one minute each:

```
open 1 flat mono /home/steamos/Videos/test-4k.mkv
step warmup 30
step black-1 60
passthrough 1
dim 30
step room-1 60
step room-2 60
passthrough 0
step black-2 60
quit
```

Compare watts, graphics time and missed frames in the power log. Repeat with three screens. If the room costs more than 1 W, the
setting should say so.
