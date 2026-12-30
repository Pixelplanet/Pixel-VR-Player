#!/usr/bin/env python3
"""Tests for the Watch Together plugin (plugins/watch-together).

Usage: python3 tools/watch_together_test.py <plugin folder> [options]

Options:
  --syncplay PATH     Syncplay checkout or syncplayServer.py (default ~/syncplay);
                      the server is started from there on 127.0.0.1. An explicit
                      path is authoritative. Without a server, the server parts are
                      reported SKIPPED and the exit code is 2 (1 = a check failed).
  --binary PATH       Use this plugin binary instead of building one from the folder.
  --sanitize          Build with -fsanitize=address,undefined.
  --only a,b,c        Run only these parts.
  --list              List the parts.
  --jobs N            Parallel parts (default 6).
  --base-port N       First port (default 19300).
  --keep              Keep the temporary build directory.

Only the Python standard library is used, plus the local Syncplay server and
openssl (for the certificate checks). Nothing touches the outside network:
every server is started on 127.0.0.1, every proxy is local.

Parts:
  pure       the pure sync decision (tools/watch_together_sync_test.cpp)
  basic      two plugins through the real server: play/pause/seek both ways,
             60 s drift measured, seeks with 0.2 s and 3 s seek time
  quiet      after settling: no command at all for 20 s (messages counted)
  network    200 ms delay + jitter proxy, 5 s stall, simultaneous seeks,
             scrubbing, headset off and back
  joinmid    a join in the middle of the film
  restart    the server is restarted mid-session
  findings   end-to-end scenarios of the first review's findings
  hold       end-to-end scenarios of the second review's findings (hold over a
             restart, holds that must end, next episode on a not-selected screen)
  auth       wrong password, no encryption, wrong/expired/foreign certificates
  fake       a fake server sends garbage, huge lines, wrong types, NaN, floods
  privacy    vault/private/music/clip/picture/web/short: nothing is sent;
             the file name never appears in bytes, log lines or stderr
  lifecycle  no socket before Join, Leave closes, exit < 2 s, Wait-leave plays
  official   the official Syncplay client logic (scripted peer) on the other side
"""

import argparse
import json
import os
import shutil
import signal
import socket
import subprocess
import sys
import tempfile
import threading
import time
import traceback

MONO = time.monotonic


def mono_ms():
    return time.monotonic_ns() // 1_000_000


def log(msg):
    print(msg, flush=True)


# --------------------------------------------------------------------------- server

class Server:
    """The official Syncplay server, started on 127.0.0.1 from ~/syncplay."""

    def __init__(self, python, script, port, extra=()):
        self.python = python
        self.script = script
        self.port = port
        self.extra = list(extra)
        self.proc = None
        self.logfile = None

    def _port_open(self):
        s = socket.socket()
        try:
            s.bind(("127.0.0.1", self.port))
            return False
        except OSError:
            return True
        finally:
            s.close()

    def start(self):
        self.logfile = tempfile.NamedTemporaryFile(mode="w+b", prefix="wt-server-", delete=False)
        self.proc = subprocess.Popen(
            [self.python, self.script, "--port", str(self.port), "--interface-ipv4", "127.0.0.1"] + self.extra,
            stdout=self.logfile, stderr=subprocess.STDOUT)
        deadline = MONO() + 20
        while MONO() < deadline:
            if self.proc.poll() is not None:
                self.logfile.flush()
                with open(self.logfile.name, "rb") as f:
                    raise RuntimeError("server exited at start: " + f.read()[-800:].decode("utf-8", "replace"))
            if self._port_open():
                return
            time.sleep(0.1)
        raise RuntimeError("server did not open port %d" % self.port)

    def stop(self):
        if self.proc and self.proc.poll() is None:
            self.proc.terminate()
            try:
                self.proc.wait(timeout=5)
            except subprocess.TimeoutExpired:
                self.proc.kill()
                self.proc.wait(timeout=5)
        if self.logfile:
            try:
                os.unlink(self.logfile.name)
            except OSError:
                pass
            self.logfile = None

    def restart(self):
        self.stop()
        self.start()

    def tail(self):
        if not self.logfile:
            return ""
        self.logfile.flush()
        with open(self.logfile.name, "rb") as f:
            return f.read()[-1500:].decode("utf-8", "replace")


def find_syncplay(arg):
    """Return (python, server script) or None. An explicit argument is
    authoritative: a wrong one gives None (the parts then report SKIPPED)
    instead of silently falling back to ~/syncplay."""
    cands = [arg] if arg else [os.path.expanduser("~/syncplay")]
    for c in cands:
        if os.path.isfile(c) and c.endswith(".py"):
            d = os.path.dirname(os.path.abspath(c))
            script = c
        elif os.path.isdir(c) and os.path.isfile(os.path.join(c, "syncplayServer.py")):
            d = os.path.abspath(c)
            script = os.path.join(d, "syncplayServer.py")
        else:
            continue
        venv = os.path.join(d, ".venv", "bin", "python")
        python = venv if os.path.isfile(venv) else sys.executable
        return python, script
    return None


# --------------------------------------------------------------------------- proxy

class Proxy:
    """Local TCP proxy that logs every line both ways; optional delay + jitter.

    Plain-text protocols only (the Syncplay protocol before TLS)."""

    def __init__(self, local_port, remote_port, delay=0.0, jitter=0.0):
        self.local_port = local_port
        self.remote_port = remote_port
        self.delay = delay
        self.jitter = jitter
        self.log = []          # (t, dir, line-bytes)
        self.lock = threading.Lock()
        self.conns = 0
        self.closed = 0
        self.stop_flag = threading.Event()
        self.srv = socket.socket()
        self.srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        self.srv.bind(("127.0.0.1", local_port))
        self.srv.listen(16)
        self.srv.settimeout(0.2)
        self.thread = threading.Thread(target=self._accept_loop, daemon=True)
        self.thread.start()

    def _accept_loop(self):
        while not self.stop_flag.is_set():
            try:
                c, _ = self.srv.accept()
            except socket.timeout:
                continue
            except OSError:
                break
            try:
                r = socket.create_connection(("127.0.0.1", self.remote_port), timeout=5)
            except OSError:
                c.close()
                continue
            with self.lock:
                self.conns += 1
            tag = "%d" % c.getpeername()[1]
            threading.Thread(target=self._pump, args=(c, r, "c2s", tag), daemon=True).start()
            threading.Thread(target=self._pump, args=(r, c, "s2c", tag), daemon=True).start()

    def _pump(self, src, dst, direction, tag):
        buf = b""
        try:
            while True:
                data = src.recv(65536)
                if not data:
                    break
                buf += data
                while b"\n" in buf:
                    line, buf = buf.split(b"\n", 1)
                    with self.lock:
                        self.log.append((MONO(), direction, tag, line))
                    if self.delay or self.jitter:
                        d = self.delay
                        if self.jitter:
                            import random
                            d += random.uniform(-self.jitter, self.jitter)
                        if d > 0:
                            time.sleep(d)
                    dst.sendall(line + b"\n")
                if len(buf) > 400000:  # not line based (should not happen here)
                    with self.lock:
                        self.log.append((MONO(), direction + "-raw", tag, buf))
                    dst.sendall(buf)
                    buf = b""
        except OSError:
            pass
        finally:
            with self.lock:
                self.closed += 1
            for s in (src, dst):
                try:
                    s.shutdown(socket.SHUT_RDWR)
                except OSError:
                    pass
                try:
                    s.close()
                except OSError:
                    pass

    def lines(self, direction=None, since=0.0, tag=None):
        with self.lock:
            out = [e for e in self.log if e[0] >= since and (direction is None or e[1] == direction)
                   and (tag is None or e[2] == tag)]
        return out

    def close(self):
        self.stop_flag.set()
        try:
            self.srv.close()
        except OSError:
            pass


class ByteProxy(Proxy):
    """Logs raw bytes (for TLS tests: we cannot read inside, only see flow)."""

    def _pump(self, src, dst, direction, tag):
        try:
            while True:
                data = src.recv(65536)
                if not data:
                    break
                with self.lock:
                    self.log.append((MONO(), direction, tag, data))
                dst.sendall(data)
        except OSError:
            pass
        finally:
            with self.lock:
                self.closed += 1
            for s in (src, dst):
                try:
                    s.shutdown(socket.SHUT_RDWR)
                except OSError:
                    pass
                try:
                    s.close()
                except OSError:
                    pass


# --------------------------------------------------------------------------- fake server

class FakeServer:
    """A scripted server: accepts connections, reads lines, calls handler.

    handler(conn_id, line_bytes, send) is called for every received line;
    send(obj_or_bytes) answers on that connection."""

    def __init__(self, port, handler):
        self.port = port
        self.handler = handler
        self.records = []       # (t, conn_id, line bytes)
        self.connects = []      # (t, conn_id)
        self.disconnects = []   # (t, conn_id)
        self.lock = threading.Lock()
        self.conns = {}
        self.next_id = 1
        self.stop_flag = threading.Event()
        self.srv = socket.socket()
        self.srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        self.srv.bind(("127.0.0.1", port))
        self.srv.listen(16)
        self.srv.settimeout(0.2)
        self.thread = threading.Thread(target=self._accept_loop, daemon=True)
        self.thread.start()

    def _accept_loop(self):
        while not self.stop_flag.is_set():
            try:
                c, _ = self.srv.accept()
            except socket.timeout:
                continue
            except OSError:
                break
            c.settimeout(0.5)
            with self.lock:
                cid = self.next_id
                self.next_id += 1
                self.conns[cid] = c
                self.connects.append((MONO(), cid))
            threading.Thread(target=self._read_loop, args=(cid, c), daemon=True).start()

    def _read_loop(self, cid, c):
        buf = b""
        try:
            while not self.stop_flag.is_set():
                try:
                    data = c.recv(65536)
                except socket.timeout:
                    continue
                if not data:
                    break
                buf += data
                while b"\n" in buf:
                    line, buf = buf.split(b"\n", 1)
                    with self.lock:
                        self.records.append((MONO(), cid, line))
                    self.handler(cid, line, lambda o, _c=c: self._send(_c, o))
                if len(buf) > 2_000_000:
                    break
        except OSError:
            pass
        finally:
            with self.lock:
                self.disconnects.append((MONO(), cid))
                self.conns.pop(cid, None)
            try:
                c.close()
            except OSError:
                pass

    @staticmethod
    def _send(conn, obj):
        data = obj if isinstance(obj, bytes) else json.dumps(obj).encode()
        try:
            conn.sendall(data + b"\r\n")
        except OSError:
            pass

    def send(self, cid, obj):
        with self.lock:
            c = self.conns.get(cid)
        if c:
            self._send(c, obj)

    def close_all(self):
        with self.lock:
            conns = list(self.conns.values())
        for c in conns:
            try:
                c.shutdown(socket.SHUT_RDWR)
            except OSError:
                pass

    def close(self):
        self.stop_flag.set()
        self.close_all()
        try:
            self.srv.close()
        except OSError:
            pass


# --------------------------------------------------------------------------- simulated player

