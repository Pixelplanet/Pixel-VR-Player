# Watch Together: design

A plugin that keeps the same **video** in step on several devices over the public **Syncplay** protocol. Friends on a PC can join
with the official Syncplay client and VLC or mpv. No server or protocol of our own.

Marks: **[W]** seen on the wire (official server 1.7.7, commit 49e2a1b, on 127.0.0.1; official client with mpv), **[S]** read in
the Syncplay source, **[M]** checked with a throwaway model of section 6 against that server (and the official client), **[P]**
read in the player's code (v1.30.0), **[A]** assumed.

## 1. Protocol

TCP, one JSON object per line, ended by `\r\n` [W]. One object may hold several commands [W]. Ignore unknown keys and commands. The
server disconnects on an unknown command or bad JSON [W], so send only what is listed here.

### 1.1 Connecting

    > {"TLS":{"startTLS":"send"}}
    < {"TLS":{"startTLS":"true"}}                    then the TLS handshake ("false": no TLS) [W]
    > {"Hello":{"username":"Guest-481","room":{"name":"mint-frog-lamp-road-sun"},"password":"<md5 hex, only if set>",
         "version":"1.2.255","realversion":"1.7.5","features":{"sharedPlaylists":false,"chat":false,
         "featureList":true,"readiness":true,"managedRooms":false,"persistentRooms":false,"uiMode":"CLI"}}}
    < {"Set":{"ready":{...}}}  {"Set":{"playlistChange":{...}}}  {"Set":{"playlistIndex":{...}}}              [W]
    < {"Hello":{"username":"Guest-481","room":{"name":"..."},"version":"1.7.5","realversion":"1.7.7",
         "features":{"isolateRooms":false,"readiness":true,"maxUsernameLength":16,"maxRoomNameLength":35,...},
         "motd":"..."}}                                                                                      [W]

- `"version":"1.2.255"` is for old servers, as the official client does [S]. Never show `motd`. Always send `features`: server 1.7.7
  fails on a Hello without it [W].
- Use the name and room **from the reply** ("is `setBy` me?" compares with it): names are cut to 16 characters and a taken one
  gets `_` (also if taken in another room); rooms are cut to 35 [W]. Cuts happen on UTF-8 character boundaries (a name with
  `é` must not be split mid-character: the server answers "Not a utf-8 string" [W]).
- After Hello: ready `false`, `Set file` (if a video is followed), `{"List":null}`. Bytes already waiting behind the `"true"` line
  were not protected: close.

### 1.2 Sent after Hello

Besides `State` (1.4) and `List`, only these two; no playlist, chat, room change or controller message:

    {"Set":{"file":{"name":"**Hidden filename**","duration":5025.4,"size":0}}}
    {"Set":{"ready":{"isReady":true,"manuallyInitiated":false}}}

The name is always Syncplay's hidden-name marker, which others accept as "same name" [S]. Ready is `true` while a video is
followed and can play. An official client that is not ready, in a room where someone is not ready, only becomes ready on its first
press of play [S]. We never wait for others' ready.

### 1.3 Read

| Message | Use |
|---|---|
| `TLS`, `Hello`, `State` | as above and below |
| `{"List":{ROOM:{USER:{"file":{..} or {},"isReady":..}}}}` | who is in **our** room, their durations; `isReady` may be `null` |
| `{"Set":{"user":{U:{"room":{"name":R},"event":{"joined":true,..}}}}}` | U joined, if R is our room [W] |
| `{"Set":{"user":{U:{"room":..,"file":{"name":..,"duration":600,"size":..}}}}}` | U opened a file [W] |
| `{"Set":{"user":{U:{"room":..,"event":{"left":true}}}}}` | U left [W] |
| `{"Set":{"user":{U:{"room":{"name":other}}}}}`, no event | U moved away: as "left" [W] |
| `{"Error":{"message":"..."}}` | below |
| `Chat`; `Set` ready, playlist..., features, controllerAuth, newControlledRoom, room | ignored |

Without `isolateRooms` the server also reports other rooms, and `List` holds every user on it [W]: drop them. An official client
by default sends its **file name and size** [W]: read only `duration`; never log or show the rest.

Errors [W]: `"Password required"`, `"Wrong password supplied"`, `"Not enough Hello arguments"`, `"Unknown command 1"`, `"Not a
json encoded string ..."`; the server then closes. The text follows the server's language [S]. Before Hello: show it and leave the
room, no retry. After Hello: reconnect. An Error naming `startTLS` is an old server without TLS [S] (section 2). Old servers [S]
may lack `features`, ready and `realversion`: all optional, use limits 16 / 35.

