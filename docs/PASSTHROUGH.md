# Passthrough

Shows your real room through the headset's own cameras: for a moment, with a button while something plays, or all the time around
the flat screens. The permanent room works in the headset. The button was built 2026-12-23 and is **not yet looked at in the
headset**: see the checklist at the end.

## The button

**Y** (the "Options" action) while something is open and no menu is up:

- Your room fades in within a quarter of a second. All screens turn nearly transparent, 180 and 360 videos too, with their
  subtitles, glow and slideshow bar. The dock, the side panel, the laser and the controllers go away.
- Everything that plays pauses: all screens, music, slideshows, and everything with sound or video on web pages, in every open tab.
  A livestream (web radio too) pauses only with **Pause Livestreams Too** on, as when the headset is taken off.
- "Y: Back to the video" shows for four seconds, a little below where you look. It names the button you have bound.
- **Y** again: the picture fades back, and exactly what played before goes on. What you had paused stays paused.

| Meanwhile | What happens |
|---|---|
| Play | Back, and it plays. Had you paused it yourself, Play starts it. A livestream that never paused runs on |
| Main Menu (or anything else that opens a menu, a dialog or the keyboard) | Back, playback goes on, the menu is there |
| Any other button, the trigger, the sticks | Nothing, only the hint again |
| A file finishes opening, the next track starts | It waits too, and starts on the way back |
| That file takes the screen the music is on | The music moves to the side panel, waits there and goes on with the rest |
| Headset off and on, SteamVR's own menu | Still in your room; nothing starts by itself; **Y** goes on |
| A frame step is still being decoded | It ends unseen; taps that wait are dropped. The video stays paused at that picture |
| The vault locks | What is private closes as always; the rest waits. With nothing left open you are back |
| The headset's software refuses passthrough, or the setting is switched off | Back, playback goes on |
| The app closes | Nothing is saved: the next start is without it |

In the menus **Y** keeps its meaning (File Actions, resetting a 2D to 3D slider), also while screens are unlocked for moving, and
nothing of this answers while a vault combo is entered or recorded.

## Settings

**Settings > Display & Cinema > Passthrough**

| Row | Values | Notes |
|---|---|---|
| Passthrough Button | On / Off | Default On. Off: Y does nothing special while watching |
| Pause in Passthrough | On / Off | Default On |
| Screens in Passthrough | 0, 10, 20, 35, 50 % | Default 20 %. What is left of the screens; 0 % hides them |
| Dimming in Passthrough | 0 to 90 %, steps of 10 | Default 0 %. Only for the button |
| Always Show Room | Off / On | Default Off. The switch that was called Passthrough: the room around flat screens all the time |
| Room Dimming | 0 to 90 %, steps of 10 | Default 30 %. For Always Show Room (was Passthrough Dimming) |

The **Room** color keeps its own place on Display & Cinema. It has no effect while Always Show Room is on, and says so.

## Always Show Room

| What you see | With it on |
|---|---|
| Flat videos, pictures, browser, music, the empty hub | Your room, dimmed |
| 180 and 360 videos and pictures | Solid black, also behind you in a 180 video |
| Opening or closing 180 / 360, switching on or off | A fade of a quarter of a second |
| The next file while 180 / 360 plays | Black until it is open; only a flat one brings the room back |
| Screens, controllers, Solid menus | Opaque, as always |
| Frosted and Glass menus, the dock's tooltips and hints | A darker backing, more of it the less the room is dimmed |
| Screen Glow | The same halo, over the room |

If the headset's software does not offer passthrough, the row is greyed out with the reason, the Room colors stay, and **Y** only says so. If it offers
passthrough but then refuses it, the app goes back to solid for that run and writes one log line. Your choice stays saved.
Only a real refusal counts: the blend mode's own error, or a frame that fails with it and works without. A frame that fails for
another reason does not switch passthrough off.

With the room not shown, nothing changes: the same background color, the same mode, no extra drawing.

## Limits