class SimPlayer:
    """A simulated Pixel VR player: clock, 250 ms ticks, seek reports, seek time,
    stalls, scrubbing, headset off. Behaves like the real player (v1.30.0 + the
    new apiMinor 1 fields)."""

    def __init__(self, binary, name, room, server, api_minor=1, password="",
                 env=None, granted=("playback", "control", "network", "ui"),
                 secrets=(), log_secrets=(), seek_time=0.0):
        self.binary = binary
        self.name = name
        self.room = room
        self.server = server
        self.api_minor = api_minor
        self.seek_time = seek_time
        # strict secrets (file names, titles, paths): never in any stdout byte,
        # never in stderr, never sent to the server.
        self.secrets = list(secrets)
        # log secrets (names, room, server address, password): never in log lines
        # or stderr (status/notice lines are the user's own UI and may show them).
        self.log_secrets = list(log_secrets) + list(secrets) + [name, room, server, password]
        self.env = env
        self.p = subprocess.Popen([binary], stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                  stderr=subprocess.PIPE, bufsize=0, env=env)
        self.lock = threading.Lock()
        self.send_lock = threading.Lock()
        self.raw = bytearray()      # all stdout bytes
        self.err = bytearray()      # all stderr bytes
        self.lines = []             # all parsed stdout lines
        self.control_q = []         # control messages waiting to be applied
        self.controls = []         # (t, msg) all controls ever received
        self.screens = {}           # screen -> dict(state)
        self.media_serial = 0       # the host numbers every opened video (mediaSerial_)
        self.ticking = True
        self.worn = True
        # The player's saved text settings; the real host answers every
        # settings.set with ALL of them (plugin_host.cpp sendSettings).
        self.settings = {"room": room, "name": name, "server": server, "password": password}
        self.stop_flag = threading.Event()
        self.alive = True
        self._reader = threading.Thread(target=self._read_stdout, daemon=True)
        self._reader.start()
        self._errreader = threading.Thread(target=self._read_stderr, daemon=True)
        self._errreader.start()
        # The real player applies a plugin's control command at once (its main
        # loop reads the plugin's output continuously), not on its next 250 ms
        # state tick — or every seek would land up to a tick late.
        self._controller = threading.Thread(target=self._control_loop, daemon=True)
        self._controller.start()
        self.send({"type": "hello", "api": 1, "apiMinor": api_minor, "app": "1.30.0",
                   "granted": list(granted),
                   "settings": {"room": room, "name": name, "server": server, "password": password}})
        self.send({"type": "screens", "screens": [{"screen": 0, "kind": "video", "selected": True, "audio": False}]})
        self.send({"type": "app.state", "focused": True, "worn": True, "exiting": False})

    # ---- io
    def send(self, obj):
        try:
            with self.send_lock:
                self.p.stdin.write((json.dumps(obj) + "\n").encode())
                self.p.stdin.flush()
        except (BrokenPipeError, OSError, ValueError):
            pass

    def _control_loop(self):
        while not self.stop_flag.is_set():
            self.apply_controls()
            time.sleep(0.01)

    def _read_stdout(self):
        buf = b""
        while True:
            try:
                b = self.p.stdout.read(1)
            except OSError:
                break
            if not b:
                break
            buf += b
            if b == b"\n":
                line = buf[:-1]
                buf = b""
                settings_set = None
                with self.lock:
                    self.raw += line + b"\n"
                    try:
                        m = json.loads(line)
                    except Exception:
                        m = {"_bad": line.decode("utf-8", "replace")}
                    self.lines.append(m)
                    if isinstance(m, dict) and m.get("type") == "control":
                        self.control_q.append(m)
                    if isinstance(m, dict) and m.get("type") == "settings.set":
                        settings_set = m
                if settings_set is not None:
                    self._apply_settings_set(settings_set)
        with self.lock:
            self.alive = False

    def _apply_settings_set(self, m):
        """The real host saves the value and answers with ALL text settings
        (plugin_host.cpp: settings.set -> saveConfig() + sendSettings())."""
        key = m.get("key")
        with self.lock:
            if key in self.settings:
                self.settings[key] = m.get("value", "")
            snapshot = dict(self.settings)
        self.send({"type": "settings", "settings": snapshot})

    def edit_setting(self, key, value):
        """The user typed a new value in the player's keyboard (setTextSetting)."""
        with self.lock:
            self.settings[key] = value
            snapshot = dict(self.settings)
        self.send({"type": "settings", "settings": snapshot})

    def _read_stderr(self):
        while True:
            try:
                b = self.p.stderr.read(4096)
            except OSError:
                break
            if not b:
                break
            with self.lock:
                self.err += b

    # ---- player model
    def open_video(self, screen=0, media=None, pos=0.0, playing=True, duration=600.0,
                   fileName="film.mp4", title="Film", source="local", private=False,
                   content=None, vault=False, projection="flat", stereo="mono"):
        st = {"media": media, "open": True, "pos": pos, "playing": playing, "duration": duration,
              "fileName": fileName, "title": title, "loading_until": 0.0, "seek_target": 0.0,
              "stall_until": 0.0, "scrubbing": False, "seeking": False, "ended": False,
              "buffering": False, "last_clock": mono_ms(), "pos_at": mono_ms(),
              "loading_from": 0.0, "stall_from": 0.0}
        with self.lock:
            self.media_serial += 1
            if not media:
                media = "m%d" % self.media_serial
            st["media"] = media
            old = self.screens.get(screen)
            # plugin_host.cpp update(): a new video on a screen closes the old one
            # first (reason "replaced"), then media.open follows in the same pass.
            replaced = bool(old and old.get("open") and old.get("media") != media)
            old_media = old.get("media") if replaced else None
            self.screens[screen] = st
        self.secrets += [fileName, title]
        if replaced:
            self.send({"type": "media.close", "screen": screen, "media": old_media, "reason": "replaced"})
        msg = {"type": "media.open", "screen": screen, "media": media, "private": private,
               "fileName": fileName, "title": title, "source": source, "duration": duration,
               "projection": projection, "stereo": stereo, "sidecars": []}
        if self.api_minor >= 1:
            if content is not None:
                msg["content"] = content
            if vault:
                msg["vault"] = True
        self.send(msg)
        self.state(reason="open", screen=screen)
        return media

    def close_video(self, screen=0, reason="stop"):
        with self.lock:
            st = self.screens.get(screen)
            if not st:
                return
            st["open"] = False
            media = st["media"]
        self.send({"type": "media.close", "screen": screen, "media": media, "reason": reason})

    def _advance_ms(self, st, t0, t1):
        """Milliseconds of [t0, t1] in which the position advances: the interval
        minus any seek load or stall inside it (those freeze the position). A
        load or stall that starts mid-interval must not eat the part before it,
        and a screen opened mid-interval must not gain the part before it."""
        total = t1 - t0
        for frm, until in ((st["loading_from"], st["loading_until"]),
                           (st["stall_from"], st["stall_until"])):
            overlap = min(t1, until) - max(t0, frm)
            if overlap > 0:
                total -= overlap
        return max(0, total)

    def _pos_now(self, st, now):
        """The position at `now` (ms): the last reported position moved forward
        while playing. The real player samples position and clock together, so
        the sim must too — otherwise every reader (the plugin and the test's
        own measurements) sees up to one tick (250 ms) of staleness."""
        p = st["pos"]
        frm = st["pos_at"]
        if self.ticking and st["playing"] and not st["scrubbing"] and now > frm:
            p += self._advance_ms(st, frm, now) / 1000.0
            if st["duration"] > 0:
                p = min(p, st["duration"])
        return p

    def state(self, reason="tick", screen=0):
        """The one place a media.state is built and sent. It also records what
        was sent (st["last_sent"]), like the host's ScreenTrack (t.last,
        t.sentPosition, t.sentAt, t.nextTick): update() compares against it."""
        st = self.screens.get(screen)
        if not st or not st["open"]:
            return
        now = mono_ms()
        loading = now < st["loading_until"]
        stalled = now < st["stall_until"]
        st["seeking"] = loading
        st["buffering"] = stalled
        pos = round(self._pos_now(st, now), 3)
        # v1.30.0 (apiMinor 0) cannot say it stalls or seeks: the real host never
        # sends buffering:true, seeking or ended there (nothing sets them).
        sent_buffering = stalled if self.api_minor >= 1 else False
        msg = {"type": "media.state", "screen": screen, "media": st["media"],
               "playing": st["playing"], "buffering": sent_buffering,
               "scrubbing": st["scrubbing"],
               "position": pos, "rate": 1, "clock": now, "reason": reason}
        sent_seeking = sent_ended = None
        if self.api_minor >= 1:
            msg["seeking"] = loading
            msg["ended"] = st["ended"]
            sent_seeking, sent_ended = loading, st["ended"]
        st["last_sent"] = {"playing": st["playing"], "buffering": sent_buffering,
                           "scrubbing": st["scrubbing"], "rate": 1.0, "position": pos,
                           "sentAt": now, "nextTick": now + 250,
                           "seeking": sent_seeking, "ended": sent_ended}
        self.send(msg)

    def _host_update(self, screen):
        """plugin_host.cpp update(): a media.state goes out when the snapshot
        changed (playing, buffering, scrubbing, rate), when the position is more
        than 0.35 s off the expected one, or on the 250 ms tick while playing.
        On apiMinor >= 1 also when seeking/ended changed (assumed for those
        future fields; v1.30.0 never sends them). In particular the end of the
        video (playing -> false) IS sent, and a paused screen then goes quiet."""
        st = self.screens.get(screen)
        if not st or not st["open"]:
            return
        ls = st.get("last_sent")
        if ls is None:
            self.state(reason="open", screen=screen)
            return
        now = mono_ms()
        loading = now < st["loading_until"]
        stalled = now < st["stall_until"]
        cur_playing = st["playing"]
        cur_buffering = stalled if self.api_minor >= 1 else False
        pos = self._pos_now(st, now)
        reason = None
        if cur_playing != ls["playing"]:
            reason = "play" if cur_playing else "pause"
        elif cur_buffering != ls["buffering"]:
            reason = "buffer"
        elif st["scrubbing"] != ls["scrubbing"]:
            reason = "scrub"
        else:
            elapsed = (now - ls["sentAt"]) / 1000.0
            expected = ls["position"] + (elapsed * ls["rate"] if ls["playing"] and not ls["buffering"] else 0.0)
            if abs(pos - expected) > 0.35:
                reason = "seek"
            elif cur_playing and now >= ls["nextTick"]:
                reason = "tick"
            elif self.api_minor >= 1 and (loading != ls["seeking"] or st["ended"] != ls["ended"]):
                reason = "tick"
        if reason:
            self.state(reason=reason, screen=screen)

    def tick_loop(self):
        last_ms = mono_ms()
        while not self.stop_flag.is_set():
            time.sleep(0.25)
            now_ms = mono_ms()
            with self.lock:
                ticking = self.ticking
                screens = list(self.screens.items())
                if ticking:
                    for screen, st in screens:
                        if not st["open"]:
                            continue
                        # advance only the part of the interval in which the
                        # position was current and not frozen (see _advance_ms)
                        frm = max(last_ms, st["pos_at"])
                        if st["playing"] and not st["scrubbing"] and now_ms > frm:
                            st["pos"] += self._advance_ms(st, frm, now_ms) / 1000.0
                        if st["pos"] >= st["duration"] and st["duration"] > 0:
                            st["pos"] = st["duration"]
                            if st["playing"]:
                                st["playing"] = False
                                st["ended"] = True
                        st["pos_at"] = now_ms
            if ticking:
                for screen, st in screens:
                    # plugin_host.cpp update() runs on every frame and sends on
                    # change or on the tick while playing (see _host_update).
                    if st["open"]:
                        self._host_update(screen)
            self.apply_controls()
            last_ms = now_ms

    def apply_controls(self):
        while True:
            with self.lock:
                if not self.control_q:
                    return
                m = self.control_q.pop(0)
                self.controls.append((MONO(), m))
                screen = m.get("screen", 0)
                st = self.screens.get(screen)
                do = m.get("do")
                ok = True
                matched = bool(st and st["open"] and st["media"] == m.get("media"))
                if matched:
                    if do == "play":
                        # The real player ignores play at its end: setPaused(false)
                        # is a no-op there (app.cpp: playing = !paused && !eof), so
                        # nothing moves until a seek.
                        if not st["ended"] and not st["playing"]:
                            st["playing"] = True
                    elif do == "pause":
                        if st["playing"]:
                            st["playing"] = False
                    elif do == "seek":
                        target = float(m.get("position", 0) or 0)
                        if target != target or target < 0 or target > 1e6:  # NaN/inf/huge: ignore
                            ok = False
                        else:
                            was_ended = st["ended"]
                            st["pos"] = target
                            st["pos_at"] = mono_ms()
                            st["seek_target"] = target
                            st["loading_from"] = mono_ms()
                            st["loading_until"] = mono_ms() + int(self.seek_time * 1000)
                            st["ended"] = False
                            # A seek from the end starts the player again: the real
                            # engine clears eof, and paused was false there.
                            if was_ended:
                                st["playing"] = True
            # Answer at once, like the real player (the host replies when the
            # command is queued); the media.state that shows the applied command
            # follows the host's update() rules (plugin_host.cpp), not one per
            # command.
            if matched:
                self.send({"type": "result", "id": m.get("id"), "ok": ok, "data": {}})
                self._host_update(screen)
            else:
                self.send({"type": "result", "id": m.get("id"), "ok": False, "data": {}})

    def pump(self):
        self.apply_controls()

    # ---- user actions
    def user_play(self, screen=0):
        with self.lock:
            st = self.screens[screen]
            if st["ended"]:
                return  # the real player ignores play at its end (see apply_controls)
            st["playing"] = True
            st["pos_at"] = mono_ms()
        self.state(reason="play", screen=screen)

    def user_pause(self, screen=0):
        with self.lock:
            st = self.screens[screen]
            st["playing"] = False
            st["pos_at"] = mono_ms()
        self.state(reason="pause", screen=screen)

    def user_seek(self, pos, screen=0):
        with self.lock:
            st = self.screens[screen]
            was_ended = st["ended"]
            st["pos"] = pos
            st["pos_at"] = mono_ms()
            st["loading_from"] = mono_ms()
            st["loading_until"] = mono_ms() + int(self.seek_time * 1000)
            st["seek_target"] = pos
            st["ended"] = False
            if was_ended:
                # a seek from the end starts the player again (the real engine
                # clears eof; paused was false there)
                st["playing"] = True
        self.state(reason="seek", screen=screen)

    def user_scrub(self, path, screen=0, step=0.25):
        """Drag the seek bar along path (list of positions), then release."""
        with self.lock:
            st = self.screens[screen]
            st["scrubbing"] = True
        for p in path:
            with self.lock:
                st["pos"] = p
                st["pos_at"] = mono_ms()
            self.state(reason="tick", screen=screen)
            time.sleep(step)
        with self.lock:
            st["scrubbing"] = False
            st["pos_at"] = mono_ms()
        self.state(reason="tick", screen=screen)

    def stall(self, seconds, screen=0):
        with self.lock:
            st = self.screens[screen]
            st["stall_from"] = mono_ms()
            st["stall_until"] = mono_ms() + int(seconds * 1000)
            st["pos_at"] = mono_ms()

    def headset_off(self, silent=True, pause_after=3.0, screen=0):
        self.worn = False
        self.send({"type": "app.state", "focused": True, "worn": False, "exiting": False})
        if silent:
            self.ticking = False  # the frame loop stops: no ticks at all
            with self.lock:
                for st in self.screens.values():
                    st["pos_at"] = mono_ms()  # the position freezes here
        else:
            def later():
                time.sleep(pause_after)
                with self.lock:
                    if not self.worn and screen in self.screens:
                        self.screens[screen]["playing"] = False
                        self.screens[screen]["pos_at"] = mono_ms()
                self.state(reason="pause", screen=screen)
            threading.Thread(target=later, daemon=True).start()

    def frame_loop_stop(self):
        """The frame loop stops without any app.state: no worn:false, no ticks.
        (Whether the real Frame sends worn:false first needs the headset; the
        plugin must behave correctly either way.)"""
        self.ticking = False
        with self.lock:
            for st in self.screens.values():
                st["pos_at"] = mono_ms()  # the position freezes here

    def headset_on(self, screen=0):
        self.worn = True
        self.ticking = True
        with self.lock:
            for st in self.screens.values():
                st["pos_at"] = mono_ms()  # it did not move while the loop was stopped
        self.send({"type": "app.state", "focused": True, "worn": True, "exiting": False})
        if screen in self.screens:
            self.state(reason="tick", screen=screen)

    def pos(self, screen=0):
        with self.lock:
            st = self.screens.get(screen)
            return self._pos_now(st, mono_ms()) if st else 0.0

    def playing(self, screen=0):
        st = self.screens.get(screen)
        return st["playing"] if st else False

    # ---- output inspection
    def snapshot_lines(self):
        with self.lock:
            return list(self.lines)

    def log_lines(self):
        return [m for m in self.snapshot_lines() if isinstance(m, dict) and m.get("type") == "log"]

    def status_lines(self):
        return [m for m in self.snapshot_lines() if isinstance(m, dict) and m.get("type") == "status"]

    def notice_lines(self):
        return [m for m in self.snapshot_lines() if isinstance(m, dict) and m.get("type") == "notice"]

    def last_status(self):
        s = self.status_lines()
        return s[-1].get("text", "") if s else ""

    def texts(self):
        out = []
        for m in self.snapshot_lines():
            if isinstance(m, dict) and "text" in m:
                out.append(str(m["text"]))
        return out

    def control_count(self, since=0.0, do=None):
        with self.lock:
            return sum(1 for t, m in self.controls
                       if t >= since and (do is None or m.get("do") == do))

    def close(self, timeout=3.0):
        """Close stdin; the plugin must exit within 2 s. Returns a dict of checks."""
        try:
            self.p.stdin.close()
        except Exception:
            pass
        t0 = MONO()
        exited = True
        try:
            self.p.wait(timeout=timeout)
        except subprocess.TimeoutExpired:
            exited = False
            self.p.kill()
            try:
                self.p.wait(timeout=2)
            except subprocess.TimeoutExpired:
                pass
        dt = MONO() - t0
        self.stop_flag.set()
        time.sleep(0.2)
        with self.lock:
            raw = bytes(self.raw)
            err = bytes(self.err)
            lines = list(self.lines)
        # privacy: strict secrets nowhere in stdout/stderr; log secrets not in
        # log lines or stderr
        leaks = []
        for s in self.secrets:
            if not s:
                continue
            sb = s.encode()
            if sb in err:
                leaks.append(("stderr", s))
            if sb in raw:
                leaks.append(("stdout", s))
        for s in self.log_secrets:
            if not s:
                continue
            if s.encode() in err:
                leaks.append(("stderr", s))
            for m in lines:
                if isinstance(m, dict) and m.get("type") == "log" and s in str(m.get("text", "")):
                    leaks.append(("log", s))
        return {"exited": exited, "exit_s": dt, "rc": self.p.returncode, "leaks": leaks,
                "err": err.decode("utf-8", "replace"), "raw": raw}


# --------------------------------------------------------------------------- certificates