### 1.4 State: the heart

The server sends one to each client every second, and at once after somebody's action [W]:

    < {"State":{"ping":{"latencyCalculation":1798403941.969,"serverRtt":0.0004,"clientLatencyCalculation":5012.31},
                "playstate":{"position":102.0,"paused":true,"doSeek":null,"setBy":"Anna"}}}

The client answers **every** State with one State, and sends one unasked only for a user action. **First act on the news (room,
phase), then write the answer.** The answer to a forced State always carries the echo (below); the old position would pull a skip
back:

    > {"State":{"playstate":{"position":102.0,"paused":true,"doSeek":true},
                "ping":{"latencyCalculation":1798403941.969,"clientLatencyCalculation":5012.40,"clientRtt":0.05},
                "ignoringOnTheFly":{"client":1}}}

**Ping.** Echo `latencyCalculation` unchanged (6 decimals). `clientLatencyCalculation` is our monotonic clock in seconds; the
server returns it (plus its handling time), so `rtt = now - it` (keep 0..5 s; average 0.85 old + 0.15 new; delay = average / 2)
[S]. While playing, the room position **now** is `position + delay + time since it arrived`. The server adds its own delay
estimate to what we send [S], so we add none.

**The room position is that of the slowest watcher with a file** (the server takes the minimum about every second; `setBy` names
that watcher) [W]. So:

- Our position may only be reported as ours while we are in step. Otherwise we report **the room's own position, moved forward in
  time** ("echo"). Echoes did not drift in 150 s with 50 ms delay and 40 ms jitter [M].
- "Our position" is the last `media.state` moved forward by its `clock` while playing, at most 0.3 s (v1.30.0 cannot say it stalls).
- Once a file is set, do not just leave out `playstate`: the server takes us as standing still and pulls everyone back [W].
  **Exception:** before our first accepted room State we send none — our own position would yank the room (a joiner answering
  "paused, 0" stops it [W]); a watcher without a position sorts last.
- The `paused` we send is the **room's last accepted value or the user's new choice**, never read from our player. A client that
  answers new state with its old one makes a pause/play loop [W].

**ignoringOnTheFly.** Two counters stop old news from undoing new news: `S` (server's number, to confirm) and `C` (our unconfirmed
actions), both 0 at connect.

| When | Do |
|---|---|
| State arrives with `ignoringOnTheFly.server = n` | `S = n`, `C = 0` |
| else it has `client = C` | `C = 0` |
| then, only if `C == 0` | accept its `playstate` |
| we answer | add `playstate` if `C == 0` or `S != 0` |
| we send a user action | first `C += 1`; **always** add `playstate`; `doSeek:true` for a seek |
| every message we send | add `"server":S` if `S != 0`, then `S = 0`; add `"client":C` if `C != 0` |

The server raises its number each time it forces news on us, and until we return that exact number it **ignores our playstate**
and sends no regular State [S] [W]. The message that returns it is already read [W], so it must hold the state we just accepted. A
user action that crosses a forced State is lost and the room wins [W]: fine, we follow. (The official client would leave
`playstate` out of a second action while `C != 0` [S]; we do not.)

Server rules [S] [W]: a changed `paused`, or `doSeek`, is forced on everybody, the sender too (then `setBy` = sender: not news for
the sender). A new room is paused at 0. A joiner's first answer counts like any other: a joiner answering "paused, 0" stops the
room [W].

**Strict reading.** `paused` is a boolean **or the number 0 / 1** (the official client with mpv sends `0.0` [W]). `doSeek` counts
only as boolean true. `position`, `duration`: finite numbers, 0..1e6. Anything else: ignore it.

### 1.5 Time-outs and limits

- The server drops a client that sends no State for 12.5 s [W]; we reconnect after 12.5 s without one. Connect, TLS handshake, Hello
  reply: 10 s each.
- A line over 256 KiB or over 200 lines a second: disconnect. (The official client stops at 16 KiB [S], but `List` on a shared
  server can be long.) At most 32 users and 50 lines per loop turn, so the player is always read; a `Set user` event with a name
  over 64 bytes is ignored and no new user entry is kept beyond 32 (a flooding server must not grow memory without bound). Server
  text: no control or direction characters, cut to 16 / 80.
- Remote news makes at most one seek and two play/pause a second (keep the newest). Network input can only play, pause or seek the
  followed video, within 0..duration.