- The built-in cameras are black and white and soft. You see furniture and people, not text on a phone.
- The app never receives the camera picture. It cannot store or send it, and it cannot blur or sharpen it either.
- Screens are always in front of the room. A very big or far screen looks like a window through your wall.
- Glass menus are also darker in front of a video while Always Show Room is on: the app cannot tell what is behind which part.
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
- Looking around (the button): `src/app/look_around.hpp` decides when it begins and ends, who is paused and who goes on. It holds
  only numbers, no names. `App::updateLookAround` carries it out. Slideshows stand still through `App::picturesHeld`, the same way
  as while the headset is off.
- Meanwhile no screen has a layer of its own (SteamVR shows partly transparent layers badly). All of them are drawn into the eye
  picture, on a transparent background, and two draws over the whole picture finish it: everything times one opacity, then the
  background behind it. So nothing can stay solid, whatever is drawn before them. The hint comes after them.
- Saved in `settings.conf`: `passthrough` and `passthrough_dimming` (Always Show Room and Room Dimming, the names from before),
  `passthrough_button`, `passthrough_pause`, `passthrough_screens` and `passthrough_look_dimming`. Damaged values are corrected.

## Tests without a headset

- `passthrough_test`: all combinations of setting, headset support, content, dimming and Room; off gives exactly the old values;
  fades; opening one file after another; what counts as a refusal; premultiplied math; text contrast on Frosted and Glass, also
  on the pills outside the dock; the alpha written by the eye-pass shaders (read from the sources). For the button: every mix of
  playing and paused, all the interruptions in the table above, a web page that answers late, a livestream that runs on, music that
  changes to its next track in the frame of the press, the fade and its math.
- `music_shimmer_test --lookaround <dir>`: the real renderer on a software graphics driver. A flat, a curved, a letterboxed
  and a side-by-side video, 180, three screens, a music screen and a slideshow picture (2D to 3D too), at several opacities: every pixel of both eye pictures against the expected
  opacity, no layer left, the first and last frame without a jump. Writes pictures before a made-up room.
- `music_test`: the button with real playback: a video, the side panel's music and a picture beside it pause and go on, also with
  the headset off and on meanwhile, with music that moves to the side panel while the room shows, and over a running frame step.
- `slide_change_test`: the slideshow's slide changes also while the room comes, shows and goes: nothing green in the eye pictures or
  in the layer that comes back.
- `ui_color_test`: the page and its rows, saving, damaged values, the greyed-out rows, 12 cards and label widths at every Text Size.

## Checklist for the headset

First: `pixelvr --xrext` ends with `passthrough: possible (ALPHA_BLEND offered)`.

The button:

1. Play a flat video, press Y. Is the room bright and clear enough to grab something, are the screens faint enough at 20 %? Do the
   sharpness or the colors of the picture jump when the fade begins or ends?
2. The same with a 180 and a 360 video, three screens, music (large, and only in the dock), a slideshow, a video on a web page.
   Does everything pause, and does exactly that go on after Y, with sound and picture together?
3. Is the hint easy to find and not in the way?
4. Take the headset off and put it on again meanwhile, open and close the Steam menu: still the room, still paused. Then Y.
5. Leave with Play and with Main Menu.
6. Take the controllers out of view while the room shows: does the Y press still arrive when you pick them up again?

Always Show Room:

1. Switch it on. Does the room show, dimmed evenly in both eyes? Does 0 % look like the room and 90 % almost black?
2. Edges of the screens, the glow, the laser, the controllers and their labels: no dark or bright outline.
3. Video, pictures, browser and Solid menus: nothing of the room shines through.
4. Frosted and Glass menus and the music panel in a bright room: is all text easy to read? Too dark?
5. Open a 180 and a 360 video and close them again: a short clean change, no flash of the bright room, black behind you in 180.
   Also step through a folder of 180 videos whose names do not say so: black during every "Loading...".
6. SteamVR's own camera view (double press on the Steam button) while the room shows, and back.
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