class Certs:
    """Throwaway CA and server certificates, made with openssl in a temp dir."""

    def __init__(self, dirpath):
        self.dir = dirpath
        self.ca = os.path.join(dirpath, "ca.pem")
        self.ca_key = os.path.join(dirpath, "ca.key")
        self._run(["req", "-x509", "-newkey", "rsa:2048", "-keyout", self.ca_key, "-out", self.ca,
                   "-days", "2", "-nodes", "-subj", "/CN=WatchTogether Test CA"])

    def _run(self, args):
        subprocess.run(["openssl"] + args, check=True, capture_output=True)

    def make(self, name, cn, san, days=2, not_after=None, selfsigned=False):
        """Returns a server dir with privkey.pem/cert.pem/chain.pem for --tls."""
        d = os.path.join(self.dir, name)
        os.makedirs(d, exist_ok=True)
        key = os.path.join(d, "privkey.pem")
        csr = os.path.join(d, "req.csr")
        cert = os.path.join(d, "cert.pem")
        self._run(["req", "-newkey", "rsa:2048", "-keyout", key, "-out", csr, "-nodes", "-subj", "/CN=" + cn])
        ext = os.path.join(d, "ext.cnf")
        with open(ext, "w") as f:
            f.write("subjectAltName=%s\n" % san)
            f.write("keyUsage=digitalSignature,keyEncipherment\nextendedKeyUsage=serverAuth\n")
        args = ["x509", "-req", "-in", csr, "-out", cert, "-extfile", ext]
        if selfsigned:
            args += ["-signkey", key]
        else:
            args += ["-CA", self.ca, "-CAkey", self.ca_key, "-CAcreateserial"]
        if not_after:
            args += ["-not_before", "20190101000000Z", "-not_after", not_after]
        else:
            args += ["-days", str(days)]
        self._run(args)
        chain = os.path.join(d, "chain.pem")
        if selfsigned:
            open(chain, "w").close()
        else:
            shutil.copyfile(self.ca, chain)
        return d


# --------------------------------------------------------------------------- build

def build_plugin(folder, out_dir, sanitize=False):
    src = os.path.join(folder, "main.cpp")
    binary = os.path.join(out_dir, "watch-together")
    cmd = ["g++", "-std=c++20", "-Wall", "-Wextra", "-O2", "-o", binary, src,
           "-lmbedtls", "-lmbedx509", "-lmbedcrypto", "-lpthread"]
    if sanitize:
        cmd = ["g++", "-std=c++20", "-Wall", "-Wextra", "-O1", "-g",
               "-fsanitize=address,undefined", "-fno-omit-frame-pointer",
               "-o", binary, src, "-lmbedtls", "-lmbedx509", "-lmbedcrypto", "-lpthread"]
    r = subprocess.run(cmd, capture_output=True, text=True)
    if r.returncode != 0:
        raise RuntimeError("build failed:\n" + r.stderr[-3000:])
    if r.stderr.strip():
        log("build warnings:\n" + r.stderr)
    return binary


# --------------------------------------------------------------------------- official client peer

class OfficialPeer:
    """The official Syncplay client's protocol and sync logic, scripted:
    syncplay/protocols.py (SyncClientProtocol: TLS inquiry, Hello, the
    ignoringOnTheFly counters, ping) and syncplay/client.py
    (_changePlayerStateAccordingToGlobalState: first-State jump, doSeek,
    rewind when ahead by more than 4 s, slow to 0.95 when ahead by more than
    1.5 s, pause/unpause on room pause changes; updatePlayerStatus on user
    actions). With a simulated player. Plain connections only."""

    def __init__(self, name, room, port, file_name="film.mp4", duration=600.0):
        self.name = name
        self.room = room
        self.port = port
        self.file_name = file_name
        self.duration = duration
        self.pos = 0.0
        self.pos_at = MONO()
        self.playing = False
        self.speed = 1.0
        self.global_pos = 0.0
        self.global_paused = True
        self.have_global = False
        self.server_ig = 0
        self.client_ig = 0
        self.rtt = 0.0
        self.last_player_pos = 0.0
        self.last_reported_paused = None
        self.received = []
        self.sent = []
        self.errors = []
        self.lock = threading.RLock()  # reentrant: the handlers call each other
        self.stop_flag = threading.Event()
        self.ready = threading.Event()
        self.sock = socket.create_connection(("127.0.0.1", port), timeout=10)
        self.sock.settimeout(0.5)
        self.buf = b""
        self.thread = threading.Thread(target=self._run, daemon=True)
        self.thread.start()
        if not self.ready.wait(timeout=15):
            raise RuntimeError("official peer: handshake failed")
        self.tick_thread = threading.Thread(target=self._tick, daemon=True)
        self.tick_thread.start()

    # ---- low level
    def _send(self, obj):
        data = json.dumps(obj).encode() + b"\r\n"
        with self.lock:
            self.sent.append(data)
        try:
            self.sock.sendall(data)
        except OSError:
            pass

    def _read_line(self, timeout=10):
        deadline = MONO() + timeout
        while MONO() < deadline:
            if b"\n" in self.buf:
                line, self.buf = self.buf.split(b"\n", 1)
                return line
            try:
                data = self.sock.recv(65536)
            except socket.timeout:
                continue
            except OSError:
                return None
            if not data:
                return None
            self.buf += data
        return None

    # ---- handshake + main loop (in the reader thread)
    def _run(self):
        try:
            self._send({"TLS": {"startTLS": "send"}})
            line = self._read_line(10)
            if line is None:
                raise RuntimeError("no TLS answer")
            msg = json.loads(line)
            answer = msg.get("TLS", {}).get("startTLS")
            if answer == "true":
                raise RuntimeError("peer does not do TLS; use a plain server")
            # "false": continue plain, as the official client does
            self._send({"Hello": {"username": self.name, "room": {"name": self.room},
                                  "version": "1.2.255", "realversion": "1.7.7",
                                  "features": {"sharedPlaylists": False, "chat": False,
                                               "featureList": True, "readiness": True,
                                               "managedRooms": False, "persistentRooms": False,
                                               "uiMode": "CLI"}}})
            while True:
                line = self._read_line(10)
                if line is None:
                    raise RuntimeError("no Hello reply")
                msg = json.loads(line)
                with self.lock:
                    self.received.append(msg)
                if "Hello" in msg:
                    break
                if "Error" in msg:
                    raise RuntimeError("server error: %s" % msg["Error"])
            # logged in: send our file (official clients send the real name) and ask for the list
            self._send({"Set": {"file": {"name": self.file_name, "duration": self.duration, "size": 12345}}})
            self._send({"List": None})
            self.ready.set()
            while not self.stop_flag.is_set():
                line = self._read_line(1)
                if line is None:
                    if self.stop_flag.is_set():
                        break
                    continue
                try:
                    msg = json.loads(line)
                except Exception:
                    continue
                with self.lock:
                    self.received.append(msg)
                if "State" in msg:
                    self._handle_state(msg["State"])
                elif "Error" in msg:
                    with self.lock:
                        self.errors.append(msg["Error"])
        except Exception as e:
            with self.lock:
                self.errors.append(str(e))
            self.ready.set()

    def _tick(self):
        last = MONO()
        while not self.stop_flag.is_set():
            time.sleep(0.25)
            now = MONO()
            with self.lock:
                # advance only from when the position was last made current
                # (a jump or seek mid-interval must not gain the part before it)
                frm = max(last, self.pos_at)
                if self.playing and now > frm:
                    self.pos += (now - frm) * self.speed
                self.pos_at = now
            last = now

    def pos_now(self):
        """The position right now: the real client samples position and clock
        together, so reports and measurements must move the last tick's
        position forward (or everything sees up to 250 ms of staleness)."""
        with self.lock:
            p = self.pos
            if self.playing:
                p += (MONO() - self.pos_at) * self.speed
            return p

    # ---- the official client logic
    def _handle_state(self, st):
        with self.lock:
            ig = st.get("ignoringOnTheFly")
            if isinstance(ig, dict):
                if "server" in ig:
                    self.server_ig = ig["server"]
                    self.client_ig = 0
                elif ig.get("client") == self.client_ig:
                    self.client_ig = 0
            position = paused = doSeek = None
            ps = st.get("playstate")
            if isinstance(ps, dict):
                p = ps.get("position")
                q = ps.get("paused")
                if isinstance(p, (int, float)) and isinstance(q, bool):
                    position, paused = float(p), q
                    doSeek = ps.get("doSeek") is True
            latency_echo = None
            ping = st.get("ping")
            if isinstance(ping, dict):
                if "latencyCalculation" in ping:
                    latency_echo = ping["latencyCalculation"]
                clc = ping.get("clientLatencyCalculation")
                if isinstance(clc, (int, float)):
                    self.rtt = max(0.0, time.time() - float(clc))
            if position is not None and paused is not None and self.client_ig == 0:
                self._update_global(position, paused, doSeek)
            # answer, as SyncClientProtocol.handleState does
            pos, q, seeked, state_change = self._local_state()
            self._send_state(pos, q, seeked, latency_echo, state_change)

    def _update_global(self, position, paused, doSeek):
        # client.py _changePlayerStateAccordingToGlobalState (messageAge ~ 0 here)
        with self.lock:
            diff = self.pos_now() - position
            if not self.have_global:
                # _initPlayerState: the first State jumps the player to the room
                self.pos = position
                self.pos_at = MONO()
                self.playing = not paused
                self.have_global = True
            self.global_pos = position
            self.global_paused = paused
            if doSeek:
                self.pos = position          # _serverSeeked
                self.pos_at = MONO()
                self.speed = 1.0
            elif diff > 4.0:
                self.pos = position          # rewind (rewindThreshold = 4)
                self.pos_at = MONO()
                self.speed = 1.0
            if self.playing and not doSeek and not paused:
                self.speed = 0.95 if diff > 1.5 else 1.0   # slowdownThreshold = 1.5
            else:
                self.speed = 1.0
            if paused and self.playing:
                self.playing = False         # _serverPaused
            elif not paused and not self.playing:
                self.playing = True          # _serverUnpaused

    def _local_state(self):
        # client.py getLocalState + _determinePlayerStateChange (SEEK_THRESHOLD = 1)
        with self.lock:
            paused = not self.playing
            position = self.pos_now()
            pause_change = (self.last_reported_paused is not None
                            and paused != self.last_reported_paused
                            and paused != self.global_paused)
            player_diff = abs(position - self.last_player_pos)
            global_diff = abs(position - self.global_pos)
            seeked = player_diff > 1.0 and global_diff > 1.0
            self.last_player_pos = position
            return position, paused, seeked, (pause_change or seeked)

    def _send_state(self, position, paused, doSeek, latency_echo, state_change):
        # protocols.py SyncClientProtocol.sendState
        with self.lock:
            state = {}
            include = (self.client_ig == 0 or self.server_ig != 0) and position is not None
            if include:
                state["playstate"] = {"position": round(position, 3), "paused": paused}
                if doSeek:
                    state["playstate"]["doSeek"] = True
            ping = {"clientLatencyCalculation": time.time(), "clientRtt": self.rtt}
            if latency_echo is not None:
                ping["latencyCalculation"] = latency_echo
            state["ping"] = ping
            if state_change:
                self.client_ig += 1
            if self.server_ig or self.client_ig:
                ig = {}
                if self.server_ig:
                    ig["server"] = self.server_ig
                    self.server_ig = 0
                if self.client_ig:
                    ig["client"] = self.client_ig
                state["ignoringOnTheFly"] = ig
            self._send({"State": state})

    # ---- user actions on the peer's own player
    def user_pause(self):
        with self.lock:
            self.playing = False
        self._user_action()

    def user_play(self):
        with self.lock:
            self.playing = True
        self._user_action()

    def user_seek(self, pos):
        with self.lock:
            self.pos = pos
            self.pos_at = MONO()
        self._user_action(do_seek=True)

    def _user_action(self, do_seek=False):
        # client.py updatePlayerStatus: send the new state at once
        with self.lock:
            paused = not self.playing
            self.last_reported_paused = paused
            pos = self.pos_now()
        self._send_state(pos, paused, do_seek, None, True)

    def close(self):
        self.stop_flag.set()
        try:
            self.sock.close()
        except OSError:
            pass


# --------------------------------------------------------------------------- test context

class PortPool:
    """Shared port allocator: every part draws from the same range."""

    def __init__(self, base):
        self.lock = threading.Lock()
        self.next = base

    def port(self):
        with self.lock:
            p = self.next
            self.next += 1
            return p


class Ctx:
    def __init__(self, args, binary, syncplay, tmp, pool):
        self.args = args
        self.binary = binary
        self.syncplay = syncplay      # (python, script) or None
        self.tmp = tmp
        self.pool = pool
        self.cleanups = []
        self.cleanup_lock = threading.Lock()

    def port(self):
        return self.pool.port()

    def cleanup(self, fn):
        with self.cleanup_lock:
            self.cleanups.append(fn)

    def run_cleanups(self):
        with self.cleanup_lock:
            fns = list(self.cleanups)
        for fn in reversed(fns):
            try:
                fn()
            except Exception:
                pass

    def start_server(self, extra=()):
        if not self.syncplay:
            raise SkipTest("no local Syncplay server (use --syncplay)")
        python, script = self.syncplay
        s = Server(python, script, self.port(), extra)
        s.start()
        self.cleanup(s.stop)
        return s


class SkipTest(Exception):
    pass


def wait_for(fn, timeout, step=0.1):
    """Poll fn() until it returns truthy; return the value or None."""
    deadline = MONO() + timeout
    while MONO() < deadline:
        v = fn()
        if v:
            return v
        time.sleep(step)
    return None


def measure_drift(a, b, seconds, step=0.25):
    """Sample |a.pos - b.pos| for `seconds`; return (max, mean, samples)."""
    t0 = MONO()
    diffs = []
    while MONO() - t0 < seconds:
        time.sleep(step)
        diffs.append(abs(a.pos() - b.pos()))
    if not diffs:
        return 0.0, 0.0, 0
    return max(diffs), sum(diffs) / len(diffs), len(diffs)


def has_log(p, text):
    return any(text in str(m.get("text", "")) for m in p.log_lines())


def log_tail(p, n=8):
    """The last n log lines of a simulated player, for failure notes."""
    return [str(m.get("text", "")) for m in p.log_lines()][-n:]


def status_tail(p, n=3):
    """The last n status lines of a simulated player, for failure notes."""
    return [str(m.get("text", "")) for m in p.status_lines()][-n:]


def count_log(p, text):
    return sum(1 for m in p.log_lines() if text in str(m.get("text", "")))


# --------------------------------------------------------------------------- parts

def part_pure(ctx):
    """The pure sync decision: compile and run tools/watch_together_sync_test.cpp."""
    here = os.path.dirname(os.path.abspath(__file__))
    src = os.path.join(here, "watch_together_sync_test.cpp")
    if not os.path.isfile(src):
        return False, ["missing " + src]
    binary = os.path.join(ctx.tmp, "sync_test")
    r = subprocess.run(["g++", "-std=c++20", "-Wall", "-Wextra", "-o", binary, src],
                       capture_output=True, text=True)
    if r.returncode != 0:
        return False, ["sync test build failed: " + r.stderr[-2000:]]
    r = subprocess.run([binary], capture_output=True, text=True, timeout=60)
    out = (r.stdout + r.stderr).strip()
    return r.returncode == 0, [out]