## 2. Encryption

**Home** address: the *typed* host is a private IP literal, `localhost`, a name without a dot, or ends in `.local`, `.lan`,
`.home.arpa`; **and** the connected address is private (127/8, 10/8, 172.16/12, 192.168/16, 169.254/16, ::1, fc00::/7, fe80::/10).
All else is **public**, also a public name pointing at a private address, and 100.64/10 (Tailscale). IP literals are parsed
**before** the no-dot rule (an IPv6 literal has no dot but is not automatically home), and every accept/refuse decision uses the
**connected** address (`conn_.home()`), not only the typed text: a dotless name that resolves to a public address is public.

| Server offers | Public | Home |
|---|---|---|
| TLS, certificate and name good | use it | use it |
| TLS, certificate or name bad | refuse | use it, say "server not verified (home network)" |
| no TLS | refuse: "This server has no encryption" | connect, say "Not encrypted (home network)" |

Public: nothing (no Hello, no password) before the checked handshake. TLS 1.2 or newer. Always set the typed host as the expected
name (Mbed TLS refuses the handshake without one); an IP literal then matches the certificate's IP names [W]. An old server that
answers `startTLS` with an Error: public refuses, home reconnects without asking.

### Library

| Option | Size added | Effort | Verdict |
|---|---|---|---|
| **Mbed TLS 3.6 LTS, static** (`libmbedtls-dev`) | ~0.8 MB (measured x86_64 probe) | medium | **chosen** |
| OpenSSL 3, static (`libssl-dev`) | ~7 MB (measured, with zlib and zstd) | medium | too big |
| The system's `libssl.so.3` | 0 | low | needs SteamOS's library version: ruled out |

Mbed TLS: Apache-2.0 (our pick of its two licences), works non-blocking, checks host and IP names. A static probe (3.6.6, Debian
trixie) did STARTTLS and TLS 1.3 with the official server and rejected a wrong name and an unknown CA [W]. The arm64 package has the same static files
[A]. Call `psa_crypto_init()` first.

**CA certificates:** the first file that loads: `$SSL_CERT_FILE`, `/etc/ssl/certs/ca-certificates.crt` (Debian; SteamOS / Arch too
[A]), `/etc/ssl/cert.pem`, `/etc/pki/tls/certs/ca-bundle.crt`. A few unreadable entries are fine. None loads: refuse public
servers and say so.

Build: an own CMake block; without Mbed TLS the plugin is skipped with a message. Add `libmbedtls-dev` to `tools/pool/setup.sh`
and CI; licence into `third_party/licenses/`, `THIRD_PARTY_LICENSES.md` and **the plugin folder** (it ships alone): the CMake
block copies `third_party/licenses/mbedtls-LICENSE.txt` and `plugins/LICENSE` (MIT) next to the binary.

## 3. What the user sees

`plugin.json`: id `org.pixelvr.watch-together`, name "Watch Together", permissions `playback`, `control`, `network`, `ui`;
`"neverVault": true`.

| key | type | label | default |
|---|---|---|---|
| `join` / `leave` (swapped with `ui.settings`) | action | Join room / Leave room | |
| `room` | text | Room (tell your friends) | empty |
| `newroom` | action | Make a new room name | |
| `name` | text | Your name (up to 16 letters) | empty: `Guest-NNN`, saved at first join |
| `server` | text | Server (the same for all friends) | `syncplay.pl:8999` |
| `password` | text | Server password (own server only) | empty; shown and stored as plain text |

The default server is one of the official client's public ones [S]. Friends need the same server **and port**. No port typed: 8999;
`[v6]:port` allowed.

**What the player can show** [P]:

- The plugin's page: one row per setting with its value (also the password), and at the top the status followed by the manifest's
  description. Keep the description to one short sentence.
- Notices appear on that page and above the control panel, **never over the video**. With the panel hidden, a friend's pause comes
  with no message until the panel is opened.
- `ui.settings` must keep the same rows in the same order: an open keyboard writes back by row number.

**Never join by itself** after a restart ("joined" is not saved): a forgotten room would show others the length of what you watch
and move your video unasked. Changing server, room, password or name while joined leaves ("Press Join room"). A field counts as
changed only when the player's value differs from the **last value the player told us** and from the value in use: the player
answers every `settings.set` with **all** text settings [P], so without that an echo of a value we just saved — or one not saved
yet — would look like a user change and leave the room on the first Join.

**What others learn:** the server sees your IP address, your name, the room, and the length and position of the video. Others in
the room see all but the IP address. Say this in the plugin's one-sentence description.

**Room names:** five words with `-` from our own list of 1024 short words (3 to 5 letters, easy to say, none rude, and no two
that sound the same — a name read aloud must not be typed wrong): 50
bits from `getrandom`, at most 29 characters. Join with an empty room makes one. Typed text made only of list words is tidied
(lower case, spaces become `-`), so it can be typed as heard. Other text is used as typed; under 12 characters: notice "This room
name is easy to guess".

### Status line (`{with}` = "With Anna, Ben", cut to fit)

The host cuts status and notice texts to 120 **bytes** [P], so every text we send is cut to 120 bytes on a character boundary
before it goes out.

| State | Text |
|---|---|
| not joined | Not connected. Press Join room. Nothing is sent before that. |
| connecting / retrying | Connecting... / Connection lost. Trying again in 8 s. |
| no video / alone | In the room. Open a video. {with} / Waiting for friends. Room: mint-frog-lamp-road-sun |
| not shareable | Not shared: music, pictures and web pages. Open a video. |
| loading / catching up / waiting | Getting your video ready... / Catching up... / Waiting for the others... |
| playing / paused | Watching together. {with} / Paused for everyone. {with} |
| other video | Anna opened another video. Open the same one, or leave and join again. |
| away / ended | Headset off: paused for everyone. (only when it did) / End of the video. |

At home add " Not encrypted (home network)." or " Server not verified (home network)."

Errors (level `error`): "This server has no encryption. Not connected." · "Cannot check that the server is real (certificate). Not
connected." · "Server not found. Check the address." · "The server does not answer. Check address and internet." · "The server
says: {text}" · "This server address is not valid." A room starting with `+` may have a leader [S]: warn "Only the room leader may
be able to play and pause here."

### Notices

"Anna joined" · "Anna left" · "Anna paused" · "Anna pressed play" · "Anna skipped to 1:02:03" · "Anna's video has another length.
It may be another version." · "Anna opened another video" · "Paused for everyone. Press play to start." · "This is not a video:
nothing is shared" (once) · "Connection lost. Trying again." · "Connected again" · "Your device cannot keep up. The others will
wait." · "Room name: mint-frog-lamp-road-sun" (a new name was made, or the room was empty at Join)

The player drops notices closer than 3 s: keep one waiting, send it after 3.1 s, newest wins (but join and skip do not replace
errors or "another video"). No notice for our own actions.

## 4. Which video

- **A video:** `media.open` with `private:false`, `source` not `http` (a web page is never shared), and on `apiMinor` 1
  `content:"video"` and not `vault`. On `apiMinor` 0: the `fileName` extension is not audio or picture, and the duration is
  30 s or more. (`source` is `local`, `smb`, `sftp`, `webdav`, `plex`, `jellyfin` or `http`; only `http` is excluded.)
- On Join: the **selected** screen's video. Otherwise the next video opened (selected screen first) — including one opened on a
  screen that is not selected yet, when no other screen has a shareable video open (the host sends `screens` after `media.open`
  [P], so the new screen is not yet marked selected; the check excludes the screen that just opened, which would otherwise count
  itself). It stays followed until it closes, whatever gets selected — and when it closes because a new video replaces it (the
  host sends `media.close` with reason `replaced` immediately before every new `media.open` on the same screen [P]), the next
  video on that screen is followed too, whatever is selected then.
- Music, picture, slideshow, web page, private or vault item where a video was expected: one notice; nothing about it is sent.
- **Settle:** for 2 s after `media.open`, and after every (re)connect until the `List` reply is in, nothing counts as a user action
  (the player may jump to the remembered position) and the player gets no command. Echo meanwhile. A play or pause pressed in these
  2 s is overruled by the room. The lead / follow decision after a (re)connect uses the **first `List`** that arrives, not the state
  at settle end: a friend who joined meanwhile would otherwise make us both follow a fresh room that is paused at 0 — nobody leads.

When the video is ready:

1. First video since Join: another user has a file → follow the room. Nobody has → **lead**: send our position and play/pause as a
   user seek.
2. Same file name as our video before (compared on the device only) → follow.
3. Since our previous video started, another user changed from one file to one of this length → follow: they moved first. "They
   moved first" means their change reached us **after our previous video opened and before this one** — when both devices
   auto-advance to the next episode together, each would otherwise see the other's change and both would follow (nobody leads,
   and the room still holds the old episode's end position). Whoever opened first leads; the other follows.