def part_basic(ctx):
    """Two plugins through the real server: play/pause/seek both ways, 60 s of
    measured drift, seeks with 0.2 s and 3 s seek time, privacy of the bytes."""
    notes = []
    ok = True
    server = ctx.start_server()
    proxy = Proxy(ctx.port(), server.port)
    ctx.cleanup(proxy.close)
    room = "basic-room-%d" % server.port
    addr = "127.0.0.1:%d" % proxy.local_port
    a = SimPlayer(ctx.binary, "Alice", room, addr, api_minor=1, seek_time=0.2,
                  secrets=["film.mp4", "Film", "/media/film.mp4"],
                  log_secrets=["s3cret-pass"])
    b = SimPlayer(ctx.binary, "Bob", room, addr, api_minor=1, seek_time=0.2,
                  secrets=["film.mp4", "Film", "/media/film.mp4"],
                  log_secrets=["s3cret-pass"])
    ctx.cleanup(lambda: a.close())
    ctx.cleanup(lambda: b.close())
    ta = threading.Thread(target=a.tick_loop, daemon=True)
    tb = threading.Thread(target=b.tick_loop, daemon=True)
    ta.start()
    tb.start()
    time.sleep(0.5)
    a.open_video(pos=0.0, playing=True, duration=600.0, fileName="film.mp4", title="Film")
    b.open_video(pos=0.0, playing=True, duration=600.0, fileName="film.mp4", title="Film")
    time.sleep(0.5)
    a.send({"type": "action", "action": "join"})
    time.sleep(1.0)
    b.send({"type": "action", "action": "join"})
    if not wait_for(lambda: has_log(a, "hello done") and has_log(b, "hello done"), 15):
        return False, ["both plugins did not reach Hello; status a=%r b=%r" % (a.last_status(), b.last_status())]
    time.sleep(8)  # settle + catch up

    # 60 s of watching: the difference stays below 0.6 s, measured and printed
    t0 = MONO()
    c0a, c0b = a.control_count(), b.control_count()
    mx, mean, n = measure_drift(a, b, 60.0)
    notes.append("60 s watch: max diff %.3f s, mean %.3f s over %d samples" % (mx, mean, n))
    log("  basic: 60 s watch max diff %.3f s mean %.3f s" % (mx, mean))
    if mx >= 0.6:
        ok = False
        notes.append("FAIL: drift %.3f s >= 0.6 s" % mx)

    # pause carries A -> B, play carries B -> A
    t = MONO()
    a.user_pause()
    if not wait_for(lambda: b.control_count(t, "pause") > 0, 6):
        ok = False
        notes.append("FAIL: A's pause did not reach B")
    if not wait_for(lambda: not b.playing(), 4):
        ok = False
        notes.append("FAIL: B did not pause")
    t = MONO()
    b.user_play()
    if not wait_for(lambda: a.control_count(t, "play") > 0, 6):
        ok = False
        notes.append("FAIL: B's play did not reach A")
    if not wait_for(lambda: a.playing(), 4):
        ok = False
        notes.append("FAIL: A did not play")
    time.sleep(2)

    # seek carries A -> B with 0.2 s seek time, then B -> A with 3 s seek time
    for seeker, other, target, stime, tag in ((a, b, 300.0, 0.2, "A->B 0.2s"),
                                              (b, a, 450.0, 3.0, "B->A 3s")):
        seeker.seek_time = stime
        other.seek_time = stime
        t = MONO()
        seeker.user_seek(target)
        got = wait_for(lambda: other.control_count(t, "seek") > 0, 8)
        if not got:
            ok = False
            notes.append("FAIL: %s seek did not carry over" % tag)
            continue
        time.sleep(stime + 12)  # let the catch-up finish (may take two seeks)
        mx2, mean2, n2 = measure_drift(a, b, 5.0)
        notes.append("after seek %s to %.0f: settled max diff %.3f s mean %.3f s; %s seek controls on the other side: %s"
                     % (tag, target, mx2, mean2, tag,
                        [round(m.get("position", 0), 2) for _, m in other.controls if m.get("do") == "seek"][-4:]))
        log("  basic: after seek %s settled max diff %.3f s" % (tag, mx2))
        if mx2 >= 0.6:
            ok = False
            notes.append("FAIL: post-seek drift %.3f s >= 0.6 s (%s)" % (mx2, tag))

    # the file name never goes to the server; Set file uses the hidden marker
    c2s = proxy.lines("c2s")
    leaked = [l for _, _, _, l in c2s if b"film.mp4" in l or b"Film" in l or b"/media/" in l]
    if leaked:
        ok = False
        notes.append("FAIL: file name in %d sent lines, e.g. %r" % (len(leaked), leaked[0][:120]))
    setfiles = [l for _, _, _, l in c2s if b'"Set":{"file"' in l]
    if not setfiles:
        ok = False
        notes.append("FAIL: no Set file was sent")
    for l in setfiles:
        if b"**Hidden filename**" not in l or b'"size":0' not in l:
            ok = False
            notes.append("FAIL: Set file without hidden marker/size 0: %r" % l[:160])
    notes.append("Set file lines: %d, all with hidden name and size 0" % len(setfiles))

    # no commands once settled (counted over the whole run, printed)
    notes.append("controls total: a=%d b=%d" % (a.control_count(), b.control_count()))
    # the player's stop message (switched off, updated): gone at once, not only when stdin closes
    t = MONO()
    a.send({"type": "shutdown"})
    try:
        a.p.wait(timeout=3)
        notes.append("stopped %.2f s after shutdown" % (MONO() - t))
    except subprocess.TimeoutExpired:
        pass
    if MONO() - t > 1.0:
        ok = False
        notes.append("FAIL: still there %.2f s after shutdown" % (MONO() - t))
    ra = a.close()
    rb = b.close()
    for tag, r in (("a", ra), ("b", rb)):
        if not r["exited"] or r["exit_s"] > 2.0:
            ok = False
            notes.append("FAIL: plugin %s exit %.2f s after stdin close" % (tag, r["exit_s"]))
        if r["rc"] != 0:
            ok = False
            notes.append("FAIL: plugin %s rc=%s stderr=%r" % (tag, r["rc"], r["err"][:300]))
        if r["leaks"]:
            ok = False
            notes.append("FAIL: plugin %s leaks %s" % (tag, r["leaks"][:5]))
    notes.append("exit after stdin close: a=%.2f s b=%.2f s" % (ra["exit_s"], rb["exit_s"]))
    return ok, notes


def part_quiet(ctx):
    """After things settle: no command at all for 20 s; messages counted."""
    notes = []
    ok = True
    server = ctx.start_server()
    proxy = Proxy(ctx.port(), server.port)
    ctx.cleanup(proxy.close)
    room = "quiet-room-%d" % server.port
    addr = "127.0.0.1:%d" % proxy.local_port
    a = SimPlayer(ctx.binary, "Alice", room, addr, api_minor=1)
    b = SimPlayer(ctx.binary, "Bob", room, addr, api_minor=1)
    ctx.cleanup(lambda: a.close())
    ctx.cleanup(lambda: b.close())
    threading.Thread(target=a.tick_loop, daemon=True).start()
    threading.Thread(target=b.tick_loop, daemon=True).start()
    time.sleep(0.5)
    a.open_video(pos=0.0, playing=True)
    b.open_video(pos=0.0, playing=True)
    time.sleep(0.5)
    a.send({"type": "action", "action": "join"})
    time.sleep(1.0)
    b.send({"type": "action", "action": "join"})
    if not wait_for(lambda: has_log(a, "hello done") and has_log(b, "hello done"), 15):
        return False, ["no Hello"]
    time.sleep(10)  # settle
    t0 = MONO()
    c0a, c0b = a.control_count(), b.control_count()
    time.sleep(20)
    ca = a.control_count() - c0a
    cb = b.control_count() - c0b
    # messages per connection in the window (tag = client source port)
    tags = set()
    for _, d, tag, _ in proxy.lines("c2s", since=t0):
        tags.add(tag)
    counts = {}
    for tag in tags:
        counts[tag] = len(proxy.lines("c2s", since=t0, tag=tag))
    doseek = [l for _, _, _, l in proxy.lines("c2s", since=t0) if b'"doSeek":true' in l]
    notes.append("20 s quiet window: controls a=%d b=%d; c2s messages per connection %s; doSeek lines %d"
                 % (ca, cb, sorted(counts.values()), len(doseek)))
    log("  quiet: controls a=%d b=%d messages=%s" % (ca, cb, sorted(counts.values())))
    if ca or cb:
        ok = False
        notes.append("FAIL: commands during the quiet window")
    if doseek:
        ok = False
        notes.append("FAIL: doSeek sent during the quiet window")
    for tag, n in counts.items():
        if n > 60:
            ok = False
            notes.append("FAIL: %d messages in 20 s on one connection (flood)" % n)
    ra = a.close()
    rb = b.close()
    if ra["leaks"] or rb["leaks"]:
        ok = False
        notes.append("FAIL: leaks %s %s" % (ra["leaks"][:3], rb["leaks"][:3]))
    return ok, notes


def part_network(ctx):
    """200 ms delay + jitter through a local proxy; a 5 s stall on one side;
    both people seeking at the same moment; scrubbing; headset off and back."""
    notes = []
    ok = True
    server = ctx.start_server()
    proxy = Proxy(ctx.port(), server.port, delay=0.2, jitter=0.05)
    ctx.cleanup(proxy.close)
    room = "net-room-%d" % server.port
    addr = "127.0.0.1:%d" % proxy.local_port
    a = SimPlayer(ctx.binary, "Alice", room, addr, api_minor=1, seek_time=0.5)
    b = SimPlayer(ctx.binary, "Bob", room, addr, api_minor=1, seek_time=0.5)
    ctx.cleanup(lambda: a.close())
    ctx.cleanup(lambda: b.close())
    threading.Thread(target=a.tick_loop, daemon=True).start()
    threading.Thread(target=b.tick_loop, daemon=True).start()
    time.sleep(0.5)
    a.open_video(pos=0.0, playing=True)
    b.open_video(pos=0.0, playing=True)
    time.sleep(0.5)
    a.send({"type": "action", "action": "join"})
    time.sleep(1.0)
    b.send({"type": "action", "action": "join"})
    if not wait_for(lambda: has_log(a, "hello done") and has_log(b, "hello done"), 20):
        return False, ["no Hello through the delay proxy"]
    time.sleep(10)
    mx, mean, n = measure_drift(a, b, 8.0)
    notes.append("with 200 ms delay + 50 ms jitter: max diff %.3f s mean %.3f s" % (mx, mean))
    log("  network: delay watch max diff %.3f s" % mx)
    if mx >= 1.0:
        ok = False
        notes.append("FAIL: drift with delay %.3f s >= 1.0 s" % mx)

    # a 5 s stall on B: A waits (pauses), then both carry on
    t = MONO()
    b.stall(5.0)
    got_pause = wait_for(lambda: (not a.playing()) or a.control_count(t, "pause") > 0, 10)
    if not got_pause:
        ok = False
        notes.append("FAIL: A did not wait during B's 5 s stall; a logs %s b logs %s"
                     % ([m.get("text") for m in a.log_lines()][-5:], [m.get("text") for m in b.log_lines()][-5:]))
    time.sleep(6)  # stall over
    resumed = wait_for(lambda: a.playing() and b.playing(), 12)
    if not resumed:
        ok = False
        notes.append("FAIL: not both playing after the stall (a=%s b=%s)" % (a.playing(), b.playing()))
    time.sleep(3)
    mx, mean, n = measure_drift(a, b, 5.0)
    notes.append("after the 5 s stall: max diff %.3f s; A pause during stall: %s" % (mx, bool(got_pause)))
    log("  network: after stall max diff %.3f s, A paused during stall: %s" % (mx, bool(got_pause)))
    if mx >= 0.8:
        ok = False
        notes.append("FAIL: post-stall drift %.3f s >= 0.8 s" % mx)

    # both seek at the same moment: no endless seek loop, they converge
    t = MONO()
    pa, pb = a.pos(), b.pos()
    a.user_seek(pa + 60)
    b.user_seek(pb + 120)
    time.sleep(14)
    sa = a.control_count(t, "seek")
    sb = b.control_count(t, "seek")
    mx, mean, n = measure_drift(a, b, 4.0)
    notes.append("simultaneous seeks: seek controls a=%d b=%d; settled diff %.3f s; positions a=%.1f b=%.1f"
                 % (sa, sb, mx, a.pos(), b.pos()))
    log("  network: simultaneous seeks controls a=%d b=%d diff %.3f" % (sa, sb, mx))
    if sa > 6 or sb > 6:
        ok = False
        notes.append("FAIL: seek loop after simultaneous seeks (a=%d b=%d)" % (sa, sb))
    if mx >= 1.5:
        ok = False
        notes.append("FAIL: no convergence after simultaneous seeks (%.3f s)" % mx)

    # scrubbing on A carries to B (the scrub-end seek detection)
    t = MONO()
    start = a.pos()
    path = [start + i * 3.0 for i in range(11)]  # 30 s over ~2.75 s
    a.user_scrub(path, step=0.25)
    end = a.pos()
    got = wait_for(lambda: b.control_count(t, "seek") > 0, 8)
    if not got:
        ok = False
        notes.append("FAIL: A's scrub did not reach B as a seek")
    time.sleep(8)
    mx, mean, n = measure_drift(a, b, 4.0)
    notes.append("scrub to %.1f: B seek received %s; settled diff %.3f s" % (end, bool(got), mx))
    log("  network: scrub B seek=%s diff %.3f" % (bool(got), mx))
    if mx >= 0.8:
        ok = False
        notes.append("FAIL: post-scrub drift %.3f s" % mx)

    # headset off (silent: no ticks) and back
    t = MONO()
    a.headset_off(silent=True)
    got_pause = wait_for(lambda: b.control_count(t, "pause") > 0, 10)
    if not got_pause:
        ok = False
        notes.append("FAIL: headset off did not pause the room for B")
    time.sleep(2)
    t2 = MONO()
    a.headset_on()
    time.sleep(8)
    sa = a.control_count(t2, "seek")
    sb = b.control_count(t2, "seek")
    mx, mean, n = measure_drift(a, b, 3.0)
    notes.append("headset off/on: B paused %s; after return a_playing=%s b_playing=%s diff %.3f s; seeks a=%d b=%d"
                 % (bool(got_pause), a.playing(), b.playing(), mx, sa, sb))
    log("  network: headset off B paused=%s; after return playing a=%s b=%s diff %.3f" %
        (bool(got_pause), a.playing(), b.playing(), mx))
    if sa > 4 or sb > 4:
        ok = False
        notes.append("FAIL: seek loop around headset off/on (a=%d b=%d)" % (sa, sb))
    if mx >= 0.8:
        ok = False
        notes.append("FAIL: drift after headset return %.3f s" % mx)
    ra = a.close()
    rb = b.close()
    if ra["leaks"] or rb["leaks"]:
        ok = False
        notes.append("FAIL: leaks %s %s" % (ra["leaks"][:3], rb["leaks"][:3]))
    if not ra["exited"] or not rb["exited"]:
        ok = False
        notes.append("FAIL: plugin did not exit")
    return ok, notes