4. Else it is new → others have a file: **lead paused**: pause (only if our player is playing — a pause command the player is
   already in gets no answer and would stay pending), send our position with `paused` and `doSeek`; notice "Paused for
   everyone. Press play to start." Send `Set file` **before** that State. Alone: **lead** as in 1 — play on, do not pause our own
   video.

**Another user opens another video** (had a file; the new duration differs by more than 0.5 s from their last one **and** from
ours): **hold**. (With 2.5 s here, the next episode of a series, often about as long, would send us to its start.) Stop following
the room, leave our video as it is (the old episode plays on), echo, ready `false`, our play / pause / skip stay local. Hold ends
when we open a video of their length, when they return to ours (then follow), or when they leave — judged by **their file as it
is now**: their changes and their leaving while our video was closed or in the settle are only watched in phase Hold, so the
decision at settle end reads the user list, not a remembered length. After a reconnect the same list decides: if others have
files and **none** is within 2.5 s of our length or has a length we took for another version of our video when we joined or when
they came with their first one (everyone is on another video), we hold instead of following — following the
fresh room would seek us to its start (0:00 after a server restart), and leading would yank them; if somebody is on our length
again, or nobody has a file, a hold from before the disconnect ends. Leave and Join again always syncs. So the first to open
the next episode waits at its start (or presses play); the other finishes, opens it, and joins where the first one is.

## 5. Same video?

Durations within 2.5 s (the official limit, on rounded values [S]) are the same. On join, or on another user's first file: warn
once if not. **Never block**: sync anyway. Only a *change* of video in a running session holds (section 4).

## 6. Staying in step

A pure function, no I/O, tested on its own:

    Action step(Memory&, const Room&, const Player&, long long nowMs);
    // Room:   known, position (moved to now), paused, setByMe, sample number, alone
    // Player: position (moved to now), duration, playing, seeking, stalled, scrubbing
    // Action: none | play | pause | seek(target)

Phases: `Idle`, `Settle`, `CatchUp`, `Synced`, `Wait`, `Hold`, `Away`, `Ended`. We report the player's position only in `Synced`
and `Wait`, with a video open, and not while our own correction seek is still unanswered or loading; in all others we echo.
`Settle` ends in `CatchUp` (or in a lead, section 4). `d = ours - room` (positive: we are
ahead). First matching row wins.

| # | Case | Action |
|---|---|---|
| 1 | room unknown, or Idle, Settle, Hold, Away, Ended | none |
| 2 | user scrubbing, or our command not yet seen | none |
| 3 | player's play / pause differs from the room's (not in Wait; not for a room pause within 2 s of our end) | play / pause |
| 3a | a seek running, or waiting for data | none |
| 4 | room or our position within 5 s of the end | none |
| 5 | room paused | `abs(d) > 0.5`: seek(room), once after each pause, skip or join; else Synced |
| 6 | CatchUp, `abs(d) <= 0.5`, or alone | Synced |
| 7 | CatchUp, `d < -0.5` or `d > 4`, 1 s after the last seek finished (a new skip: at once, but never faster than the rate limit below) | seek(room + seek time + 0.3) |
| 8 | CatchUp, `0.5 < d <= 4` | pause (Wait) |
| 9 | Synced, `setByMe` (we are the slowest) | none |
| 10 | Synced, `0.5 < d <= 4`, two samples in a row | pause (Wait) |
| 11 | Synced, `abs(d) > 4`, two samples | CatchUp (row 7 seeks) |
| 12 | else | none |

- **Wait** lasts `d` seconds and then until `d <= 0.2`, at most 10 s; a room pause or skip ends it. Then `Synced`. So a side whose
  room stands still (the other one is waiting for data) stays paused; resuming after `d` seconds led to seeking back [M].
  Its end is looked for on every tick, not only when a State arrives (one a second): it lasted up to a second too long.
- **Our own wait never stays behind:** if we stop following while in `Wait` (Hold, Leave, connection lost), play again.
- **Cooldown:** 3 s after a correction in `Synced`. Real news (skip, pause, play) is never delayed.
- **From the end:** when our player ended and we are catching up, rows 3 and 4 are skipped so row 5/7 can seek back — the player
  ignores `play` at its end [P] and our own near-end position must not block the seek. Row 5's once-per-pause seek is also marked
  done when we are already in step, so small drifts (frame steps while paused) are not sought back.