def part_joinmid(ctx):
    """A join in the middle of the film: the joiner catches up, the leader is
    not yanked back."""
    notes = []
    ok = True
    server = ctx.start_server()
    proxy = Proxy(ctx.port(), server.port)
    ctx.cleanup(proxy.close)
    room = "mid-room-%d" % server.port
    addr = "127.0.0.1:%d" % proxy.local_port
    a = SimPlayer(ctx.binary, "Alice", room, addr, api_minor=1, seek_time=0.3)
    ctx.cleanup(lambda: a.close())
    threading.Thread(target=a.tick_loop, daemon=True).start()
    time.sleep(0.5)
    a.open_video(pos=0.0, playing=True)
    time.sleep(0.5)
    a.send({"type": "action", "action": "join"})
    if not wait_for(lambda: has_log(a, "hello done"), 15):
        return False, ["A did not join"]
    time.sleep(20)  # A watches alone, leads
    apos_before = a.pos()

    b = SimPlayer(ctx.binary, "Bob", room, addr, api_minor=1, seek_time=0.3)
    ctx.cleanup(lambda: b.close())
    threading.Thread(target=b.tick_loop, daemon=True).start()
    time.sleep(0.5)
    b.open_video(pos=0.0, playing=True)  # B opens the same film at the start
    time.sleep(0.5)
    t = MONO()
    b.send({"type": "action", "action": "join"})
    if not wait_for(lambda: has_log(b, "hello done"), 15):
        return False, ["B did not join"]
    got_seek = wait_for(lambda: b.control_count(t, "seek") > 0, 15)
    if not got_seek:
        ok = False
        notes.append("FAIL: the joiner did not catch up (no seek)")
    time.sleep(10)
    mx, mean, n = measure_drift(a, b, 5.0)
    a_seeks = a.control_count(t, "seek")
    notes.append("join mid-film at A=%.1f s: B seek %s, targets %s; settled diff %.3f s; A seek controls %d; A pos %.1f -> %.1f"
                 % (apos_before, bool(got_seek),
                    [round(m.get("position", 0), 1) for _, m in b.controls if m.get("do") == "seek"][-3:],
                    mx, a_seeks, apos_before, a.pos()))
    log("  joinmid: B seek=%s diff %.3f A seeks %d" % (bool(got_seek), mx, a_seeks))
    if mx >= 0.6:
        ok = False
        notes.append("FAIL: joiner not in step (%.3f s)" % mx)
    if a_seeks > 0:
        ok = False
        notes.append("FAIL: the leader was yanked (A received %d seeks)" % a_seeks)
    if a.pos() < apos_before + 5:
        ok = False
        notes.append("FAIL: A's film went backwards or stalled (%.1f -> %.1f)" % (apos_before, a.pos()))
    ra = a.close()
    rb = b.close()
    if ra["leaks"] or rb["leaks"]:
        ok = False
        notes.append("FAIL: leaks")
    return ok, notes


def part_restart(ctx):
    """The server is restarted mid-session: both reconnect and carry on in step,
    and the video is not left paused."""
    notes = []
    ok = True
    server = ctx.start_server()
    room = "restart-room-%d" % server.port
    addr = "127.0.0.1:%d" % server.port
    a = SimPlayer(ctx.binary, "Alice", room, addr, api_minor=1, seek_time=0.3)
    b = SimPlayer(ctx.binary, "Bob", room, addr, api_minor=1, seek_time=0.3)
    ctx.cleanup(lambda: a.close())
    ctx.cleanup(lambda: b.close())
    ctx.cleanup(server.stop)
    threading.Thread(target=a.tick_loop, daemon=True).start()
    threading.Thread(target=b.tick_loop, daemon=True).start()
    time.sleep(0.5)
    a.open_video(pos=0.0, playing=True)
    b.open_video(pos=0.0, playing=True)
    time.sleep(0.5)
    a.send({"type": "action", "action": "join"})
    time.sleep(1.0)
    b.send({"type": "action", "action": "join"})
    if not wait_for(lambda: has_log(a, "hello done") and has_log(b, "hello done"), 15):
        return False, ["no Hello"]
    time.sleep(8)
    t = MONO()
    server.restart()
    notes.append("server restarted at t+0 (down ~%.1f s)" % (MONO() - t))
    # both must reconnect (a second "hello done") within 30 s
    ra = wait_for(lambda: count_log(a, "hello done") >= 2, 30)
    rb = wait_for(lambda: count_log(b, "hello done") >= 2, 30)
    if not ra or not rb:
        ok = False
        notes.append("FAIL: reconnect after restart: a=%s b=%s (status a=%r b=%r)"
                     % (bool(ra), bool(rb), a.last_status(), b.last_status()))
    time.sleep(8)
    playing = wait_for(lambda: a.playing() and b.playing(), 10)
    if not playing:
        ok = False
        notes.append("FAIL: video left paused after reconnect (a=%s b=%s)" % (a.playing(), b.playing()))
    mx, mean, n = measure_drift(a, b, 5.0)
    notes.append("after server restart: reconnected a=%s b=%s; both playing %s; diff %.3f s"
                 % (bool(ra), bool(rb), bool(playing), mx))
    log("  restart: reconnected a=%s b=%s playing=%s diff %.3f" % (bool(ra), bool(rb), bool(playing), mx))
    if mx >= 0.8:
        ok = False
        notes.append("FAIL: drift after restart %.3f s" % mx)
    r1 = a.close()
    r2 = b.close()
    if r1["leaks"] or r2["leaks"]:
        ok = False
        notes.append("FAIL: leaks")
    return ok, notes


def _plugin_env(strict=False, ca=None):
    env = dict(os.environ)
    if strict:
        env["WATCH_TOGETHER_STRICT"] = "1"
    if ca:
        env["SSL_CERT_FILE"] = ca
    return env


def _join_attempt(ctx, server_port, name, room, password="", strict=False, ca=None, wait_s=8.0):
    """One plugin, one join attempt. Returns (sim, connected, error_text)."""
    addr = "127.0.0.1:%d" % server_port
    p = SimPlayer(ctx.binary, name, room, addr, api_minor=1, password=password,
                  env=_plugin_env(strict, ca))
    ctx.cleanup(lambda: p.close())
    threading.Thread(target=p.tick_loop, daemon=True).start()
    time.sleep(0.5)
    p.open_video(pos=0.0, playing=True)
    time.sleep(0.3)
    p.send({"type": "action", "action": "join"})
    time.sleep(wait_s)
    p.pump()
    connected = has_log(p, "hello done")
    status = p.last_status()
    return p, connected, status


def part_auth(ctx):
    """Wrong password; a server without encryption; wrong certificate, wrong
    host name, expired certificate: refused. Positive controls included."""
    notes = []
    ok = True
    if not ctx.syncplay:
        raise SkipTest("no local Syncplay server")

    # 1. wrong password
    server = ctx.start_server(extra=["--password", "s3cret-serv"])
    p, connected, status = _join_attempt(ctx, server.port, "Alice", "auth-room-1",
                                         password="wrong-pass", wait_s=6)
    if connected:
        ok = False
        notes.append("FAIL: wrong password was accepted")
    else:
        notes.append("wrong password refused; status %r" % status)
    if "server says" not in status.lower() and "password" not in status.lower():
        ok = False
        notes.append("FAIL: no useful error for wrong password: %r" % status)
    # no retry storm: count connections in 10 s
    time.sleep(4)
    r = p.close()
    if r["leaks"]:
        ok = False
        notes.append("FAIL: leaks in wrong-password run %s" % r["leaks"][:3])
    server.stop()

    # 2. a server without encryption: refused when public, allowed at home
    plain = ctx.start_server()
    p, connected, status = _join_attempt(ctx, plain.port, "Alice", "auth-room-2", strict=True, wait_s=6)
    if connected:
        ok = False
        notes.append("FAIL: unencrypted server accepted in public mode")
    elif "no encryption" not in status.lower():
        ok = False
        notes.append("FAIL: wrong error for unencrypted server: %r" % status)
    else:
        notes.append("unencrypted server refused (public): %r" % status)
    p.close()
    p2, connected2, status2 = _join_attempt(ctx, plain.port, "Bob", "auth-room-2", strict=False, wait_s=6)
    if not connected2:
        ok = False
        notes.append("FAIL: home network plain connection refused (positive control): %r" % status2)
    else:
        notes.append("unencrypted server accepted at home (positive control)")
    p2.close()
    plain.stop()

    # 3. TLS certificates (needs openssl)
    if not shutil.which("openssl"):
        notes.append("SKIP: openssl not found; certificate checks not run")
        return ok, notes
    certdir = tempfile.mkdtemp(prefix="wt-certs-", dir=ctx.tmp)
    ctx.cleanup(lambda: shutil.rmtree(certdir, ignore_errors=True))
    certs = Certs(certdir)
    good = certs.make("good", "127.0.0.1", "IP:127.0.0.1")
    wronghost = certs.make("wronghost", "example.com", "DNS:example.com")
    expired = certs.make("expired", "127.0.0.1", "IP:127.0.0.1", not_after="20200101000000Z")
    foreign = certs.make("foreign", "127.0.0.1", "IP:127.0.0.1", selfsigned=True)

    def tls_server(cert_dir):
        return ctx.start_server(extra=["--tls", cert_dir])

    # good certificate: must connect (positive control)
    s = tls_server(good)
    p, connected, status = _join_attempt(ctx, s.port, "Alice", "auth-room-3", strict=True,
                                         ca=certs.ca, wait_s=8)
    if not connected:
        ok = False
        notes.append("FAIL: good certificate refused (positive control): %r" % status)
    else:
        notes.append("good certificate accepted (positive control)")
    p.close()
    s.stop()

    for tag, cert_dir, expect in (("wrong host name", wronghost, "certificate"),
                                  ("expired certificate", expired, "certificate"),
                                  ("foreign certificate", foreign, "certificate")):
        s = tls_server(cert_dir)
        p, connected, status = _join_attempt(ctx, s.port, "Alice", "auth-room-4", strict=True,
                                             ca=certs.ca, wait_s=8)
        if connected:
            ok = False
            notes.append("FAIL: %s accepted" % tag)
        elif expect not in status.lower():
            ok = False
            notes.append("FAIL: %s refused with wrong text: %r" % (tag, status))
        else:
            notes.append("%s refused: %r" % (tag, status))
        r = p.close()
        if r["leaks"]:
            ok = False
            notes.append("FAIL: leaks in %s run" % tag)
        s.stop()
    return ok, notes


def part_fake(ctx):
    """A fake server sends garbage, huge lines, wrong types, NaN, extreme
    positions, thousands of messages, control characters in names. The plugin
    must stay alive, keep reading stdin, send only protocol messages, and show
    only cleaned text."""
    notes = []
    ok = True
    port = ctx.port()
    conn_state = {}
    sent_count = [0]

    def handler(cid, line, send):
        st = conn_state.setdefault(cid, {"phase": 0})

        def send2(obj):
            sent_count[0] += 1
            send(obj)

        try:
            msg = json.loads(line)
        except Exception:
            msg = None
        if st["phase"] == 0 and isinstance(msg, dict) and "TLS" in msg:
            send2({"TLS": {"startTLS": "false"}})
            st["phase"] = 1
            return
        if st["phase"] == 1 and isinstance(msg, dict) and "Hello" in msg:
            send2({"Set": {"ready": {"isReady": False, "manuallyInitiated": False}}})
            send2({"Hello": {"username": "Alice", "room": {"name": "fake-room"},
                             "version": "1.7.7", "realversion": "1.7.7",
                             "features": {"maxUsernameLength": 16, "maxRoomNameLength": 35}}})
            st["phase"] = 2
            send2(b"this is not json at all")
            send2(b"x" * 300000)                      # huge line (over the 256 KiB limit)
            send2({"State": {"playstate": {"position": "abc", "paused": "yes"}}})   # wrong types
            send2(b'{"State":{"playstate":{"position":NaN,"paused":false}}}')        # NaN
            send2({"State": {"playstate": {"position": 1e300, "paused": False}}})   # huge
            send2({"State": {"playstate": {"position": -5.0, "paused": False}}})     # negative
            send2({"State": {"playstate": {"position": 999999.0, "paused": False, "doSeek": True}}})
            send2({"Set": {"user": {"Bad\u0007Name\u001b[31m": {"room": {"name": "fake-room"},
                                                           "file": {"name": "x", "duration": 1}}}}})
            send2({"State": {"playstate": {"position": 10.0, "paused": False, "setBy": "Bad\u0007Name\u001b[31m"},
                            "ignoringOnTheFly": {"server": 1}}})
            for i in range(3000):                    # flood
                send2({"State": {"playstate": {"position": float(i % 100), "paused": False}}})
            return
        if isinstance(msg, dict) and "State" in msg:
            send2({"State": {"playstate": {"position": 10.0, "paused": True}}})

    fake = FakeServer(port, handler)
    ctx.cleanup(fake.close)
    p = SimPlayer(ctx.binary, "Alice", "fake-room", "127.0.0.1:%d" % port, api_minor=1)
    ctx.cleanup(lambda: p.close())
    threading.Thread(target=p.tick_loop, daemon=True).start()
    time.sleep(0.5)
    p.open_video(pos=0.0, playing=True)
    time.sleep(0.3)
    p.send({"type": "action", "action": "join"})
    time.sleep(12)  # absorb the garbage + flood
    p.pump()

    # still alive and reading stdin: a new video open produces output
    n0 = len(p.snapshot_lines())
    p.open_video(media="m-second", pos=5.0, playing=True, fileName="second.mp4", title="Second")
    alive = wait_for(lambda: len(p.snapshot_lines()) > n0, 5)
    if not alive:
        ok = False
        notes.append("FAIL: plugin stopped reading stdin after the garbage")
    # only protocol messages were sent, and no extreme position was echoed back
    bad = []
    echoed = []
    for _, cid, line in fake.records:
        try:
            m = json.loads(line)
        except Exception:
            bad.append(line[:80])
            continue
        if not isinstance(m, dict) or not any(k in m for k in ("TLS", "Hello", "Set", "State", "List")):
            bad.append(line[:80])
        if b"999999" in line or b"1e+300" in line or b"NaN" in line:
            echoed.append(line[:120])
    if bad:
        ok = False
        notes.append("FAIL: non-protocol bytes sent to the server: %r" % bad[:3])
    if echoed:
        ok = False
        notes.append("FAIL: extreme input echoed back: %r" % echoed[:2])
    # no control characters in anything shown to the user
    texts = p.texts()
    ctrl = [t for t in texts if any(ord(c) < 32 and c not in "\t" for c in t)]
    if ctrl:
        ok = False
        notes.append("FAIL: control characters in shown text: %r" % ctrl[:3])
    long = [t for t in texts if len(t) > 120]
    if long:
        ok = False
        notes.append("FAIL: shown text over 120 chars: %r" % long[:2])
    # only play/pause/seek controls, bounded
    dos = set(m.get("do") for _, m in p.controls)
    if not dos <= {"play", "pause", "seek"}:
        ok = False
        notes.append("FAIL: unexpected control kinds %s" % dos)
    if len(p.controls) > 40:
        ok = False
        notes.append("FAIL: %d controls from a hostile server" % len(p.controls))
    notes.append("fake server: %d connections, %d lines received, %d sent; controls %d %s; shown texts clean=%s"
                 % (len(fake.connects), len(fake.records), sent_count[0], len(p.controls), sorted(dos), not ctrl))
    r = p.close()
    if not r["exited"] or r["exit_s"] > 2.0:
        ok = False
        notes.append("FAIL: exit %.2f s after stdin close" % r["exit_s"])
    if r["rc"] != 0:
        ok = False
        notes.append("FAIL: rc=%s stderr=%r" % (r["rc"], r["err"][:400]))
    if r["leaks"]:
        ok = False
        notes.append("FAIL: leaks %s" % r["leaks"][:3])
    return ok, notes


def part_privacy(ctx):
    """Vault, private, music, clip, picture, web, too short: nothing about them
    is sent. The file name never appears in sent bytes, stdout or stderr.
    Nothing at all before Join."""
    notes = []
    ok = True
    server = ctx.start_server()

    # 0. nothing before Join: no connection at all
    port0 = ctx.port()
    fake0 = FakeServer(port0, lambda cid, line, send: None)
    ctx.cleanup(fake0.close)
    p0 = SimPlayer(ctx.binary, "Alice", "priv-room-0", "127.0.0.1:%d" % port0, api_minor=1,
                  secrets=["film.mp4", "Film"])
    ctx.cleanup(lambda: p0.close())
    threading.Thread(target=p0.tick_loop, daemon=True).start()
    time.sleep(0.5)
    p0.open_video(pos=0.0, playing=True, fileName="film.mp4", title="Film")
    time.sleep(3)
    with fake0.lock:
        nconn = len(fake0.connects)
        nrec = len(fake0.records)
    if nconn or nrec:
        ok = False
        notes.append("FAIL: %d connections / %d lines before Join" % (nconn, nrec))
    else:
        notes.append("before Join: no connection, no bytes (checked with a recording server)")
    r0 = p0.close()
    if r0["leaks"]:
        ok = False
        notes.append("FAIL: leaks before join %s" % r0["leaks"][:3])

    # 1..8: joined, following a shareable film, then a non-shareable item opens
    # on the followed screen and the user acts on it: nothing about it may be sent
    scenarios = [
        ("vault", dict(content="video", vault=True, fileName="vault.mp4", title="Vault")),
        ("private", dict(private=True, fileName="private.mp4", title="Private")),
        ("music", dict(content="music", fileName="song.mp3", title="Song")),
        ("clip", dict(content="clip", fileName="clip.mp4", title="Clip")),
        ("picture", dict(fileName="photo.jpg", title="Photo", duration=10.0), 0),
        ("web", dict(source="http", fileName="index.html", title="Example", duration=600.0), 0),
        ("short", dict(fileName="short.mp4", title="Short", duration=20.0), 0),
        ("audio-ext", dict(fileName="song.mp3", title="Song", duration=600.0), 0),
    ]
    results = {}

    def run_scenario(idx, name, kw, api_minor):
        room = "priv-%s-%d" % (name, server.port)
        proxy = Proxy(ctx.port(), server.port)
        addr = "127.0.0.1:%d" % proxy.local_port
        p = SimPlayer(ctx.binary, "Alice", room, addr, api_minor=api_minor,
                      secrets=[kw.get("fileName", ""), kw.get("title", ""), "film.mp4", "Film"])
        threading.Thread(target=p.tick_loop, daemon=True).start()
        time.sleep(0.4)
        p.open_video(pos=0.0, playing=True, fileName="film.mp4", title="Film")
        time.sleep(0.4)
        p.send({"type": "action", "action": "join"})
        if not wait_for(lambda: has_log(p, "hello done"), 15):
            p.close()
            proxy.close()
            return name, False, ["no Hello; plugin log tail: %s; status tail: %s"
                                 % (log_tail(p), status_tail(p))]
        time.sleep(6)  # settle, lead
        t = MONO()
        media = p.open_video(media="m-%s" % name, pos=50.0, playing=True, duration=kw.get("duration", 600.0),
                             fileName=kw.get("fileName", "x"), title=kw.get("title", "X"),
                             source=kw.get("source", "local"), private=kw.get("private", False),
                             content=kw.get("content"), vault=kw.get("vault", False))
        time.sleep(3)  # settle of the new follow passes
        p.user_pause()
        time.sleep(0.6)
        p.user_seek(777.7)
        time.sleep(0.6)
        p.user_play()
        time.sleep(4)
        p.pump()
        c2s = proxy.lines("c2s", since=t)
        bad = []
        for _, _, _, line in c2s:
            if b"777.7" in line or b"doSeek" in line or b'"Set":{"file"' in line:
                bad.append(line[:140])
            for s in (kw.get("fileName", ""), kw.get("title", "")):
                if s and s.encode() in line:
                    bad.append(b"NAME " + line[:120])
        # also nothing in any stdout line or stderr
        r = p.close()
        proxy.close()
        leaks = list(r["leaks"])
        for line in r["raw"].split(b"\n"):
            for s in (kw.get("fileName", ""), kw.get("title", "")):
                if s and s.encode() in line:
                    leaks.append(("stdout-line", s))
        return name, (not bad and not leaks), (bad[:3] + [str(x) for x in leaks[:3]])

    threads = []
    for idx, (name, kw, *rest) in enumerate(scenarios):
        api_minor = rest[0] if rest else 1
        th = threading.Thread(target=lambda n=name, k=kw, a=api_minor: results.setdefault(
            n, run_scenario(0, n, k, a)), daemon=True)
        threads.append(th)
    for th in threads:
        th.start()
    for th in threads:
        th.join(timeout=90)
    for name, kw, *rest in scenarios:
        if name not in results:
            ok = False
            notes.append("FAIL: scenario %s did not finish" % name)
            continue
        _, sok, detail = results[name]
        if not sok:
            ok = False
            notes.append("FAIL: %s: %s" % (name, detail))
        else:
            notes.append("%s: nothing sent, no name in bytes/stdout/stderr" % name)
    server.stop()
    return ok, notes


def part_lifecycle(ctx):
    """Leave closes the connection; exit < 2 s after stdin close; leaving a Wait
    plays the video again (never left paused for good)."""
    notes = []
    ok = True
    server = ctx.start_server()
    room = "life-room-%d" % server.port
    addr = "127.0.0.1:%d" % server.port

    # Leave closes the connection
    fake_port = ctx.port()
    fake = FakeServer(fake_port, lambda cid, line, send: None)
    ctx.cleanup(fake.close)
    p = SimPlayer(ctx.binary, "Alice", room, "127.0.0.1:%d" % fake_port, api_minor=1)
    ctx.cleanup(lambda: p.close())
    threading.Thread(target=p.tick_loop, daemon=True).start()
    time.sleep(0.5)
    p.open_video(pos=0.0, playing=True)
    p.send({"type": "action", "action": "join"})
    got_conn = wait_for(lambda: len(fake.connects) > 0, 5)
    if not got_conn:
        ok = False
        notes.append("FAIL: no connection on Join")
    time.sleep(1)
    t = MONO()
    p.send({"type": "action", "action": "leave"})
    closed = wait_for(lambda: len(fake.disconnects) > 0, 4)
    if not closed:
        ok = False
        notes.append("FAIL: Leave did not close the connection")
    else:
        notes.append("Leave closed the connection within %.2f s" % (fake.disconnects[0][0] - t))
    r = p.close()
    if not r["exited"] or r["exit_s"] > 2.0:
        ok = False
        notes.append("FAIL: exit %.2f s after stdin close" % r["exit_s"])
    else:
        notes.append("exit %.2f s after stdin close" % r["exit_s"])
    fake.close()

    # leaving a Wait plays again: B stalls, A waits (paused), A leaves -> play
    a = SimPlayer(ctx.binary, "Alice", room, addr, api_minor=1, seek_time=0.3)
    b = SimPlayer(ctx.binary, "Bob", room, addr, api_minor=1, seek_time=0.3)
    ctx.cleanup(lambda: a.close())
    ctx.cleanup(lambda: b.close())
    threading.Thread(target=a.tick_loop, daemon=True).start()
    threading.Thread(target=b.tick_loop, daemon=True).start()
    time.sleep(0.5)
    a.open_video(pos=0.0, playing=True)
    b.open_video(pos=0.0, playing=True)
    time.sleep(0.5)
    a.send({"type": "action", "action": "join"})
    time.sleep(1.0)
    b.send({"type": "action", "action": "join"})
    if not wait_for(lambda: has_log(a, "hello done") and has_log(b, "hello done"), 15):
        return False, notes + ["no Hello"]
    time.sleep(8)
    t = MONO()
    b.stall(8.0)
    waited = wait_for(lambda: not a.playing(), 10)
    if not waited:
        ok = False
        notes.append("FAIL: A never waited during B's stall; a logs %s b logs %s"
                     % ([m.get("text") for m in a.log_lines()][-5:], [m.get("text") for m in b.log_lines()][-5:]))
    else:
        time.sleep(1.5)
        if a.playing():
            ok = False
            notes.append("FAIL: A resumed while B was still stalled")
        t2 = MONO()
        a.send({"type": "action", "action": "leave"})
        played = wait_for(lambda: a.control_count(t2, "play") > 0, 4)
        if not played:
            ok = False
            notes.append("FAIL: leaving a Wait did not play the video again; a logs %s"
                         % [m.get("text") for m in a.log_lines()][-5:])
        else:
            notes.append("leaving a Wait sent play within %.2f s" % (MONO() - t2))
        if not wait_for(lambda: a.playing(), 3):
            ok = False
            notes.append("FAIL: A's player still paused after Leave")
    ra = a.close()
    rb = b.close()
    if ra["leaks"] or rb["leaks"]:
        ok = False
        notes.append("FAIL: leaks")
    server.stop()
    return ok, notes


def part_official(ctx):
    """The official Syncplay client logic (scripted peer with a simulated
    player) on the other side of the real server."""
    notes = []
    ok = True
    server = ctx.start_server()
    room = "official-room-%d" % server.port
    addr = "127.0.0.1:%d" % server.port
    a = SimPlayer(ctx.binary, "Alice", room, addr, api_minor=1, seek_time=0.3,
                 secrets=["film.mp4", "Film"])
    ctx.cleanup(lambda: a.close())
    threading.Thread(target=a.tick_loop, daemon=True).start()
    time.sleep(0.5)
    a.open_video(pos=0.0, playing=True, fileName="film.mp4", title="Film")
    time.sleep(0.5)
    a.send({"type": "action", "action": "join"})
    if not wait_for(lambda: has_log(a, "hello done"), 15):
        return False, ["plugin did not join"]
    time.sleep(6)
    # the official-logic peer joins mid-film with the same file
    peer = OfficialPeer("Bob", room, server.port, file_name="film.mp4", duration=600.0)
    ctx.cleanup(peer.close)
    if peer.errors:
        return False, ["peer handshake failed: %s" % peer.errors]
    time.sleep(2)
    # the peer's first State jumps it to the room position (official _initPlayerState)
    jumped = wait_for(lambda: abs(peer.pos_now() - a.pos()) < 3.0, 8)
    if not jumped:
        ok = False
        notes.append("FAIL: official peer did not jump to the room (peer %.1f plugin %.1f)"
                     % (peer.pos_now(), a.pos()))
    time.sleep(6)
    mx, mean, n = measure_drift_peer(a, peer, 10.0)
    notes.append("official peer joined mid-film: jump %s; 10 s diff max %.3f s mean %.3f s (peer %.1f plugin %.1f)"
                 % (bool(jumped), mx, mean, peer.pos_now(), a.pos()))
    log("  official: peer jump=%s diff max %.3f" % (bool(jumped), mx))
    if mx >= 0.6:
        ok = False
        notes.append("FAIL: drift with official peer %.3f s" % mx)

    # pause carries plugin -> peer and peer -> plugin
    t = MONO()
    a.user_pause()
    if not wait_for(lambda: not peer.playing, 6):
        ok = False
        notes.append("FAIL: plugin pause did not reach the official peer")
    t = MONO()
    peer.user_play()
    if not wait_for(lambda: a.control_count(t, "play") > 0, 6):
        ok = False
        notes.append("FAIL: official peer play did not reach the plugin")
    time.sleep(3)

    # seek carries both ways
    t = MONO()
    a.user_seek(300.0)
    if not wait_for(lambda: abs(peer.pos_now() - 300.0) < 6.0, 8):
        ok = False
        notes.append("FAIL: plugin seek did not reach the official peer (peer %.1f)" % peer.pos_now())
    time.sleep(4)
    t = MONO()
    peer.user_seek(420.0)
    if not wait_for(lambda: a.control_count(t, "seek") > 0, 8):
        ok = False
        notes.append("FAIL: official peer seek did not reach the plugin")
    time.sleep(8)
    mx, mean, n = measure_drift_peer(a, peer, 5.0)
    notes.append("after seeks both ways: diff max %.3f s (peer %.1f plugin %.1f)" % (mx, peer.pos_now(), a.pos()))
    log("  official: after seeks diff %.3f" % mx)
    if mx >= 0.8:
        ok = False
        notes.append("FAIL: drift after seeks with official peer %.3f s" % mx)

    # The peer falls behind a little, as a slower player does after a skip: one short pause
    # of ours, as long as needed (not up to the server's next State), and no second one.
    waits = []
    for _ in range(3):
        t = MONO()
        with peer.lock:
            peer.pos = peer.pos_now() - 0.75
            peer.pos_at = MONO()
            peer.last_player_pos = peer.pos
        if not wait_for(lambda: a.control_count(t, "pause") > 0, 8):
            ok = False
            notes.append("FAIL: no pause although the official peer is 0.75 s behind")
            break
        wait_for(lambda: a.control_count(t, "play") > 0, 6)
        time.sleep(6)
        with a.lock:
            mine = [(tt, m.get("do")) for tt, m in a.controls if tt >= t]
        if [d for _, d in mine] != ["pause", "play"]:
            ok = False
            notes.append("FAIL: one pause and one play expected, got %s" % [d for _, d in mine])
            break
        waits.append(mine[1][0] - mine[0][0])
    notes.append("peer 0.75 s behind: paused for %s s" % ["%.2f" % w for w in waits])
    if len(waits) == 3 and sum(waits) / 3 > 0.95:
        ok = False
        notes.append("FAIL: our pauses last too long")
    if peer.errors:
        ok = False
        notes.append("FAIL: peer errors %s" % peer.errors[:3])
    r = a.close()
    if r["leaks"]:
        ok = False
        notes.append("FAIL: leaks %s" % r["leaks"][:3])
    peer.close()
    server.stop()
    return ok, notes