- **Seek time:** what the last seek **issued while playing** took, from command to position moving (`seeking:false` on
  `apiMinor` 1); start 1.0 s, keep 0..30 s. A paused seek's wait is the pause, not the seek — and a pause **during** the load
  stops the measurement too (any sample with `playing:false` while the seek loads), or the pause would be measured as seek
  time. The seek's own tracking (target,
  sent-at, deadline) is kept apart from play/pause commands: a play/pause issued while a seek is still loading must not finish
  the load early or falsify the measured time. No averaging: with it, a side whose loads take 3 s gave up [M].
- **Giving up:** after 3 seeks in one catch-up (each skip, return or reconnect starts the count again): `Synced` anyway, and row
  11 is off for 30 s. We report the truth, so the others wait for us.
- **Somebody else skipped** (forced State, `doSeek`): `CatchUp`, seek at once — but never faster than the rate limit (1.5), or a
  flooding server could cause an endless seek loop. They paused: pause, then row 5. A room pause within
  2 s of our end is the other side reaching the end: play on (row 3).
- **We skipped:** `Synced`, report our target (also while still loading), no correction for 1 s. The others come to us; we never
  load twice. While a seek **we ordered** (a correction, row 5/7) is still unanswered or loading we echo the room instead: the
  player has not moved yet, and our old position would pull the room back (the server takes the smallest). The user's own skip is
  different — the player shows its target at once, so it is reported as our position.

### What is a user action

Remember what our own commands should lead to (kind, target, deadline: 2 s, seek 10 s). A `media.state` that matches is ours: use
it up, **send nothing**. Otherwise:

- position jumped more than 1 s (paused: 0.5 s; the playing threshold when either side plays) from the expected **and** from the
  last position (so a stall is no skip): user seek. This is checked **before** the `playing` change: a seek from the end starts
  the player again (not-playing → playing) [P] and would otherwise be read as a plain play, losing the skip. With `scrubbing`:
  wait for its end, then compare with the position from **before** the scrub (the last position already follows the scrub samples).
- `playing` changed: user pause / play.
- Not a user action: in Settle or Away, and for 2 s after Away (the player's own headset pause arrives just **after** `worn:true`
  [P]); the end of the file (`ended`; on `apiMinor` 0 a pause within 2 s of the end); after the end, or in the last 3 s, a jump to the
  start and the play that comes with it (Loop). `result ok:false` or deadline passed: forget the command and decide again.
- A position that stands still right after our own seek is that seek loading, not waiting for data.

A user action also changes **our copy of the room at once** (position, `paused`, `setByMe`), or row 5 would undo it before the
server answers. The echo is computed **before** the copy is overwritten, and outside `Synced`/`Wait` the copy keeps the echo:
sent after the overwrite it would be our own position, and a catching-up side would pull the room back to it. Play / pause is
sent with our position in `Synced`, else the echo; a seek with the player's target. In `Wait` the
picture is paused, so the button means play: it only ends the wait and sends nothing.

### Why two sides do not chase each other

The room is the slowest one's position. So of two sides only the one **ahead** sees a difference; the slowest sees itself
(`setByMe`) and does nothing. A side catching up echoes and is invisible to the others. Who skipped never corrects their own skip.
Own commands are never sent back.

**A. Drift.** A at 101.5, B at 100 (room = B). A, two samples later: `d = 1.5`, pauses 1.5 s. B does nothing. A resumes, about 0.1 s
late: inside 0.5. Done. [M]

**B. 200 ms delay each way.** A skips to 600. B learns it 0.2 s later as `600 + delay`, answers "playing, 600.2" (echo) and seeks to
601.2. A sees only its own position. B lands; if early it waits, if late it catches up. A pause reaches B 0.2 s late: `d = 0.2`,
nothing. [M]

**C. B needs 3 s for every seek.** A skips to 600 at t=0; B seeks to 601.3 (guess 1 s). t=3: B at 601.3, room 603; seek time now 3
s. t=4: seek to 607.3; t=7: room 607, `d = 0.3`: in step. A was never touched. A slow A is waited for by B; both slow works the
same. Loads of 3, 7 and 12 s, and ones changing between 3 and 5 s, all landed with at most two seeks [M]. If B never gets there,
the third try ends it and A pauses or seeks back once.