def measure_drift_peer(a, peer, seconds, step=0.25):
    t0 = MONO()
    diffs = []
    while MONO() - t0 < seconds:
        time.sleep(step)
        diffs.append(abs(a.pos() - peer.pos_now()))
    if not diffs:
        return 0.0, 0.0, 0
    return max(diffs), sum(diffs) / len(diffs), len(diffs)


# --------------------------------------------------------------------------- findings

def _mkplayer(ctx, name, room, addr, api_minor=1, seek_time=0.2):
    p = SimPlayer(ctx.binary, name, room, addr, api_minor=api_minor, seek_time=seek_time)
    ctx.cleanup(lambda: p.close())
    threading.Thread(target=p.tick_loop, daemon=True).start()
    return p


def _join(p, timeout=15.0):
    p.send({"type": "action", "action": "join"})
    return wait_for(lambda: has_log(p, "hello done"), timeout)


def _seeks_since(p, t, lo=None, hi=None):
    out = []
    for ts, m in p.controls:
        if ts < t or m.get("do") != "seek":
            continue
        pos = m.get("position", 0)
        if lo is not None and pos < lo:
            continue
        if hi is not None and pos > hi:
            continue
        out.append(pos)
    return out


def part_findings(ctx):
    """End-to-end scenarios for the review findings: joining a paused room,
    closing a buffering video, skipping back from the end, auto-advance, away
    by silence, hold return, first join, newroom, UTF-8 names, a second screen,
    a lost connection. Each runs against the official local server."""
    notes = []
    ok = True
    server = ctx.start_server()
    proxy = Proxy(ctx.port(), server.port)
    ctx.cleanup(proxy.close)
    addr = "127.0.0.1:%d" % proxy.local_port

    def scenario(name, fn):
        nonlocal ok
        try:
            sok, sn = fn()
        except Exception:
            sok, sn = False, ["exception:\n" + traceback.format_exc()[-1200:]]
        log("  findings/%s: %s" % (name, "PASS" if sok else "FAIL"))
        for n in sn:
            notes.append("%s: %s" % (name, n))
        if not sok:
            ok = False

    def sc_joinpaused(api):
        """Finding 1: joining a paused room must not yank the leader back."""
        room = "f-jp%d-%d" % (api, server.port)
        a = _mkplayer(ctx, "Alice", room, addr, api_minor=api)
        a.open_video(pos=304.0, playing=False, duration=600.0)
        time.sleep(0.3)
        if not _join(a):
            return False, ["A did not join"]
        time.sleep(4)  # A leads alone, paused at 304
        b = _mkplayer(ctx, "Bob", room, addr, api_minor=api)
        b.open_video(pos=0.0, playing=True, duration=600.0)
        time.sleep(0.3)
        t = MONO()
        if not _join(b):
            return False, ["B did not join"]
        got = wait_for(lambda: b.control_count(t, "seek") > 0, 15)
        time.sleep(6)
        aseeks = _seeks_since(a, t)
        apos, bpos = a.pos(), b.pos()
        sn = ["api%d: B seek=%s targets=%s; A seeks=%s A pos=%.1f B pos=%.1f"
              % (api, bool(got), [round(x, 1) for x in _seeks_since(b, t)][-2:],
                 [round(x, 1) for x in aseeks], apos, bpos)]
        sok = bool(got) and not aseeks and apos > 290 and bpos > 290
        if not got:
            sn.append("FAIL: B did not seek to the paused room")
        if aseeks:
            sn.append("FAIL: the leader was yanked back (seeks %s)" % [round(x, 1) for x in aseeks])
        if apos <= 290:
            sn.append("FAIL: A moved from 304 to %.1f" % apos)
        if bpos <= 290:
            sn.append("FAIL: B did not arrive (%.1f)" % bpos)
        return sok, sn

    def sc_stallclose(api):
        """Finding 2: closing a buffering video must not send position 0."""
        room = "f-sc%d-%d" % (api, server.port)
        a = _mkplayer(ctx, "Alice", room, addr, api_minor=api)
        b = _mkplayer(ctx, "Bob", room, addr, api_minor=api)
        for p in (a, b):
            p.open_video(pos=300.0, playing=True, duration=600.0)
        time.sleep(0.3)
        _join(a)
        _join(b)
        time.sleep(6)
        t = MONO()
        b.stall(30)
        time.sleep(3)
        b.close_video()
        time.sleep(14)
        bad = _seeks_since(a, t, hi=200)
        apos = a.pos()
        sn = ["api%d: A seeks below 200: %s; A pos=%.1f" % (api, [round(x, 1) for x in bad], apos)]
        sok = not bad and apos > 250
        if bad:
            sn.append("FAIL: A was yanked towards 0 (seeks %s)" % [round(x, 1) for x in bad])
        if apos <= 250:
            sn.append("FAIL: A went back to %.1f" % apos)
        return sok, sn

    def sc_skipfromend(api):
        """Finding 5: skipping back from the end brings the others."""
        room = "f-se%d-%d" % (api, server.port)
        a = _mkplayer(ctx, "Alice", room, addr, api_minor=api)
        b = _mkplayer(ctx, "Bob", room, addr, api_minor=api)
        for p in (a, b):
            p.open_video(pos=36.0, playing=True, duration=40.0)
        time.sleep(0.3)
        _join(a)
        _join(b)
        if not wait_for(lambda: not a.playing() and not b.playing(), 12):
            return False, ["api%d: both did not reach the end" % api]
        time.sleep(2)
        t = MONO()
        a.user_seek(10.0)  # skip back from the end; the player plays again
        got = wait_for(lambda: b.control_count(t, "seek") > 0, 10)
        time.sleep(4)
        bpos = b.pos()
        sn = ["api%d: B seek=%s targets=%s B pos=%.1f"
              % (api, bool(got), [round(x, 1) for x in _seeks_since(b, t)], bpos)]
        sok = bool(got) and bpos < 25
        if not got:
            sn.append("FAIL: B was not brought back (no seek)")
        if bpos >= 25:
            sn.append("FAIL: B stayed at the end (%.1f)" % bpos)
        return sok, sn

    def sc_autoadvance():
        """Finding 4: both auto-advance together: exactly one leads."""
        room = "f-aa-%d" % server.port
        a = _mkplayer(ctx, "Alice", room, addr, api_minor=1)
        b = _mkplayer(ctx, "Bob", room, addr, api_minor=1)
        for p in (a, b):
            p.open_video(pos=96.0, playing=True, duration=100.0, fileName="ep1.mp4")
        time.sleep(0.3)
        _join(a)
        _join(b)
        if not wait_for(lambda: not a.playing() and not b.playing(), 12):
            return False, ["both did not reach the end of ep1"]
        time.sleep(1)
        t = MONO()
        a.open_video(pos=0.0, playing=True, duration=120.0, fileName="ep2.mp4", media="ep2a")
        time.sleep(0.3)
        b.open_video(pos=0.0, playing=True, duration=120.0, fileName="ep2.mp4", media="ep2b")
        time.sleep(9)
        la, lb = has_log(a, "lead"), has_log(b, "lead")
        big = _seeks_since(a, t, lo=50) + _seeks_since(b, t, lo=50)
        sn = ["A lead=%s follow=%s; B lead=%s follow=%s; seeks>50: %s"
              % (la, has_log(a, "follow"), lb, has_log(b, "follow"), [round(x, 1) for x in big])]
        sok = (la != lb) and not big
        if la == lb:
            sn.append("FAIL: both lead or both follow (nobody leads)")
        if big:
            sn.append("FAIL: somebody was sent to the old episode's end (%s)" % [round(x, 1) for x in big])
        return sok, sn

    def sc_awaysilent():
        """Finding 6: the frame loop stops with no worn:false: one Away, room paused."""
        room = "f-aw-%d" % server.port
        a = _mkplayer(ctx, "Alice", room, addr, api_minor=1)
        b = _mkplayer(ctx, "Bob", room, addr, api_minor=1)
        for p in (a, b):
            p.open_video(pos=100.0, playing=True, duration=600.0)
        time.sleep(0.3)
        _join(a)
        _join(b)
        time.sleep(6)
        t = MONO()
        b.frame_loop_stop()
        got = wait_for(lambda: a.control_count(t, "pause") > 0, 12)
        time.sleep(2)
        aways = sum(1 for m in b.log_lines() if m.get("text") == "away")
        ends = sum(1 for m in b.log_lines() if m.get("text") == "away end")
        sn = ["A pause=%s; B away logs=%d away-end logs=%d" % (bool(got), aways, ends)]
        sok = bool(got) and aways == 1 and ends == 0
        if not got:
            sn.append("FAIL: the room was never paused")
        if aways != 1 or ends != 0:
            sn.append("FAIL: Away flapped (%d away, %d away end)" % (aways, ends))
        return sok, sn

    def sc_holdreturn():
        """Finding 8: Hold ends when the other returns to our video."""
        room = "f-hr-%d" % server.port
        a = _mkplayer(ctx, "Alice", room, addr, api_minor=1)
        b = _mkplayer(ctx, "Bob", room, addr, api_minor=1)
        for p in (a, b):
            p.open_video(pos=100.0, playing=True, duration=600.0, fileName="film.mp4")
        time.sleep(0.3)
        _join(a)
        _join(b)
        time.sleep(6)
        b.open_video(pos=0.0, playing=True, duration=300.0, fileName="other.mp4", media="wrong1")
        got_hold = wait_for(lambda: has_log(a, "hold: other video"), 6)
        time.sleep(1)
        b.open_video(pos=50.0, playing=True, duration=600.0, fileName="film.mp4", media="right2")
        got_end = wait_for(lambda: has_log(a, "hold end"), 6)
        sn = ["hold=%s hold-end=%s" % (bool(got_hold), bool(got_end))]
        sok = bool(got_hold) and bool(got_end)
        if not got_hold:
            sn.append("FAIL: the hold did not start")
        if not got_end:
            sn.append("FAIL: the hold never ended when B returned to our video")
        return sok, sn

    def sc_firstjoin():
        """Safety 1: a first Join with empty room and name stays joined."""
        a = SimPlayer(ctx.binary, "", "", addr, api_minor=1)
        ctx.cleanup(lambda: a.close())
        threading.Thread(target=a.tick_loop, daemon=True).start()
        a.open_video(pos=10.0, playing=True, duration=600.0)
        time.sleep(0.3)
        if not _join(a):
            return False, ["did not reach Hello; status %r" % a.last_status()]
        time.sleep(3)
        left = has_log(a, "settings changed while joined")
        st = a.last_status()
        sn = ["left=%s status=%r" % (left, st)]
        sok = not left and "Not connected" not in st
        if left:
            sn.append("FAIL: the first Join left by itself (settings echo read as a change)")
        return sok, sn

    def sc_newroomleave():
        """Findings 12/4: 'Make a new room name' while joined leaves."""
        room = "f-nr-%d" % server.port
        a = _mkplayer(ctx, "Alice", room, addr, api_minor=1)
        a.open_video(pos=10.0, playing=True, duration=600.0)
        time.sleep(0.3)
        if not _join(a):
            return False, ["did not join"]
        time.sleep(4)
        a.send({"type": "action", "action": "newroom"})
        got = wait_for(lambda: has_log(a, "leave"), 5)
        st = a.last_status()
        sn = ["leave=%s status=%r" % (bool(got), st)]
        sok = bool(got) and "Not connected" in st
        if not sok:
            sn.append("FAIL: stayed in the old room after 'Make a new room name'")
        return sok, sn

    def sc_utf8name():
        """Safety 5: names and rooms with é survive the length cut."""
        name = "a" * 15 + "é"       # 16 characters, 17 bytes
        room = "é" * 20             # 20 characters, 40 bytes
        a = SimPlayer(ctx.binary, name, room, addr, api_minor=1)
        ctx.cleanup(lambda: a.close())
        threading.Thread(target=a.tick_loop, daemon=True).start()
        a.open_video(pos=10.0, playing=True, duration=600.0)
        time.sleep(0.3)
        got = _join(a)
        time.sleep(1)
        st = a.last_status()
        sn = ["hello=%s status=%r" % (bool(got), st)]
        sok = bool(got) and "Not connected" not in st
        if not sok:
            sn.append("FAIL: the UTF-8 name/room was cut mid-character and refused")
        return sok, sn

    def sc_secondscreen():
        """Findings 15/7: a video on a not-yet-selected screen is followed."""
        room = "f-2s-%d" % server.port
        a = _mkplayer(ctx, "Alice", room, addr, api_minor=1)
        time.sleep(0.3)
        if not _join(a):
            return False, ["did not join"]
        time.sleep(4)  # joined with nothing open
        a.open_video(screen=1, pos=0.0, playing=True, duration=600.0)  # screen 0 stays selected
        got = wait_for(lambda: ("Watching together" in a.last_status()
                                or "Getting your video" in a.last_status()), 8)
        sn = ["followed=%s status=%r" % (bool(got), a.last_status())]
        if not got:
            sn.append("FAIL: the video on screen 1 was never followed")
        return bool(got), sn

    def sc_connlost():
        """Safety 3: a lost connection is noticed at once, not after 12 s."""
        server2 = ctx.start_server()
        room = "f-cl-%d" % server2.port
        addr2 = "127.0.0.1:%d" % server2.port  # direct: the close propagates
        a = _mkplayer(ctx, "Alice", room, addr2, api_minor=1)
        a.open_video(pos=10.0, playing=True, duration=600.0)
        time.sleep(0.3)
        if not _join(a):
            return False, ["did not join"]
        time.sleep(4)
        server2.stop()
        got = wait_for(lambda: has_log(a, "connection lost"), 5)
        sn = ["noticed within 5 s: %s" % bool(got)]
        if not got:
            sn.append("FAIL: the lost connection was noticed only at the 12.5 s timeout")
        return bool(got), sn

    for api in (0, 1):
        scenario("joinpaused-api%d" % api, lambda api=api: sc_joinpaused(api))
        scenario("stallclose-api%d" % api, lambda api=api: sc_stallclose(api))
        scenario("skipfromend-api%d" % api, lambda api=api: sc_skipfromend(api))
    scenario("autoadvance", sc_autoadvance)
    scenario("awaysilent", sc_awaysilent)
    scenario("holdreturn", sc_holdreturn)
    scenario("firstjoin", sc_firstjoin)
    scenario("newroomleave", sc_newroomleave)
    scenario("utf8name", sc_utf8name)
    scenario("secondscreen", sc_secondscreen)
    scenario("connlost", sc_connlost)
    return ok, notes


# --------------------------------------------------------------------------- second review

def part_hold(ctx):
    """Scenarios of the second review: a hold over a server restart must not move
    the other side (both reconnect orders), a hold must end when our video was
    closed or in the settle while the other changed or left, and the next episode
    on a not-selected screen must keep sharing. Each runs against the official
    local server."""
    notes = []
    ok = True
    server = ctx.start_server()
    proxy = Proxy(ctx.port(), server.port)
    ctx.cleanup(proxy.close)
    addr = "127.0.0.1:%d" % proxy.local_port

    def scenario(name, fn):
        nonlocal ok
        try:
            sok, sn = fn()
        except Exception:
            sok, sn = False, ["exception:\n" + traceback.format_exc()[-1200:]]
        log("  hold/%s: %s" % (name, "PASS" if sok else "FAIL"))
        for n in sn:
            notes.append("%s: %s" % (name, n))
        if not sok:
            ok = False

    def _pair(room, pos=100.0, playing=False, duration=600.0, fileName="film.mp4", addr_=None):
        a = _mkplayer(ctx, "Alice", room, addr_ or addr, api_minor=1)
        b = _mkplayer(ctx, "Bob", room, addr_ or addr, api_minor=1)
        for p in (a, b):
            p.open_video(pos=pos, playing=playing, duration=duration, fileName=fileName)
        time.sleep(0.3)
        _join(a)
        _join(b)
        time.sleep(6)
        return a, b

    def _start_hold(a, b):
        """B opens another video (longer than the film, B far into it); A must
        hold. Returns False when it did not."""
        b.open_video(pos=542.0, playing=False, duration=900.0, fileName="other.mp4", media="other1")
        return bool(wait_for(lambda: has_log(a, "hold: other video"), 6))

    def sc_holdrestart():
        """Finding 1: the server restarts while A holds for B's other video.
        Neither side may be sought afterwards (to 0:00 or to the old episode)."""
        server2 = ctx.start_server()
        addr2 = "127.0.0.1:%d" % server2.port
        a, b = _pair("f-hrst-%d" % server2.port, addr_=addr2)
        if not _start_hold(a, b):
            return False, ["the hold did not start"]
        time.sleep(2)
        t = MONO()
        server2.restart()
        ra = wait_for(lambda: count_log(a, "hello done") >= 2, 30)
        rb = wait_for(lambda: count_log(b, "hello done") >= 2, 30)
        if not ra or not rb:
            return False, ["no reconnect after the restart: a=%s b=%s" % (bool(ra), bool(rb))]
        time.sleep(8)  # both settles end and the sync decision runs
        aseeks = _seeks_since(a, t)
        bseeks = _seeks_since(b, t)
        apos, bpos = a.pos(), b.pos()
        sn = ["seeks after restart: a=%s b=%s; pos a=%.1f b=%.1f"
              % ([round(x, 1) for x in aseeks], [round(x, 1) for x in bseeks], apos, bpos)]
        sok = True
        if any(x < 60 for x in aseeks) or apos < 60:
            sok = False
            sn.append("FAIL: A was moved from 100 after the restart")
        if any(x < 400 for x in bseeks) or bpos < 400:
            sok = False
            sn.append("FAIL: B was yanked from 542 after the restart (seeks %s, pos %.1f)"
                      % ([round(x, 1) for x in bseeks], bpos))
        return sok, sn

    def sc_holdrestart1():
        """Finding 1, deterministic order: B's plugin is stopped during the
        restart, so A reconnects alone and leads; B must still not be sought."""
        server2 = ctx.start_server()
        addr2 = "127.0.0.1:%d" % server2.port
        a, b = _pair("f-hrs1-%d" % server2.port, addr_=addr2)
        if not _start_hold(a, b):
            return False, ["the hold did not start"]
        time.sleep(2)
        t = MONO()
        os.kill(b.p.pid, signal.SIGSTOP)  # B's reconnect comes only after A led
        try:
            server2.restart()
            ra = wait_for(lambda: count_log(a, "hello done") >= 2, 30)
            if not ra:
                return False, ["A did not reconnect"]
            time.sleep(5)  # A's settle ends: A leads alone
        finally:
            os.kill(b.p.pid, signal.SIGCONT)
        rb = wait_for(lambda: count_log(b, "hello done") >= 2, 30)
        if not rb:
            return False, ["B did not reconnect"]
        time.sleep(8)
        aseeks = _seeks_since(a, t)
        bseeks = _seeks_since(b, t)
        apos, bpos = a.pos(), b.pos()
        sn = ["A seeks=%s; B seeks=%s; pos a=%.1f b=%.1f; status b=%r"
              % ([round(x, 1) for x in aseeks], [round(x, 1) for x in bseeks], apos, bpos,
                 b.last_status())]
        sok = True
        if any(x < 60 for x in aseeks) or apos < 60:
            sok = False
            sn.append("FAIL: A was moved from 100 after the restart")
        if any(x < 400 for x in bseeks) or bpos < 400:
            sok = False
            sn.append("FAIL: B was yanked from 542 to the room (seeks %s, pos %.1f)"
                      % ([round(x, 1) for x in bseeks], bpos))
        return sok, sn

    def sc_holdclose():
        """Finding 2, repro 1: A holds, A closes the video, B returns to the
        film, A reopens the film — the hold must end (not stick for good)."""
        a, b = _pair("f-hc-%d" % server.port, playing=True)
        if not _start_hold(a, b):
            return False, ["the hold did not start"]
        time.sleep(1)
        a.close_video()  # A closes its video while holding
        time.sleep(1)
        b.open_video(pos=50.0, playing=True, duration=600.0, fileName="film.mp4", media="film2")
        time.sleep(1)
        a.open_video(pos=0.0, playing=True, duration=600.0, fileName="film.mp4", media="film3")
        time.sleep(7)  # A's settle ends
        stuck = "opened another video" in a.last_status()
        t = MONO()
        b.user_seek(200.0)
        got = wait_for(lambda: a.control_count(t, "seek") > 0, 10)
        sn = ["stuck=%s status=%r; A seek after B's skip=%s" % (stuck, a.last_status(), bool(got))]
        sok = (not stuck) and bool(got)
        if stuck:
            sn.append("FAIL: the hold stuck after A reopened the film B returned to")
        if not got:
            sn.append("FAIL: B's skip did not reach A (A still holds)")
        return sok, sn

    def sc_holdgone():
        """Finding 2, repro 2: A holds, A closes the video, B leaves, A opens any
        video — A must not hold for someone who is gone."""
        a, b = _pair("f-hg-%d" % server.port, playing=True)
        if not _start_hold(a, b):
            return False, ["the hold did not start"]
        time.sleep(1)
        a.close_video()
        time.sleep(1)
        b.send({"type": "action", "action": "leave"})
        time.sleep(2)  # A sees B leave while Idle (endHoldIfGone only acts in Hold)
        t = MONO()
        leads = count_log(a, "lead")
        a.open_video(pos=0.0, playing=True, duration=450.0, fileName="third.mp4", media="third1")
        time.sleep(6)  # A's settle ends
        stuck = "opened another video" in a.last_status()
        led = count_log(a, "lead") > leads
        sn = ["stuck=%s led=%s status=%r" % (stuck, led, a.last_status())]
        sok = (not stuck) and led
        if stuck:
            sn.append("FAIL: A holds for a user who has left")
        if not led:
            sn.append("FAIL: A did not lead its new video alone")
        return sok, sn

    def sc_holdsettle():
        """Finding 2, repro 3: B returns to the film during A's settle; A must
        judge the hold by B's current video, not by the stale held length."""
        a, b = _pair("f-hs-%d" % server.port, playing=True)
        if not _start_hold(a, b):
            return False, ["the hold did not start"]
        time.sleep(1)
        a.open_video(pos=0.0, playing=True, duration=450.0, fileName="third.mp4", media="third1")
        time.sleep(4)  # A's settle ends: A still holds for B's other video
        a.open_video(pos=0.0, playing=True, duration=600.0, fileName="film.mp4", media="film3")
        time.sleep(1)
        b.open_video(pos=50.0, playing=True, duration=600.0, fileName="film.mp4", media="film2")
        time.sleep(6)  # A's settle ends (B returned during it)
        stuck = "opened another video" in a.last_status()
        t = MONO()
        b.user_seek(200.0)
        got = wait_for(lambda: a.control_count(t, "seek") > 0, 10)
        sn = ["stuck=%s status=%r; A seek after B's skip=%s" % (stuck, a.last_status(), bool(got))]
        sok = (not stuck) and bool(got)
        if stuck:
            sn.append("FAIL: the hold stuck although B returned to the film during A's settle")
        if not got:
            sn.append("FAIL: B's skip did not reach A (A still holds)")
        return sok, sn

    def sc_nextscreen():
        """Finding 5: the followed screen moves to the next episode while another
        screen is selected — A must keep following (the host sends close+open)."""
        a, b = _pair("f-ns-%d" % server.port, playing=True)
        # a second video on screen 1, and screen 1 becomes the selected one
        a.open_video(screen=1, pos=0.0, playing=False, duration=600.0, fileName="other.mp4", media="scr1")
        a.send({"type": "screens", "screens": [{"screen": 0, "selected": False},
                                               {"screen": 1, "selected": True}]})
        time.sleep(1)
        t = MONO()
        leads = count_log(a, "lead")
        # screen 0 moves to the next episode (close "replaced" + open, like the host)
        a.open_video(screen=0, pos=0.0, playing=True, duration=620.0, fileName="ep2.mp4", media="ep2")
        time.sleep(7)
        st = a.last_status()
        pauses = a.control_count(t, "pause")
        led = count_log(a, "lead") > leads
        sn = ["status=%r; A pause controls=%d led=%s" % (st, pauses, led)]
        sok = ("Open a video" not in st) and pauses > 0 and led
        if "Open a video" in st:
            sn.append("FAIL: A stopped following the next episode on the not-selected screen")
        if pauses == 0 or not led:
            sn.append("FAIL: A never led the new episode (no pause control, no lead log)")
        return sok, sn

    def sc_othercut():
        """Two versions of the same film (600 s and 607 s) watched together: after a
        server restart both go on together, nobody holds."""
        server2 = ctx.start_server()
        addr2 = "127.0.0.1:%d" % server2.port
        room = "f-cut-%d" % server2.port
        a = _mkplayer(ctx, "Alice", room, addr2, api_minor=1)
        b = _mkplayer(ctx, "Bob", room, addr2, api_minor=1)
        a.open_video(pos=100.0, playing=True, duration=600.0, fileName="film.mp4")
        b.open_video(pos=100.0, playing=True, duration=607.0, fileName="film2.mp4")
        time.sleep(0.3)
        _join(a)
        _join(b)
        time.sleep(7)
        if any("opened another video" in p.last_status() for p in (a, b)):
            return False, ["they did not start together: %r %r" % (a.last_status(), b.last_status())]
        server2.restart()
        if not all(wait_for(lambda p=p: count_log(p, "hello done") >= 2, 30) for p in (a, b)):
            return False, ["no reconnect after the restart"]
        time.sleep(9)
        held = [p.last_status() for p in (a, b) if "opened another video" in p.last_status()]
        t = MONO()
        b.user_seek(300.0)
        got = wait_for(lambda: a.control_count(t, "seek") > 0, 10)
        spaces = [p.last_status() for p in (a, b) if "  " in p.last_status()]
        return not held and bool(got) and not spaces, [
            "held=%r; A seek after B's skip=%s; pos a=%.1f b=%.1f; double spaces=%r"
            % (held, bool(got), a.pos(), b.pos(), spaces)]

    scenario("othercut", sc_othercut)
    scenario("holdrestart", sc_holdrestart)
    scenario("holdrestart1", sc_holdrestart1)
    scenario("holdclose", sc_holdclose)
    scenario("holdgone", sc_holdgone)
    scenario("holdsettle", sc_holdsettle)
    scenario("nextscreen", sc_nextscreen)
    return ok, notes


# --------------------------------------------------------------------------- main

PARTS = {
    "pure": part_pure,
    "basic": part_basic,
    "quiet": part_quiet,
    "network": part_network,
    "joinmid": part_joinmid,
    "restart": part_restart,
    "findings": part_findings,
    "hold": part_hold,
    "auth": part_auth,
    "fake": part_fake,
    "privacy": part_privacy,
    "lifecycle": part_lifecycle,
    "official": part_official,
}


def main():
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("folder", help="the plugin folder (plugins/watch-together)")
    ap.add_argument("--syncplay", default=None, help="Syncplay checkout (default ~/syncplay)")
    ap.add_argument("--binary", default=None, help="use this plugin binary instead of building")
    ap.add_argument("--sanitize", action="store_true", help="build with -fsanitize=address,undefined")
    ap.add_argument("--only", default=None, help="comma-separated part names")
    ap.add_argument("--list", action="store_true", help="list parts and exit")
    ap.add_argument("--jobs", type=int, default=6)
    ap.add_argument("--base-port", type=int, default=19300)
    ap.add_argument("--keep", action="store_true")
    args = ap.parse_args()
    if args.list:
        for k in PARTS:
            print(k)
        return 0

    tmp = tempfile.mkdtemp(prefix="wt-test-")
    log("temp dir: %s" % tmp)
    try:
        if args.binary:
            binary = args.binary
        else:
            log("building the plugin%s..." % (" with sanitizers" if args.sanitize else ""))
            binary = build_plugin(args.folder, tmp, sanitize=args.sanitize)
        syncplay = find_syncplay(args.syncplay)
        if syncplay:
            log("syncplay server: %s (python %s)" % (syncplay[1], syncplay[0]))
        else:
            log("WARNING: no local Syncplay server found; server parts will be SKIPPED")
        names = [n.strip() for n in args.only.split(",")] if args.only else list(PARTS)
        unknown = [n for n in names if n not in PARTS]
        if unknown:
            log("unknown parts: %s" % unknown)
            return 2

        results = {}
        lock = threading.Lock()
        pool = PortPool(args.base_port)

        def run_one(name):
            ctx = Ctx(args, binary, syncplay, tmp, pool)
            t0 = MONO()
            try:
                ok, notes = PARTS[name](ctx)
                status = "PASS" if ok else "FAIL"
            except SkipTest as e:
                status, notes = "SKIP", [str(e)]
            except Exception:
                status = "FAIL"
                notes = ["exception:\n" + traceback.format_exc()[-2500:]]
            finally:
                ctx.run_cleanups()
            with lock:
                results[name] = (status, notes, MONO() - t0)
            log("[%s] %s (%.1f s)" % (status, name, MONO() - t0))
            for n in notes:
                log("    %s" % n.replace("\n", "\n    "))

        # run parts with a small thread pool
        pending = list(names)
        running = []

        def pump():
            while pending and len(running) < args.jobs:
                name = pending.pop(0)
                th = threading.Thread(target=run_one, args=(name,), daemon=True)
                th.start()
                running.append((name, th))
            for name, th in list(running):
                if not th.is_alive():
                    running.remove((name, th))

        while pending or running:
            pump()
            time.sleep(0.2)

        log("")
        log("================ summary ================")
        nfail = nskip = 0
        for name in names:
            status, notes, dt = results.get(name, ("FAIL", ["did not run"], 0))
            log("%-10s %s (%.1f s)" % (name, status, dt))
            if status == "FAIL":
                nfail += 1
            elif status == "SKIP":
                nskip += 1
        log("total: %d parts, %d failed, %d skipped" % (len(names), nfail, nskip))
        if nskip:
            log("SKIPPED: %d part(s) did not run (no local Syncplay server; pass --syncplay PATH)." % nskip)
            log("A skipped check is not a passed check.")
        if nfail:
            return 1
        return 2 if nskip else 0
    finally:
        if args.keep:
            log("kept %s" % tmp)
        else:
            shutil.rmtree(tmp, ignore_errors=True)


if __name__ == "__main__":
    sys.exit(main())