**D. Official client on the other side.** Its rules [S]: ahead of the room by 1.5 s: speed 0.95 until within 0.1; by 4 s: rewind;
no fast-forward in a normal room by default; all only when `setBy` is someone else. Our 0.5 s lies inside its 1.5 s. When it is
ahead, we are the slowest and do nothing while it slows down (2 s takes 40 s) or rewinds [W]. When we are ahead, it is the slowest
and does nothing while we pause. Its own corrections are not sent as seeks [S].

## 7. Ready, waiting, away

| What | Behaviour |
|---|---|
| Loading, Settle | echo, ready false |
| Waiting for data (`buffering`; `apiMinor` 0: playing, same position for 0.5 s) | report the true position: the others wait (ours stay paused, official rewinds past 4 s). After 10 s: CatchUp, the others go on. Only in `Synced`/`Wait` **and with a video open** — a closed or holding player echoes, or its position 0 would yank the room |
| A seek of ours running (`seeking`, or position not yet moving; on `apiMinor` 0 our own seek still loading counts while playing) | echo (the user's own seek: report the target) |
| Scrubbing | echo, no correction; one user seek at the end |
| End of the video | Ended: echo, send no pause. A later skip or play, from anyone, goes to CatchUp — and seeking back from the end works (rows 3-4 skipped, section 6). The player ignores `play` at its end [P]: only a seek starts it again |
| Followed video closed | Idle, echo, ready false; the stall/seek/command tracking is cleared, so a closed player never reports position 0 |
| Headset off (`worn:false`), or playing and no tick for 1.5 s | Away at once: echo, no commands. After 5 s, if we were following a playing room and our player has paused or gone silent: **pause for everyone**, once. Still playing and ticking (the player's "Pause Playback" setting is off): leave Away and carry on. Leaving Away needs `worn` **and** ticking again: a stopped frame loop without `worn:false` stays Away (no flapping) and pauses the room after 5 s |
| Headset on again (`worn:true`, or ticks again) | follow the room (CatchUp). No play of our own; nothing is a user action for 2 s |
| Connection lost | noticed at once when the socket fails (also while ready, not only at the 12.5 s timeout). Video plays on. Retry after 1, 2, 4, 8, 16, then 30 s, while joined; reset after 30 s connected. Back: follow the room (lead only if nobody has a file). A join attempt that fails **before Hello** (address, certificate, no answer, server Error): show the error and leave — no retry |

**Why headset off pauses the others:** the player pauses itself about 3 s later (unless that setting is off [P]), pause is shared,
and friends watching together wait for each other. Anyone can press play to go on; the one who was away catches up. In Hold, Ended
or without a video, taking the headset off changes nothing for others.

## 8. Threads and structure

One thread, one `poll` through `Io::pump` (player's stdin, socket, DNS pipe), 50 ms tick.

- DNS: `getaddrinfo` in a short-lived detached thread that answers through a pipe; drop stale answers. Each answer is
  written in **one atomic write** (at most `PIPE_BUF` bytes), or the reader can see half an answer on the non-blocking
  pipe and mistake it for corruption. The answer's **generation is checked before its ok**: an old failed lookup must not
  break the next Join ("Server not found" with no connection made). Leave with `_exit`, so a hanging lookup cannot delay shutdown.
- Connect non-blocking, try each address in turn. TLS `WANT_READ` / `WANT_WRITE` set the poll events. Sending goes through a
  buffer (64 KiB cap) flushed on `POLLOUT`. Nothing blocks on the network.
- Write status and other lines to the player only when they change: with the headset off the player may stop reading, and a full
  pipe blocks the plugin (the server then drops it).
- Files: `main.cpp` (loop, player messages, settings, texts), `sync.hpp` (section 6, pure), `syncplay.hpp` (messages, counters,
  ping), `net.hpp` (DNS, socket, TLS), `out.hpp` (lines to the player), `words.hpp`, `plugin.json`. Read `apiMinor`, `content`, `vault`, `seeking`, `ended` from
  the raw messages; the SDK header does not change.
- **Log:** events and counts only. Never names, titles, paths, addresses, rooms, users, passwords or received lines.

## 9. Tests

`tools/watch_together_test.py plugins/watch-together` (the **source** folder; the script builds the plugin itself) plays the
player (`apiMinor` 0 and 1, settable seek time) against the
official server from `~/syncplay` on 127.0.0.1 (plain; TLS with a throwaway CA that has `keyUsage`; password). Pure logic:
`tools/watch_together_sync_test.cpp`. Scratch HOME, no outside network; a missing server fails. The simulated player samples position
and clock together, applies commands within milliseconds, and sends `media.state` exactly like `plugin_host.cpp update()` [P]:
on a changed snapshot (playing, buffering, scrubbing, rate), on a position more than 0.35 s off the expected one, or on the
250 ms tick while playing — so the end of the video is reported and a paused or ended screen then goes quiet; `settings.set` is
answered with all text settings, like the host [P]. Measuring a stale position against a fresh clock
showed phantom offsets of exactly one tick.

1. No socket before Join; not joined after a restart; Leave closes.
2. Through a logging proxy every line is as in 1.1 / 1.2 / 1.4; no name, title or path in any line, stderr or `log`.
3. Music, picture, slideshow clip, web, private, vault, under 30 s: nothing about it is sent.
4. TLS: good; wrong name, unknown CA, expired, none, when public (hook `WATCH_TOGETHER_STRICT=1` treats all as public; it can only
   tighten) and at home; bytes after `startTLS true`; password right and wrong.
5. Two plugins with the same name: play, pause, seek both ways; join a playing room; lead in an empty one; one user action = one
   `client` action; 20 quiet seconds send none (no loop).
6. Counters as in 1.4; an action crossing a forced State; `paused` as 0.0 / 1.0.
7. Pure table: every row of section 6, both sides of each limit, cooldown, give-up.
8. Examples A to C (proxy with 200 ms each way, 3, 7 and 12 s seeks) end in step in time, then stay silent; the skipper seeks
   once. A scripted peer with the official client's rules (D). Optional by hand: official client with `mpv --vo=null`.
9. Own echoes, stall, scrub, resume jump, repeat, end of file: nothing sent as a user action. Hold, Leave and a lost connection
   during `Wait` leave the video playing. A stall of 8 s makes the other side pause once and never seek back; frame steps while
   paused are not undone.
10. Away by `worn:false` and by silence; return with the player's pause arriving after `worn:true`; "Pause Playback" off; headset
    off in Hold. Reconnect with growing pauses; server restart. Next episode: both orders, same and other length, both at once.
11. Bad server: huge line, flood, NaN, 1e999, negative, wrong types, deep JSON, control characters, hanging DNS and
    handshake: the player is still answered; only allowed commands for the followed video.
12. Show once that key checks can fail (break the echo rule or a limit; see red).
13. Part `findings`: one end-to-end scenario per review finding that can be reproduced — joining a paused room (the leader is not
   yanked back), closing a buffering video, skipping back from the end (both API levels), both auto-advancing together (exactly
   one leads), Away by silence with the frame loop stopped, Hold ending when the other returns, the first Join with empty
   settings, "Make a new room name" while joined, a UTF-8 name, a video on a not-selected screen, a lost connection noticed at
   once.
14. Part `hold`: the second-review scenarios — a hold over a server restart (both reconnect orders; neither side may be sought
   afterwards), a hold that must end when our video was closed or in the settle while the other returned or left (three
   variants), and the next episode on a not-selected screen keeping the follow. The simulated player sends `media.close`
   (`replaced`) before every `media.open` that replaces a video, like the host [P].

## 10. Left out, and open

Left out: speed changes, chat, shared playlists, controlled-room passwords, ready buttons, matching by file name, more than one
followed screen, a user list beyond the status line, own server, Quest. Known limits:

- With player v1.30.0, "waiting for data" and seek time are guesses, and a Plex / Jellyfin music title without an extension could
  count as a video.
- With v1.30.0, if the user turns on "Use With Vault Videos" for this plugin, a vault video looks like any other: its length and
  position (never its name) would be shared. The plugin cannot tell.
- The *other* side cannot tell a new episode of the same length (within 0.5 s) from a restart: it goes to the start of its own
  episode until it opens the new one.
- **A friend with the official client who opens the file after the others started moves everyone to 0:00, paused** [W, with mpv; two
  official clients do the same]. Tell friends to join first, or skip back afterwards.
- With three or more, one person opening another video leaves the others on hold, so their own actions are not shared either.
- If everyone closes the video without leaving, the room keeps counting; a friend who joins then starts at that point.
- With v1.30.0 a video clip of 30 s or more in a slideshow counts as a video.
- Other cuts of a film stay offset (no manual offset). An official client opening a next episode moves everyone, by Syncplay's own
  rules.

Only two real devices can judge: whether 0.5 s feels in step while talking; how the short waits sound; real seek and load times of
large VR files and network shares; headset off and on; Plex / Jellyfin durations (transcode against file); the public server over
the internet (certificate, limits, `isolateRooms`); Tailscale and home routers.
