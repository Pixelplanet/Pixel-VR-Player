#!/usr/bin/env python3
"""The sample films, photos and covers for the pictures of the GitHub page (tools/page_pictures.sh).

Everything is computed here from fixed seeds: landscapes are height maps looked at ray by ray, the city, the
planet, the airship and the living room are drawn the same way. Nothing is downloaded, nothing shows a real
place, person, film or record. Titles, artists and file names are made up.

    page_content.py <folder> [name ...]      draws all (or the named ones) into <folder> (some minutes)
    page_content.py --jpeg <from> <to>       the rendered pictures (.ppm) as JPEG, below 350 KB each
"""

import math
import os
import sys
from concurrent.futures import ProcessPoolExecutor
from functools import partial

import numpy as np
from PIL import Image, ImageDraw, ImageFilter, ImageFont

F = np.float32
HERE = os.path.dirname(os.path.abspath(__file__))
FONTS = os.path.join(HERE, "..", "assets", "fonts")


# ---------------------------------------------------------------------------------------------------------------
# Noise
# ---------------------------------------------------------------------------------------------------------------
class Noise:
    """Smooth value noise on a repeating 256 x 256 lattice, with its derivatives."""

    def __init__(self, seed):
        self.t = np.random.default_rng(seed).random((256, 256), dtype=F)

    def grad(self, x, y):
        xf, yf = np.floor(x), np.floor(y)
        xi, yi = xf.astype(np.int32) & 255, yf.astype(np.int32) & 255
        fx, fy = (x - xf).astype(F), (y - yf).astype(F)
        x1, y1 = (xi + 1) & 255, (yi + 1) & 255
        a, b, c, d = self.t[yi, xi], self.t[yi, x1], self.t[y1, xi], self.t[y1, x1]
        ux, uy = fx * fx * fx * (fx * (fx * 6 - 15) + 10), fy * fy * fy * (fy * (fy * 6 - 15) + 10)
        dx, dy = 30 * fx * fx * (fx * (fx - 2) + 1), 30 * fy * fy * (fy * (fy - 2) + 1)
        k = a - b - c + d
        return a + (b - a) * ux + (c - a) * uy + k * ux * uy, dx * ((b - a) + k * uy), dy * ((c - a) + k * ux)

    def __call__(self, x, y):
        return self.grad(x, y)[0]


def fbm(n, x, y, octaves=6, gain=0.5, lac=2.03):
    """Layered noise, about 0..1."""
    s, a, t = np.zeros(np.broadcast(x, y).shape, F), 1.0, 0.0
    c, d = math.cos(0.6) * lac, math.sin(0.6) * lac
    for _ in range(octaves):
        s += a * n(x, y)
        t += a
        a *= gain
        x, y = c * x - d * y + 17.3, d * x + c * y + 9.1
    return s / t


def eroded(n, x, y, octaves=11, gain=0.5):
    """Mountains: layered noise whose detail fades on steep slopes, so valleys stay smooth and ridges sharp."""
    s, a = np.zeros(x.shape, F), 1.0
    dx, dy = np.zeros(x.shape, F), np.zeros(x.shape, F)
    for _ in range(octaves):
        v, gx, gy = n.grad(x, y)
        dx += gx
        dy += gy
        s += a * v / (1 + dx * dx + dy * dy)
        a *= gain
        x, y = 1.6 * x - 1.2 * y, 1.2 * x + 1.6 * y
    return s


def smooth(a, b, x):
    t = np.clip((x - a) / (b - a), 0, 1)
    return t * t * (3 - 2 * t)


def mix(a, b, t):
    t = np.asarray(t, F)
    if np.ndim(a) and np.shape(a)[-1:] == (3,) or np.ndim(b) and np.shape(b)[-1:] == (3,):
        if t.ndim and t.shape[-1:] != (3,) or t.ndim == 0:
            t = t[..., None]
    return a + (b - a) * t


def rgb(*c):
    return np.array(c, F)


def unit(*v):
    v = np.array(v, F)
    return v / np.linalg.norm(v)


def blur(a, r):
    """A soft blur of a float picture (three box passes)."""
    if r < 0.5:
        return a
    a = a.astype(F)
    n = max(1, int(round(r)))
    for axis in (0, 1):
        for _ in range(3):
            pad = [(0, 0)] * a.ndim
            pad[axis] = (n + 1, n)
            c = np.cumsum(np.pad(a, pad, mode="edge").astype(np.float64), axis=axis)
            k = 2 * n + 1
            hi = np.take(c, range(k, c.shape[axis]), axis=axis)
            lo = np.take(c, range(0, c.shape[axis] - k), axis=axis)
            a = ((hi - lo) / k).astype(F)
    return a


# ---------------------------------------------------------------------------------------------------------------
# From light to a picture
# ---------------------------------------------------------------------------------------------------------------
def film(x):
    """A film-like curve (linear light in, display values 0..1 out)."""
    x = np.maximum(x, 0) * 0.62
    return np.clip(x * (2.51 * x + 0.03) / (x * (2.43 * x + 0.59) + 0.14), 0, 1) ** (1 / 2.2)


def halve(a):
    h, w = a.shape[0] // 2 * 2, a.shape[1] // 2 * 2
    a = a[:h, :w]
    return (a[0::2, 0::2] + a[1::2, 0::2] + a[0::2, 1::2] + a[1::2, 1::2]) / 4


def bloom(light, amount=0.06, level=1.2):
    s = max(1, light.shape[1] // 480)
    small = light[: light.shape[0] // s * s, : light.shape[1] // s * s]
    small = small.reshape(small.shape[0] // s, s, small.shape[1] // s, s, 3).mean((1, 3))
    hot = np.minimum(np.maximum(small - level, 0), 30)
    g = blur(hot, 3) * 0.5 + blur(hot, 9) * 0.3 + blur(hot, 26) * 0.2
    g = np.stack([np.asarray(Image.fromarray(g[..., k]).resize((light.shape[1], light.shape[0]), Image.BICUBIC))
                  for k in range(3)], -1)
    return light + np.maximum(g, 0) * amount * 10


def grade(light, exposure=1.0, sat=1.1, vignette=0.25, grain=0.006, seed=1, glow=0.06, level=1.2):
    light = bloom(light * exposure, glow, level)
    h, w = light.shape[:2]
    if vignette:
        y, x = np.mgrid[0:h, 0:w].astype(F)
        r = np.hypot((x / w - 0.5) * 1.1, (y / h - 0.5) * 0.9)
        light = light * (1 - vignette * smooth(0.25, 0.8, r))[..., None]
    p = film(light)
    grey = (p * rgb(0.2126, 0.7152, 0.0722)).sum(-1, keepdims=True)
    p = grey + (p - grey) * sat
    if grain:
        p = p + np.random.default_rng(seed).normal(0, grain, (h, w, 1)).astype(F)
    return np.clip(p, 0, 1)


def to_image(p):
    return Image.fromarray((np.clip(p, 0, 1) * 255 + 0.5).astype(np.uint8), "RGB")


# ---------------------------------------------------------------------------------------------------------------
# Sky
# ---------------------------------------------------------------------------------------------------------------
class Sky:
    def __init__(self, sun, zenith, horizon, glow, sun_colour=(1, 0.8, 0.55), disc=40.0, clouds=0.5, cloud_lit=(1, 0.8, 0.6),
                 cloud_dark=(0.25, 0.25, 0.35), seed=5, stars=0.0, spread=6.0, scale=1.0, cirrus=0.0, disc_size=0.0009):
        self.sun, self.zenith, self.horizon, self.glow = unit(*sun), rgb(*zenith), rgb(*horizon), rgb(*glow)
        self.sun_colour, self.disc, self.clouds = rgb(*sun_colour), disc, clouds
        self.cloud_lit, self.cloud_dark = rgb(*cloud_lit), rgb(*cloud_dark)
        self.n, self.stars, self.spread, self.scale, self.cirrus = Noise(seed), stars, spread, scale, cirrus
        self.disc_size = disc_size

    def base(self, d):
        """The sky without clouds and without the sun's disc (also what haze takes its colour from)."""
        up = np.clip(d[..., 1], 0, 1)
        c = mix(self.horizon, self.zenith, 1 - np.exp(-up * 4.2))
        s = np.clip((d * self.sun).sum(-1), 0, 1)
        flat = np.exp(-up * 5.0)
        c = c + self.glow * (0.55 * s ** self.spread * (0.35 + 0.65 * flat) + 0.6 * s ** 60)[..., None]
        return c

    def __call__(self, d, disc=True):
        c = self.base(d)
        s = np.clip((d * self.sun).sum(-1), 0, 1)
        if disc and self.disc:
            c = c + self.sun_colour * (self.disc * smooth(1 - self.disc_size, 1 - self.disc_size * 0.75, s))[..., None]
        if self.stars:
            c = c + star_field(d) * self.stars
        if self.cirrus:
            t = 1 / (np.maximum(d[..., 1], 0) + 0.10)
            u, v = d[..., 0] * t * 0.7, d[..., 2] * t * 0.7
            w = self.n(u * 0.7 + 3, v * 0.7) * 1.5
            f = fbm(self.n, u * 0.6 + w, v * 3.4 + w * 0.5, 6, 0.55)
            a = smooth(0.50, 0.80, f) * self.cirrus * smooth(0.01, 0.16, d[..., 1])
            c = mix(c, self.cloud_lit * (0.75 + 0.8 * s[..., None] ** 8), a)
        if self.clouds > 0:
            t = 1 / (np.maximum(d[..., 1], 0) + 0.055)
            k = 0.62 * self.scale
            u, v = d[..., 0] * t * k + 40, d[..., 2] * t * k + 40
            w = fbm(self.n, u * 0.8 + 7, v * 0.8, 3) - 0.5
            f = fbm(self.n, u + w * 0.8, v + w * 0.8, 8, 0.52)
            # Lit where the cloud gets thinner towards the sun.
            step = 0.16
            g = fbm(self.n, u + w * 0.8 + self.sun[0] * step, v + w * 0.8 + self.sun[2] * step, 8, 0.52)
            lo = 0.72 - 0.42 * self.clouds
            a = smooth(lo, lo + 0.17, f) * smooth(0.0, 0.09, d[..., 1])
            thick = smooth(lo, lo + 0.34, f)
            lit = np.clip(0.55 + (f - g) * 5.0 - 0.45 * thick, 0, 1.4)
            col = mix(self.cloud_dark, self.cloud_lit, lit)
            col = col + self.sun_colour * (s ** 14 * (1 - thick) * 1.6 + s ** 90 * (1 - thick) * 4)[..., None]
            col = mix(col, self.base(d), 0.55 * np.exp(-np.maximum(d[..., 1], 0) * 9))  # far clouds sink into the haze
            c = mix(c, col, a * 0.96)
        return c


def star_field(d, seed=77, density=0.0016, cells=700):
    """Stars at fixed places of the sky, by direction."""
    a = np.arctan2(d[..., 0], -d[..., 2]) * cells / math.pi
    b = np.arcsin(np.clip(d[..., 1], -1, 1)) * cells / math.pi
    ia, ib = np.floor(a).astype(np.int64), np.floor(b).astype(np.int64)
    h = (ia * 73856093 ^ ib * 19349663 ^ seed * 83492791) & 0x7FFFFFFF
    h = (h * 1103515245 + 12345) & 0x7FFFFFFF
    r1 = ((h >> 8) & 0xFFFF) / 65535.0
    h = (h * 1103515245 + 12345) & 0x7FFFFFFF
    r2, r3 = ((h >> 8) & 0xFFFF) / 65535.0, ((h >> 4) & 0xFF) / 255.0
    r = np.hypot(a - ia - 0.25 - 0.5 * r3, b - ib - 0.25 - 0.5 * r2 % 0.5)
    on = (r1 < density * 10) * np.exp(-(r * 3.6) ** 2) * (0.10 + 3.0 * r2 ** 9)
    tint = mix(rgb(1.0, 0.82, 0.66), rgb(0.72, 0.84, 1.0), r3.astype(F))
    return (on[..., None] * tint).astype(F)


# ---------------------------------------------------------------------------------------------------------------
# Landscapes
# ---------------------------------------------------------------------------------------------------------------
class Land:
    """A square height map of `size` metres, looked at ray by ray."""

    def __init__(self, h, size):
        self.h, self.n, self.size = h.astype(F), h.shape[0], float(size)
        self.top = float(h.max())
        self.cell = self.size / self.n
        gy, gx = np.gradient(self.h, self.cell)
        self.gx, self.gz = gx.astype(F), gy.astype(F)
        # How far a place lies in a hollow (darker) or on a ridge (lighter).
        wide = blur(self.h, self.n / 90)
        near = blur(self.h, self.n / 400)
        self.hollow = np.clip((self.h - wide) / (self.size * 0.012), -1, 1) * 0.6 + np.clip((self.h - near) / (self.size * 0.0025), -1, 1) * 0.4

    def look(self, a, x, z):
        u = np.clip(x / self.cell, 0, self.n - 1.001)
        v = np.clip(z / self.cell, 0, self.n - 1.001)
        i, j = u.astype(np.int32), v.astype(np.int32)
        fx, fz = (u - i).astype(F), (v - j).astype(F)
        q = a.ravel()
        k = j * self.n + i
        return (q[k] * (1 - fx) + q[k + 1] * fx) * (1 - fz) + (q[k + self.n] * (1 - fx) + q[k + self.n + 1] * fx) * fz

    def shadow(self, sun, soft=0.035):
        """How much sun every place of the map gets."""
        if sun[1] <= 0:
            return np.zeros_like(self.h)
        flat = math.hypot(sun[0], sun[2])
        dx, dz, rise = sun[0] / flat, sun[2] / flat, sun[1] / flat
        lit = np.ones_like(self.h)
        z, x = np.mgrid[0:self.n, 0:self.n].astype(F)
        d = 1.5
        far = min(self.n * 0.7, (self.top - float(self.h.min())) / rise / self.cell)
        while d < far:
            i, j = np.clip(x + dx * d, 0, self.n - 1).astype(np.int32), np.clip(z + dz * d, 0, self.n - 1).astype(np.int32)
            above = (self.h[j, i] - self.h) / (d * self.cell) - rise
            np.minimum(lit, 1 - smooth(-soft, soft * 0.4, above), out=lit)
            d *= 1.09
            d += 0.6
        return lit

    def hit(self, o, d, near=1.0, far=None, growth=0.0052):
        """The distance at which each ray meets the land (inf: never)."""
        shape = d.shape[:-1]
        d = d.reshape(-1, 3)
        far = far or self.size * 1.2
        out = np.full(d.shape[0], np.inf, F)
        o = np.broadcast_to(np.asarray(o, F), d.shape)
        idx = np.arange(d.shape[0])
        t, last = np.full(d.shape[0], near, F), np.full(d.shape[0], near, F)
        while idx.size:
            p, q = o[idx], d[idx]
            tt = t[idx]
            x, y, z = p[:, 0] + q[:, 0] * tt, p[:, 1] + q[:, 1] * tt, p[:, 2] + q[:, 2] * tt
            gap = y - self.look(self.h, x, z)
            down = gap < 0
            if down.any():
                w = idx[down]
                lo, hi = last[w].copy(), t[w].copy()
                pw, qw = o[w], d[w]
                for _ in range(9):
                    mid = (lo + hi) * 0.5
                    m = pw + qw * mid[:, None]
                    under = m[:, 1] < self.look(self.h, m[:, 0], m[:, 2])
                    hi = np.where(under, mid, hi)
                    lo = np.where(under, lo, mid)
                out[w] = hi
            inside = (x > 0) & (x < self.size) & (z > 0) & (z < self.size)
            gone = (tt > far) | ((y > self.top) & (q[:, 1] >= 0)) | (~inside & (tt > self.size * 0.05))
            keep = ~down & ~gone
            idx, gap, tt = idx[keep], gap[keep], tt[keep]
            last[idx] = tt
            t[idx] = tt + np.maximum(gap * 0.38, tt * growth) + self.cell * 0.12
        return out.reshape(shape)


def camera(w, h, at, yaw, pitch, fov):
    """Rays of a camera at `at`: yaw to the right of +z, pitch up, `fov` degrees across."""
    y, x = np.mgrid[0:h, 0:w].astype(F)
    s = math.tan(math.radians(fov) / 2)
    x = (x + 0.5 - w / 2) / (w / 2) * s
    y = (h / 2 - y - 0.5) / (w / 2) * s
    cy, sy, cp, sp = math.cos(yaw), math.sin(yaw), math.cos(pitch), math.sin(pitch)
    yy, zz = y * cp + sp, cp - y * sp
    d = np.stack([x * cy + zz * sy, yy, zz * cy - x * sy], -1).astype(F)
    return np.array(at, F), d / np.linalg.norm(d, axis=-1, keepdims=True)


def land_scene(land, o, d, sky, colour, sun_light, sky_light, water=None, haze=1 / 9000.0, haze_low=0.0, low=250.0,
               lit=None, sun=None, things=None):
    """Light along every ray: land, water, haze and sky, and the `things` in it (rays -> distance, light)."""
    sun = sky.sun if sun is None else sun
    lit = land.shadow(sun) if lit is None else lit

    def ground(p, dist, dirs):
        x, z = p[..., 0], p[..., 2]
        gx, gz = land.look(land.gx, x, z), land.look(land.gz, x, z)
        ln = 1 / np.sqrt(gx * gx + gz * gz + 1)
        n = np.stack([-gx * ln, ln, -gz * ln], -1)
        sh, hol = land.look(lit, x, z), land.look(land.hollow, x, z)
        alb = colour(x, p[..., 1], z, n, hol, dist)
        diff = np.clip((n * sun).sum(-1), 0, 1) * sh
        amb = (0.55 + 0.45 * n[..., 1]) * np.clip(0.80 + 0.50 * hol, 0.3, 1.2)
        back = np.clip(-(n * (sun * rgb(1, 0, 1))).sum(-1), 0, 1) * 0.18
        rim = np.clip((dirs * sun).sum(-1), 0, 1) ** 6 * 0.35 * sh
        return alb * (sun_light * (diff + rim * np.clip(n[..., 1], 0, 1))[..., None] + sky_light * (amb + back)[..., None])

    def air(c, p, dist, dirs):
        """The haze between here and there."""
        a = 1 - np.exp(-dist * haze)
        if haze_low:
            y0, y1 = o[1], p[..., 1]
            k = np.where(np.abs(y1 - y0) < 1, np.exp(-y0 / low), (np.exp(-y0 / low) - np.exp(-y1 / low)) * low / np.where(np.abs(y1 - y0) < 1, 1, y1 - y0))
            a = 1 - (1 - a) * np.exp(-dist * haze_low * k)
        flat = dirs * rgb(1, 0, 1) + rgb(0, 0.03, 0)
        flat = flat / np.linalg.norm(flat, axis=-1, keepdims=True)
        return mix(c, sky.base(flat), a)

    t = land.hit(o, d)
    out = sky(d)
    if things:
        far_off, ct = things(np.broadcast_to(o, d.shape), d)
        near = far_off < t
        t = np.where(near, np.inf, t)
    if water is not None:
        level, wave, deep, glint = water["level"], water["wave"], rgb(*water["deep"]), water.get("glint", 1.0)
        with np.errstate(divide="ignore", invalid="ignore"):
            tw = np.where(d[..., 1] < -1e-5, (level - o[1]) / d[..., 1], np.inf)
        wet = tw < t
        if wet.any():
            dw, tt = d[wet], tw[wet].astype(F)
            p = o + dw * tt[..., None]
            far = 1 / (1 + (tt / water.get("calm", 900.0)) ** 1.2)
            n1 = Noise(water.get("seed", 91))
            sx, sz = water.get("scale", (0.5, 0.5))
            g = [np.zeros_like(tt), np.zeros_like(tt)]
            amp, fx, fz = 1.0, sx, sz
            for k in range(5):
                _, a, b = n1.grad(p[:, 0] * fx + 31 * k + p[:, 2] * fz * 0.3, p[:, 2] * fz + 17 * k - p[:, 0] * fx * 0.2)
                fade = np.exp(-(tt * max(fx, fz) / 900) ** 2)
                g[0] += a * amp * fade
                g[1] += b * amp * fade
                amp *= 0.62
                fx *= 2.1
                fz *= 2.1
            n = np.stack([-g[0] * wave * far, np.ones_like(tt), -g[1] * wave * far], -1)
            n /= np.linalg.norm(n, axis=-1, keepdims=True)
            r = dw - 2 * (dw * n).sum(-1, keepdims=True) * n
            r[:, 1] = np.abs(r[:, 1]) + 1e-3
            r /= np.linalg.norm(r, axis=-1, keepdims=True)
            cosv = np.clip(-(dw * n).sum(-1), 0, 1)
            fres = 0.02 + 0.98 * (1 - cosv) ** 5
            fres = np.clip(fres * water.get("mirror", 1.0) + water.get("mirror0", 0.0), 0, 1)
            mirror = sky(r, disc=False)
            tr = land.hit(p + rgb(0, 0.4, 0), r, near=2.0, growth=0.012)
            on = np.isfinite(tr)
            if on.any():
                q = p[on] + r[on] * tr[on][:, None]
                mirror[on] = air(ground(q, tr[on] + tt[on], r[on]), q, tr[on], r[on])
            if things and water.get("things", True):
                ta, ca = things(p, r)
                on = ta < tr
                if on.any():
                    mirror[on] = air(ca[on], p[on] + r[on] * ta[on][:, None], ta[on], r[on])
            under = np.broadcast_to(deep, mirror.shape).copy()
            if "shallow" in water:  # the sea floor shines through near the shore
                inside = (p[:, 0] > 0) & (p[:, 0] < land.size) & (p[:, 2] > 0) & (p[:, 2] < land.size)
                depth = np.where(inside, np.maximum(level - land.look(land.h, p[:, 0], p[:, 2]), 0), 200)
                k = np.exp(-depth[..., None] / rgb(*water["clear"]))
                under = deep * (1 - k) + rgb(*water["shallow"]) * k
                foam = smooth(1.3, 0.1, depth + 1.2 * n1(p[:, 0] * 0.25, p[:, 2] * 0.25)) * water.get("foam", 0.0)
                under = mix(under, sun_light * 0.42 + sky_light * 0.4, foam)
                fres = fres * (1 - foam)
            s = np.clip((r * sun).sum(-1), 0, 1)
            spark = sky.sun_colour * (glint * (s ** 900 * 26 + s ** 120 * 1.6))[..., None]
            c = under * (1 - fres[..., None]) + (mirror + spark) * fres[..., None]
            out[wet] = air(c, p, tt, dw)
            t = np.where(wet, np.inf, t)
    on = np.isfinite(t)
    if on.any():
        dl, tt = d[on], t[on]
        p = o + dl * tt[..., None]
        out[on] = air(ground(p, tt, dl), p, tt, dl)
    if things and near.any():
        tn = far_off[near]
        out[near] = air(ct[near], o + d[near] * tn[:, None], tn, d[near])
    return out


def solid(shape, paint, centre, radius, steps=110):
    """A thing given by its distance function shape(p) and its light paint(p, n, d), p seen from `centre`; it lies
    in the ball around that. (For land_scene's `things`.)"""
    centre = np.array(centre, F)

    def trace(o, d):
        t_out = np.full(d.shape[:-1], np.inf, F)
        c_out = np.zeros(d.shape, F)
        oc = o - centre
        b = (oc * d).sum(-1)
        q = b * b - ((oc * oc).sum(-1) - radius * radius)
        near = (q > 0) & (-b + np.sqrt(np.maximum(q, 0)) > 0)
        if not near.any():
            return t_out, c_out
        oo, dd = oc[near], d[near]
        root = np.sqrt(q[near])
        t, end = np.maximum(-b[near] - root, 0.0), -b[near] + root
        live = np.arange(t.size)
        found = np.zeros(t.size, bool)
        for _ in range(steps):
            s = shape(oo[live] + dd[live] * t[live][:, None])
            hit = s < radius * 0.0002
            found[live[hit]] = True
            t[live] += s * 0.9
            live = live[~hit & (t[live] < end[live])]
            if not live.size:
                break
        if found.any():
            p = oo[found] + dd[found] * t[found][:, None]
            e = radius * 0.0006
            n = np.stack([shape(p + rgb(*(e if k == j else 0 for j in range(3)))) - shape(p - rgb(*(e if k == j else 0 for j in range(3))))
                          for k in range(3)], -1)
            n /= np.linalg.norm(n, axis=-1, keepdims=True) + 1e-9
            at = np.flatnonzero(near.ravel())[found]
            t_out.ravel()[at] = t[found]
            c_out.reshape(-1, 3)[at] = paint(p, n, dd[found])
        return t_out, c_out
    return trace


def together(*things):
    def trace(o, d):
        t, c = things[0](o, d)
        for f in things[1:]:
            t2, c2 = f(o, d)
            on = t2 < t
            t = np.where(on, t2, t)
            c[on] = c2[on]
        return t, c
    return trace


def turn(p, yaw, pitch=0.0):
    c, s = math.cos(yaw), math.sin(yaw)
    x, z = p[..., 0] * c - p[..., 2] * s, p[..., 0] * s + p[..., 2] * c
    y = p[..., 1]
    if pitch:
        c, s = math.cos(pitch), math.sin(pitch)
        y, x = y * c - x * s, y * s + x * c
    return np.stack([x, y, z], -1)


def box(p, half, r=0.0):
    q = np.abs(p) - rgb(*half) + r
    return np.linalg.norm(np.maximum(q, 0), axis=-1) + np.minimum(q.max(-1), 0) - r


def bake(n, size, f, block=512):
    """Fills a height map of n x n points over size x size metres from f(x, z)."""
    out = np.empty((n, n), F)
    xs = (np.arange(n, dtype=F)) * (size / n)
    for j in range(0, n, block):
        z, x = np.meshgrid(xs[j:j + block], xs, indexing="ij")
        out[j:j + block] = f(x, z)
    return out


def rock_snow(noise, snow_line, snow=(0.90, 0.92, 0.97), rock=(0.20, 0.18, 0.17), rock2=(0.36, 0.32, 0.29), low=None,
              low_line=0.0, soft=160.0, steep=0.62):
    """The colour of mountains: rock with bands, snow where it holds, woods or grass below."""
    def colour(x, y, z, n, hol, dist):
        f = fbm(noise, x * 0.012, z * 0.012, 4)
        band = 0.5 + 0.5 * np.sin(y * 0.05 + 6 * f)
        c = mix(rgb(*rock), rgb(*rock2), np.clip(0.55 * f + 0.45 * band, 0, 1))
        c = c * (0.75 + 0.5 * fbm(noise, x * 0.09, z * 0.09, 3))[..., None]
        if low is not None:
            g = smooth(low_line + 90, low_line - 60, y + 260 * (f - 0.5)) * smooth(0.52, 0.78, n[..., 1])
            speck = 0.55 + 0.9 * fbm(noise, x * 0.05, z * 0.05, 4)
            c = mix(c, rgb(*low) * speck[..., None], g)
        s = smooth(snow_line - soft, snow_line + soft, y + 420 * (f - 0.5) + 160 * hol)
        s = s * smooth(steep, steep + 0.16, n[..., 1] + 0.12 * (f - 0.5) - 0.05 * hol)
        return mix(c, rgb(*snow), s)
    return colour


# ---------------------------------------------------------------------------------------------------------------
# The scenes. Each returns light (linear) at w x h.
# ---------------------------------------------------------------------------------------------------------------
def alps(w, h, map_n=3000, ship=False):
    """A mountain lake in the evening sun."""
    size, n1, n2 = 14000.0, Noise(11), Noise(12)
    cx, cz = size * 0.5, size * 0.24

    def height(x, z):
        u, v = x / 3300, z / 3300
        m = eroded(n1, u + 5.1, v + 1.7, 12)
        ridge = 1 - np.abs(2 * n2(x / 4300 + 4.2, z / 4300 + 2.6) - 1)
        e = 2300 * m * (0.40 + 0.80 * ridge) - 560
        side = np.abs(x - cx - 700 * np.sin(z / 2300)) / 3000
        valley = smooth(0.10, 1.25, side) * 0.8 + smooth(size * 0.42, size * 0.85, z) * 0.95
        e = e * np.clip(valley, 0.0, 1.35) + 300 * valley - 150
        lake = np.hypot((x - cx) / 1700, (z - cz) / 2600)
        return e - 130 * smooth(1.3, 0.4, lake)

    land = Land(bake(map_n, size, height), size)
    sky = Sky((-0.86, 0.27, 0.12), (0.07, 0.17, 0.42), (0.62, 0.56, 0.56), (1.1, 0.55, 0.24), (1, 0.72, 0.40), 30, 0.52,
              (1.45, 1.05, 0.80), (0.30, 0.31, 0.42), 6)
    o, d = camera(w, h, (cx - 250, 9, cz - 2350), 0.05, 0.075, 58)
    water = dict(level=0.0, wave=0.030, deep=(0.008, 0.030, 0.042), glint=0.5, calm=500.0, scale=(0.10, 0.30), mirror=1.0, things=False)
    col = rock_snow(Noise(21), 760, low=(0.050, 0.075, 0.024), low_line=420, soft=220, steep=0.50)
    sl, kl = rgb(4.3, 2.8, 1.6), rgb(0.25, 0.35, 0.58)
    things = airship(sky.sun, sl, kl, (cx - 330, 205, cz - 2350 + 640), 0.42, 190, 0.02) if ship else None
    return land_scene(land, o, d, sky, col, sl, kl, water, 1 / 42000.0, 1 / 26000.0, 220, things=things)


def aurora(w, h, map_n=2600, fisheye=0):
    """Northern lights over a frozen fjord. `fisheye`: the middle of a circle of 190 degrees, this many pixels across."""
    size, n1 = 12000.0, Noise(41)
    cx = size * 0.5

    def height(x, z):
        m = eroded(n1, x / 2900 + 2.3, z / 2900 + 8.4, 11)
        side = np.abs(x - cx - 500 * np.sin(z / 1700)) / 2400
        v = smooth(0.15, 1.2, side) * 0.85 + smooth(size * 0.5, size * 0.9, z) * 0.8
        return (1900 * m - 420) * np.clip(v, 0, 1.3) + 260 * v - 120

    land = Land(bake(map_n, size, height), size)

    class Night(Sky):
        def curtain(self, d):
            """Folded curtains of light standing above the mountains."""
            up = np.maximum(d[..., 1], 1e-3)
            total = np.zeros(d.shape[:-1] + (3,), F)
            steps = 46
            for k in range(steps):
                y = 1.0 + 1.35 * (k / steps) ** 1.4
                x, z = d[..., 0] / up * y, d[..., 2] / up * y
                fold = self.n(x * 0.16 + 5, z * 0.16 + 3) * 5.0 + self.n(x * 0.5, z * 0.5) * 1.1
                a = np.exp(-((np.sin(x * 0.42 + fold) ) / 0.13) ** 2) * (0.35 + 0.9 * self.n(x * 0.33 + 9, z * 0.33))
                rays = 0.45 + 0.75 * self.n(x * 3.4 + fold * 2, z * 3.4)
                e = math.exp(-2.6 * k / steps)
                f = k / steps
                tint = rgb(0.10 + 0.75 * max(0, f - 0.42) * 1.6, 1.0 - 0.8 * f, 0.42 + 0.55 * f)
                fade = np.exp(-(np.hypot(x, z) / 11) ** 2)
                total += (a * rays * e * fade)[..., None] * tint
            return total * (3.4 / steps) * smooth(0.02, 0.16, d[..., 1])[..., None]

        def base(self, d):
            up = np.clip(d[..., 1], 0, 1)
            return mix(self.horizon, self.zenith, 1 - np.exp(-up * 3.5))

        def __call__(self, d, disc=True):
            return self.base(d) + star_field(d, density=0.0020) * (0.55 if disc else 0.0) + self.curtain(d) * 1.35

    sky = Night((-0.3, 0.55, -0.6), (0.004, 0.010, 0.030), (0.020, 0.075, 0.080), (0, 0, 0), clouds=0, seed=8)
    o, d = camera(w, h, (cx - 100, 9, size * 0.12), 0.0, 0.17, 66)
    if fisheye:  # (the angle from the middle grows evenly with the distance from it)
        y, x = np.mgrid[0:h, 0:w].astype(F)
        x, y = (x + 0.5 - w / 2) / (fisheye / 2), (h / 2 - y - 0.5) / (fisheye / 2)
        q = np.hypot(x, y) + 1e-6
        a = q * math.radians(95)
        d = np.stack([x / q * np.sin(a), y / q * np.sin(a), np.cos(a)], -1).astype(F)
    water = dict(level=0.0, wave=0.040, deep=(0.002, 0.008, 0.012), glint=0.0, calm=500.0, scale=(0.10, 0.30))
    col = rock_snow(Noise(43), 240, low=(0.05, 0.06, 0.06), low_line=10, soft=260, steep=0.46)
    return land_scene(land, o, d, sky, col, rgb(0.10, 0.26, 0.24), rgb(0.030, 0.095, 0.095), water, 1 / 60000.0, 1 / 30000.0, 220) * 1.5


def dunes(w, h, map_n=2600):
    """A sea of sand, low sun."""
    size, n1, n2 = 3600.0, Noise(51), Noise(52)

    def height(x, z):
        wx = x + 190 * n2(x / 420, z / 420) + 60 * n2(x / 130 + 4, z / 130)
        t = (wx * 0.80 + z * 0.42) / 330 + 1.2 * n1(x / 700, z / 700)
        f = t - np.floor(t)
        crest = np.where(f < 0.72, (f / 0.72) ** 1.35, np.clip((1 - f) / 0.28, 0, 1) ** 1.05)
        big = 0.35 + 1.0 * n1(x / 560 + 8, z / 560 + 2)
        return 62 * crest * big + 130 * fbm(n2, x / 1500, z / 1500, 3)

    m = bake(map_n, size, height)
    land = Land(blur(m, 1), size)
    sky = Sky((-0.86, 0.17, 0.48), (0.10, 0.23, 0.50), (0.86, 0.62, 0.42), (1.2, 0.60, 0.24), (1, 0.72, 0.42), 30, 0.30,
              (1.3, 0.90, 0.62), (0.45, 0.38, 0.42), 9, cirrus=0.8)
    x0, z0 = size * 0.47, size * 0.14
    o, d = camera(w, h, (x0, float(land.look(land.h, np.array([x0]), np.array([z0]))[0]) + 34, z0), 0.0, -0.045, 58)
    n3 = Noise(53)

    def col(x, y, z, n, hol, dist):
        r = np.sin((x * 0.9 + z * 0.35 + 9 * fbm(n3, x / 16, z / 16, 3)) * 2.6)
        ripple = 0.10 * r * np.exp(-dist / 130)
        return rgb(0.60, 0.33, 0.145) * (0.92 + ripple + 0.18 * fbm(n3, x / 5, z / 5, 3))[..., None]

    return land_scene(land, o, d, sky, col, rgb(5.0, 3.1, 1.7), rgb(0.28, 0.32, 0.46), None, 1 / 6000.0)


def coast(w, h, map_n=2800):
    """A bay with clear water, seen from above."""
    size, n1, n2 = 5200.0, Noise(61), Noise(62)

    def height(x, z):
        u, v = (x - size * 0.5) / 1000, (z - size * 0.40) / 1000
        a = np.arctan2(v, u)
        r = np.hypot(u, v) + 0.55 * (fbm(n2, x / 520, z / 520, 6, 0.55) - 0.5)
        bay = smooth(0.55, 0.0, np.hypot(u - 0.05, v + 0.62) + 0.22 * (fbm(n2, x / 300, z / 300, 5) - 0.5))
        isle = smooth(1.25, 0.42, r) - 0.62 * bay
        m = eroded(n1, x / 900 + 2, z / 900 + 6, 11)
        far = smooth(size * 0.62, size * 0.98, z) * (0.35 + 0.8 * smooth(size * 0.35, size * 0.85, x))
        rim = smooth(0, 500, x) * smooth(0, 500, size - x) * smooth(0, 700, size - z)
        e = 270 * isle * (0.34 + 0.85 * m) - 62 + 60 * isle + 400 * far * m * rim
        return np.where(e < 9, np.where(e > -14, e * 0.32 + 1, e + 10.5 - 1), e - 5.1)

    land = Land(bake(map_n, size, height), size)
    sky = Sky((-0.55, 0.62, 0.30), (0.10, 0.27, 0.66), (0.56, 0.72, 0.88), (0.35, 0.30, 0.22), (1, 0.95, 0.85), 20, 0.36,
              (1.45, 1.45, 1.45), (0.62, 0.68, 0.78), 14)
    o, d = camera(w, h, (size * 0.46, 520, size * 0.012), 0.04, -0.205, 56)
    n3 = Noise(63)

    def col(x, y, z, n, hol, dist):
        f = fbm(n3, x / 60, z / 60, 5)
        trees = smooth(0.40, 0.56, fbm(n3, x / 26, z / 26, 4) + 0.5 * (f - 0.42))
        leaf = 0.45 + 1.1 * fbm(n3, x / 4.2, z / 4.2, 3)
        green = mix(rgb(0.13, 0.145, 0.045), rgb(0.032, 0.062, 0.017) * leaf[..., None], trees)
        rock = mix(rgb(0.20, 0.165, 0.125), rgb(0.44, 0.38, 0.30), fbm(n3, x / 18, y / 6 + z / 30, 5))
        c = mix(rock, green, smooth(0.50, 0.70, n[..., 1] + 0.30 * (f - 0.5)))
        return mix(c, rgb(0.86, 0.76, 0.58), smooth(7.5, 3.0, y + 3 * (f - 0.5)) * smooth(0.80, 0.93, n[..., 1]))

    water = dict(level=0.0, wave=0.10, deep=(0.004, 0.062, 0.135), glint=0.22, calm=3000.0, scale=(0.045, 0.075), mirror=0.75,
                 shallow=(0.62, 0.66, 0.50), clear=(3.0, 9.5, 14.0), foam=0.9)
    return land_scene(land, o, d, sky, col, rgb(3.4, 3.15, 2.7), rgb(0.42, 0.55, 0.78), water, 1 / 16000.0)


def airship(sun, sun_light, sky_light, centre, yaw, length=118.0, pitch=0.0):
    """A made-up airship: a ribbed hull with a band, fins, a gondola with lit windows and four engines."""
    half = length / 2

    def hull_r(x):
        u = np.clip(x / half, -1, 1)  # (+1: the nose)
        return 0.128 * length * np.sqrt(np.maximum(1 - np.abs(u) ** np.where(u > 0, 2.5, 1.75), 0))

    def parts(p):
        q = turn(p, yaw, pitch)
        x, y, z = q[..., 0], q[..., 1], q[..., 2]
        rr = np.hypot(y, z)
        over = np.maximum(np.abs(x) - half * 0.999, 0)
        hull = np.hypot((rr - hull_r(x)) * 0.80, over)
        hull = np.where(over > 0, np.hypot(rr * 0.8, over), (rr - hull_r(x)) * 0.80)
        fins = np.full(x.shape, 1e9, F)
        fx = x + half * 0.80
        for a in (0.0, math.pi / 2, math.pi, -math.pi / 2):
            c, s = math.cos(a), math.sin(a)
            up, side = y * c - z * s, y * s + z * c
            slope = up * 0.62 + fx
            f = np.maximum(np.maximum(np.abs(side) - 0.42, np.abs(up - length * 0.088) - length * 0.088),
                           np.maximum(slope - length * 0.092, -(fx + up * 0.10) - length * 0.050))
            fins = np.minimum(fins, f * 0.84)
        g = q - np.array([half * 0.26, -hull_r(np.array(half * 0.26)) - 2.4, 0], F)
        gondola = box(g, (11.5, 2.1, 2.5), 1.9)
        keel = box(q - np.array([-2.0, -hull_r(np.array(0.0)) - 0.1, 0], F), (27, 0.8, 1.3), 0.7)
        pods = np.full(x.shape, 1e9, F)
        for ex in (-20.0, 6.0):
            for ez in (-1, 1):
                e = q - np.array([ex, -11.0, ez * 13.6], F)
                body = np.linalg.norm(e * rgb(0.40, 1, 1), axis=-1) - 1.7
                strut = box(q - np.array([ex, -9.4, ez * 11.3], F), (0.7, 0.35, 2.6), 0.2)
                pods = np.minimum(pods, np.minimum(body * 0.7, strut))
        return hull, fins, np.minimum(gondola, keel), pods

    def shape(p):
        return np.minimum(np.minimum(*parts(p)[:2]), np.minimum(*parts(p)[2:]))

    def paint(p, n, d):
        a = np.stack(parts(p), -1).argmin(-1)
        q = turn(p, yaw, pitch)
        x, y, z = q[..., 0], q[..., 1], q[..., 2]
        ang = np.arctan2(z, y)
        ribs = np.abs((x / length * 34) % 1 - 0.5) * 2
        seams = np.abs((ang / math.pi * 12) % 1 - 0.5) * 2
        cloth = rgb(0.66, 0.63, 0.57) * (0.80 + 0.20 * smooth(0.0, 0.30, ribs) * smooth(0.0, 0.16, seams))[..., None]
        red = rgb(0.42, 0.045, 0.030)
        cloth = mix(cloth, red, (np.abs(ang) > 1.42) & (np.abs(ang) < 1.80) & (x < half * 0.86))
        cloth = mix(cloth, red, x > half * 0.90)
        c = np.where((a == 0)[..., None], cloth, 0)
        c = np.where((a == 1)[..., None], mix(rgb(0.60, 0.57, 0.51), red, smooth(length * 0.150, length * 0.152, np.hypot(y, z))), c)
        c = np.where((a == 2)[..., None], rgb(0.20, 0.13, 0.085), c)
        c = np.where((a == 3)[..., None], rgb(0.30, 0.25, 0.20), c)
        diff = np.clip((n * sun).sum(-1), 0, 1)
        hv = sun - d
        hv = hv / np.linalg.norm(hv, axis=-1, keepdims=True)
        spec = np.clip((n * hv).sum(-1), 0, 1) ** 34
        amb = 0.62 + 0.38 * n[..., 1]
        shade = np.where((a >= 2) & (np.abs(z) < 9), 0.55, 1.0)
        out = c * (sun_light * (diff * shade)[..., None] + sky_light * (amb * 1.15)[..., None]) + sun_light * (spec * 0.10 * shade)[..., None]
        g = x - half * 0.26
        win = (a == 2) & (np.abs(g) < 10.4) & (np.abs((g / 1.6) % 1 - 0.5) < 0.33) & (np.abs(y + hull_r(np.array(half * 0.26)) + 2.1) < 0.72)
        return np.where(win[..., None], rgb(3.6, 2.0, 0.75), out)

    return solid(shape, paint, centre, half * 1.08)


def skyward(w, h, map_n=3000):
    """The film in the cinema picture: an airship over a mountain lake."""
    return alps(w, h, map_n, True)


def balloon(sun, sun_light, sky_light, centre, r, colours, turned=0.0):
    def shape(p):
        y = p[..., 1] / r
        rr = np.hypot(p[..., 0], p[..., 2]) / r
        ball = np.hypot(rr, y - 0.12) - 0.88
        k = rr * 0.859 + (-y) * 0.511 - 0.819
        env = np.where(y < -0.33, np.maximum(k, -y - 1.18), ball)
        basket = box(p / r - rgb(0, -1.66, 0), (0.13, 0.11, 0.13), 0.02)
        ropes = np.full(y.shape, 1e9, F)
        for sx in (-1, 1):
            for sz in (-1, 1):
                t = np.clip((-1.17 - y) / 0.40, 0, 1)
                ax, az = sx * (0.18 - 0.06 * t), sz * (0.18 - 0.06 * t)
                e = np.hypot(np.hypot(p[..., 0] / r - ax, p[..., 2] / r - az), np.maximum(np.abs(y + 1.37) - 0.20, 0)) - 0.007
                ropes = np.minimum(ropes, e)
        return np.minimum(env, np.minimum(basket, ropes)) * r * 0.85

    def paint(p, n, d):
        y = p[..., 1] / r
        ang = (np.arctan2(p[..., 2], p[..., 0]) + turned) / (2 * math.pi) * 16
        k = np.floor(ang + 0.25 * np.floor(y * 0)).astype(np.int32)
        seam = np.abs(ang % 1 - 0.5) * 2
        c = np.array([rgb(*q) for q in colours], F)[k % len(colours)]
        c = np.where((np.abs(y + 0.62) < 0.035)[..., None], c * 0.35, c)
        c = c * (0.72 + 0.28 * smooth(1.0, 0.90, seam))[..., None]
        c = np.where((y < -1.19)[..., None], rgb(0.22, 0.12, 0.055), c)
        diff = np.clip((n * sun).sum(-1) * 0.86 + 0.14, 0, 1)
        glow = np.exp(-((y + 0.75) / 0.5) ** 2) * 0.35
        return c * (sun_light * diff[..., None] + sky_light * (0.7 + 0.3 * n[..., 1])[..., None] + rgb(1.0, 0.55, 0.2) * glow[..., None])

    return solid(shape, paint, centre, r * 1.85)


def balloons(w, h, map_n=2600):
    """Hot air balloons over misty hills in the morning."""
    size, n1, n2 = 9000.0, Noise(71), Noise(72)

    def height(x, z):
        m = fbm(n1, x / 1500, z / 1500, 9, 0.44)
        r = eroded(n2, x / 2600 + 4, z / 2600 + 1, 10)
        far = smooth(size * 0.42, size * 0.95, z)
        return 420 * m + 900 * far * r - 60

    land = Land(bake(map_n, size, height), size)
    sky = Sky((0.62, 0.20, 0.72), (0.13, 0.29, 0.56), (0.95, 0.70, 0.52), (1.5, 0.75, 0.30), (1, 0.76, 0.48), 24, 0.34,
              (1.5, 1.05, 0.82), (0.50, 0.48, 0.58), 31, cirrus=0.7)
    x0, z0 = size * 0.5, size * 0.10
    y0 = float(land.look(land.h, np.array([x0]), np.array([z0]))[0]) + 165
    o, d = camera(w, h, (x0, y0, z0), 0.0, 0.015, 56)
    sl, kl = rgb(4.6, 3.0, 1.75), rgb(0.42, 0.46, 0.60)
    at = lambda x, y, z: (x0 + x, y0 + y, z0 + z)
    red, cream, blue, gold, teal, plum = (0.62, 0.045, 0.030), (0.80, 0.72, 0.56), (0.03, 0.12, 0.42), (0.80, 0.42, 0.04), (0.02, 0.32, 0.32), (0.30, 0.04, 0.22)
    flock = [((-34, 14, 118), 14.5, (red, cream, red, cream)), ((62, 28, 205), 14, (blue, gold, blue, gold)), ((18, -20, 285), 14, (teal, cream)),
             ((-150, 62, 430), 14, (gold, red)), ((205, -30, 520), 14, (plum, cream)), ((-70, 5, 640), 14, (cream, blue)),
             ((120, 96, 760), 14, (red, gold)), ((330, 80, 980), 14, (teal, gold)), ((-330, -20, 900), 14, (blue, cream))]
    things = together(*[balloon(sky.sun, sl, kl, at(*p), r, c, 0.7 * i) for i, (p, r, c) in enumerate(flock)])
    n3 = Noise(73)

    def col(x, y, z, n, hol, dist):
        u, v = x * 0.8 + z * 0.6, z * 0.8 - x * 0.6
        a, b = np.floor(u / 210 + 0.7 * n3(v / 300, u / 900)), np.floor(v / 150 + 0.7 * n3(u / 300 + 5, v / 900))
        q = n3(a * 0.73 + 0.37, b * 0.61 + 0.41)
        field = mix(rgb(0.10, 0.14, 0.030), rgb(0.32, 0.25, 0.080), smooth(0.35, 0.7, q))
        rows = 0.90 + 0.10 * np.sin((u * math.cos(1) + v * 0.6) * 0.9) * np.exp(-dist / 500)
        wood = smooth(0.52, 0.58, fbm(n3, x / 210, z / 210, 6))
        tree = rgb(0.030, 0.052, 0.018) * (0.5 + 1.1 * fbm(n3, x / 7, z / 7, 3))[..., None]
        return mix(field * rows[..., None], tree, wood)

    return land_scene(land, o, d, sky, col, sl, kl, None, 1 / 9000.0, 1 / 1500.0, 130, things=things)


def city(w, h):
    """A made-up skyline over a river at night."""
    rng = np.random.default_rng(205)
    n1 = Noise(81)
    o, d = camera(w, h, (0, 13, 0), 0.0, 0.085, 60)
    # Towers: x, z, half width, half depth, height, kind.
    towers = []
    for row, (z, count, tall) in enumerate([(560, 30, 62), (660, 27, 120), (780, 25, 190), (930, 22, 235), (1150, 24, 210)]):
        spread = z * 0.74
        for k in range(count):
            x = -spread + 2 * spread * (k + 0.5 + rng.uniform(-0.28, 0.28)) / count
            middle = math.exp(-((x + 60) / (0.38 * z)) ** 2) + 0.55 * math.exp(-((x - 330) / 120) ** 2)
            height = tall * (0.30 + rng.uniform(0.25, 0.75) * (0.35 + 0.95 * middle))
            towers.append((x, z + rng.uniform(-22, 22), rng.uniform(10, 21) * (1 + 0.1 * row), rng.uniform(12, 20), height, int(rng.integers(0, 5))))
    towers += [(-72, 800, 23, 23, 318, 5), (96, 760, 18, 18, 246, 6), (335, 860, 21, 21, 262, 5), (-330, 830, 20, 20, 214, 6)]
    windows = np.array([[1.0, 0.70, 0.36], [1.0, 0.80, 0.55], [0.72, 0.86, 1.0], [1.0, 0.62, 0.28], [0.90, 0.92, 1.0]], F)
    neon = [rgb(0.05, 0.75, 1.0), rgb(1.0, 0.12, 0.42), rgb(0.55, 0.20, 1.0), rgb(1.0, 0.45, 0.08), rgb(0.1, 1.0, 0.6)]
    moon = unit(0.235, 0.335, 0.88)

    def heaven(dirs):
        up = np.clip(dirs[..., 1], 0, 1)
        c = mix(rgb(0.105, 0.060, 0.105), rgb(0.006, 0.010, 0.030), 1 - np.exp(-up * 5.5))
        c = c + rgb(0.10, 0.045, 0.030) * np.exp(-up * 16)[..., None]
        t = 1 / (np.maximum(dirs[..., 1], 0) + 0.10)
        f = fbm(n1, dirs[..., 0] * t * 0.9 + 9, dirs[..., 2] * t * 0.9, 7, 0.55)
        m = np.clip((dirs * moon).sum(-1), 0, 1)
        a = smooth(0.46, 0.74, f)
        c = c * (1 - 0.35 * a)[..., None] + (a * np.exp(-up * 3.0))[..., None] * rgb(0.075, 0.048, 0.070) + (a * m ** 90 * 0.22)[..., None] * rgb(0.5, 0.55, 0.7)
        c = c + star_field(dirs, density=0.0008) * 0.10 * (1 - a)[..., None]
        disc = smooth(0.99984, 0.99987, m)
        spots = 0.72 + 0.5 * fbm(n1, dirs[..., 0] * 90, dirs[..., 1] * 90, 4)
        return c + (disc * spots * (1 - 0.6 * a))[..., None] * rgb(1.0, 0.93, 0.80) + (m ** 2500 * 0.10)[..., None] * rgb(0.6, 0.7, 1.0)

    def look(p0, dirs):
        out, best = heaven(dirs), np.full(dirs.shape[0], np.inf, F)
        with np.errstate(divide="ignore", invalid="ignore"):
            inv = 1 / np.where(np.abs(dirs) < 1e-7, 1e-7, dirs)
        for i, (cx, cz, hx, hz, top, kind) in enumerate(towers):
            steps = [(1.0, 1.0)] if kind < 3 else ([(1.0, 0.72), (0.72, 0.9), (0.45, 1.0)] if kind != 6 else [(1.0, 0.94), (0.8, 1.0)])
            for part, (wide, up) in enumerate(steps):
                lo = np.array([cx - hx * wide, 0, cz - hz * wide], F)
                hi = np.array([cx + hx * wide, top * up, cz + hz * wide], F)
                a, b = (lo - p0) * inv, (hi - p0) * inv
                t0 = np.minimum(a, b)
                tn, tf = t0.max(-1), np.maximum(a, b).min(-1)
                on = (tn < tf) & (tn > 0) & (tn < best)
                if not on.any():
                    continue
                t = tn[on]
                best[on] = t
                p = p0[on] + dirs[on] * t[:, None]
                face = t0[on].argmax(-1)
                u = np.where(face == 0, p[:, 2] - cz, p[:, 0] - cx)
                y = p[:, 1]
                body = np.array([0.007, 0.009, 0.017], F) * (1 + 0.5 * (i % 3)) * np.where(face == 0, 0.65, 1.0)[:, None]
                # Windows: floors of 3.6 m; whole floors and single rooms lit.
                gap = [2.6, 3.4, 2.0, 2.9, 2.3, 2.2, 1.8][kind]
                fu, fv = u / gap, y / 3.6
                iu, iv = np.floor(fu).astype(np.int64), np.floor(fv).astype(np.int64)
                hsh = ((iu * 73856093) ^ (iv * 19349663) ^ (i * 83492791) ^ (face * 7919)) & 0x7FFFFFFF
                hsh = (hsh * 1103515245 + 12345) & 0x7FFFFFFF
                r1, r2 = ((hsh >> 9) & 1023) / 1023.0, ((hsh >> 17) & 255) / 255.0
                hf = (((iv * 2654435761) ^ (i * 40503)) & 0xFFFF) / 65535.0
                share = 0.20 + 0.32 * ((i * 37) % 10) / 10 + 0.45 * (hf < 0.10)
                lit = (r1 < share) * (0.25 + 0.95 * r2 ** 1.5)
                du, dv = fu - iu, fv - iv
                soft = np.clip(t / 1500, 0, 1) * 0.10
                pane = smooth(0.10 - soft, 0.16 + soft, du) * smooth(0.90 + soft, 0.84 - soft, du) * smooth(0.18 - soft, 0.26 + soft, dv) * smooth(0.84 + soft, 0.76 - soft, dv)
                c = body + windows[(i * 7) % 5] * (lit * pane * (y > 5) * 0.95)[:, None]
                c += body * 1.6 * np.exp(-y / 14)[:, None] * rgb(1.6, 1.0, 0.6)
                if kind in (5, 6):  # the lit crowns and edges of the four tall ones
                    tint = neon[(i * 3) % 5]
                    edge = np.exp(-((np.abs(u) - hx * wide) / 0.7) ** 2)
                    crown = np.exp(-((top * up - y) / 2.2) ** 2)
                    c += tint * (edge * (0.35 + 0.65 * y / top) * 1.5 + crown * 2.6)[:, None]
                elif i % 6 == 0 and part == 0:  # a bright sign
                    tint = neon[i % 5]
                    s = smooth(0.5, 0.0, np.abs(y - top * 0.86) - 4.0) * smooth(0.5, 0.0, np.abs(u) - hx * 0.62) * (face == 2)
                    c += tint * (s * (1.1 + 0.8 * np.sin(u * 1.4) * np.sin(y * 1.2)))[:, None]
                far = 1 - np.exp(-t / 4200)
                out[on] = mix(c, rgb(0.085, 0.048, 0.080), far * np.exp(-y / 210))
        # Masts with a red light on the tall ones.
        for cx, cz, hx, hz, top, kind in towers[-4:]:
            for y0, y1, r0 in ((top, top + 34, 0.7),):
                t = (cz - p0[:, 2]) / np.maximum(dirs[:, 2], 1e-4)
                p = p0 + dirs * t[:, None]
                m = (np.abs(p[:, 0] - cx) < r0) & (p[:, 1] > y0) & (p[:, 1] < y1) & (t < best)
                out[m] = rgb(0.05, 0.05, 0.06)
                g = np.exp(-((p[:, 0] - cx) ** 2 + (p[:, 1] - y1) ** 2) / 3.0) * (t < best + 60)
                out += (g * 7)[:, None] * rgb(1.0, 0.07, 0.04)
        return out, best

    dirs = d.reshape(-1, 3)
    oo = np.broadcast_to(o, dirs.shape)
    out, t = look(oo, dirs)
    shore = 520.0
    with np.errstate(divide="ignore", invalid="ignore"):
        tw = np.where(dirs[:, 1] < -1e-5, -o[1] / dirs[:, 1], np.inf)
    q = oo + dirs * np.where(np.isfinite(tw), tw, 0)[:, None]
    land = np.isfinite(tw) & (tw < t) & (q[:, 2] >= shore)
    out[land] = rgb(0.03, 0.022, 0.026)
    # The quay: a wall with a row of lamps.
    ts = (shore - o[2]) / np.maximum(dirs[:, 2], 1e-4)
    s = oo + dirs * ts[:, None]
    wall = (s[:, 1] > 0) & (s[:, 1] < 4.0)
    out[wall] = rgb(0.020, 0.016, 0.018)

    def lamps(at, y):
        k = (at / 21) % 1 - 0.5
        g = np.exp(-((k * 21) ** 2 + (y - 7.2) ** 2) / 1.1) * 7 + np.exp(-((k * 21) ** 2 + (y - 7.2) ** 2) / 40) * 0.40
        return g[:, None] * rgb(1.0, 0.62, 0.28)
    out += lamps(s[:, 0], s[:, 1]) * (dirs[:, 2:3] > 0)
    water = np.isfinite(tw) & (q[:, 2] < shore)
    if water.any():
        p, dw, tt = q[water], dirs[water], tw[water]
        fade = 1 / (1 + (tt / 420) ** 1.1)
        gx, gz = np.zeros(tt.shape, F), np.zeros(tt.shape, F)
        amp, fx, fz = 1.0, 0.055, 0.34
        for k in range(5):
            _, a, b = n1.grad(p[:, 0] * fx + 31 * k + p[:, 2] * fz * 0.2, p[:, 2] * fz + 17 * k - p[:, 0] * fx * 0.3)
            gx += a * amp
            gz += b * amp
            amp *= 0.62
            fx, fz = fx * 2.1, fz * 2.1
        light = 0
        rng2 = np.random.default_rng(3)
        for k in range(6):  # (several looks per point: the lights draw long, soft lines on the water)
            j = rng2.normal(0, 0.5, (tt.size, 2)).astype(F)
            n = np.stack([-(gx * 0.026 + j[:, 0] * 0.004) * fade, np.ones_like(tt), -(gz * 0.075 + j[:, 1] * 0.055) * fade], -1).astype(F)
            n /= np.linalg.norm(n, axis=-1, keepdims=True)
            r = dw - 2 * (dw * n).sum(-1, keepdims=True) * n
            r[:, 1] = np.abs(r[:, 1]) + 1e-3
            r /= np.linalg.norm(r, axis=-1, keepdims=True)
            c, tb = look(p, r)
            ts = (shore - p[:, 2]) / np.maximum(r[:, 2], 1e-3)
            e = p + r * ts[:, None]
            c = np.where(((e[:, 1] < 4.0) & (ts < tb))[:, None], rgb(0.020, 0.016, 0.018), c) + lamps(e[:, 0], e[:, 1])
            cosv = np.clip(-(dw * n).sum(-1), 0, 1)
            light = light + np.minimum(c, 5) * (0.06 + 0.90 * (1 - cosv) ** 4)[:, None]
        out[water] = light / 6 + rgb(0.002, 0.004, 0.008)
    return out.reshape(h, w, 3) * 2.1


def planet(w, h):
    """A ringed planet and its moon."""
    n1, n2, n3 = Noise(91), Noise(92), Noise(93)
    o, d = camera(w, h, (0, 0, 0), 0.0, 0.0, 50)
    sun = unit(-0.80, 0.42, -0.16)

    def noise3(p, n, octaves=7, gain=0.55):
        a = np.abs(p) ** 4
        a = a / a.sum(-1, keepdims=True)
        return (fbm(n, p[..., 1] + 11, p[..., 2] + 5, octaves, gain) * a[..., 0] + fbm(n, p[..., 0] + 31, p[..., 2] + 7, octaves, gain) * a[..., 1]
                + fbm(n, p[..., 0] + 3, p[..., 1] + 23, octaves, gain) * a[..., 2])

    x, y = d[..., 0] / d[..., 2], d[..., 1] / d[..., 2]
    # The nebula: folded clouds of gas, dark dust in front.
    wx = fbm(n1, x * 2.2 + 3, y * 2.2, 5) - 0.5
    wy = fbm(n1, x * 2.2 + 13, y * 2.2 + 8, 5) - 0.5
    g = fbm(n2, x * 1.7 + wx * 1.8 + 4, y * 1.7 + wy * 1.8 + 4, 9, 0.56)
    g2 = fbm(n3, x * 2.4 + wy * 2.2 + 9, y * 2.4 + wx * 2.2, 9, 0.56)
    band = np.exp(-((y * 0.86 - x * 0.5 - 0.10) / 0.34) ** 2)
    dust = smooth(0.44, 0.68, fbm(n3, x * 3.1 - wx * 2.5, y * 3.1 + wy * 2.5 + 40, 8, 0.58))
    gas = smooth(0.40, 0.80, g) * band
    out = rgb(0.0025, 0.0035, 0.008) + gas[..., None] * mix(rgb(0.26, 0.055, 0.16), rgb(0.055, 0.16, 0.36), smooth(0.40, 0.62, g2)) * 0.85
    out = out + (smooth(0.62, 0.86, g) * band)[..., None] * rgb(0.75, 0.42, 0.30) * 0.7
    out = out * (1 - 0.80 * dust * band)[..., None]
    out = out + star_field(d, cells=1300, density=0.0030) * (1.0 - 0.6 * dust * band)[..., None] * 0.8

    centre, r = np.array([0.52, -0.16, 7.4], F), 1.50
    axis = unit(0.34, 0.90, -0.26)

    def sphere(c, rad):
        b = (d * c).sum(-1)
        q = b * b - (c * c).sum() + rad * rad
        return np.where(q > 0, b - np.sqrt(np.maximum(q, 0)), np.inf), np.sqrt(np.maximum((c * c).sum() - b * b, 0))

    t, miss = sphere(centre, r)
    on = np.isfinite(t)
    p = (d[on] * t[on][:, None] - centre) / r
    lat = (p * axis).sum(-1)
    swirl = noise3(p * 2.2, n1, 6) - 0.5
    fine = noise3(p * rgb(5, 9, 5), n2, 7) - 0.5
    f = lat * 5.4 + swirl * 0.85 + fine * 0.40
    bands = 0.5 + 0.5 * np.sin(f * 3.1 + 1.6 * np.sin(f * 1.3))
    c = mix(rgb(0.62, 0.40, 0.23), rgb(0.86, 0.74, 0.56), bands)
    c = mix(c, rgb(0.34, 0.15, 0.085), smooth(0.55, 0.95, 0.5 + 0.5 * np.sin(f * 1.9 + 2.2)) * 0.75)
    c = mix(c, rgb(0.42, 0.50, 0.56), smooth(0.55, 0.95, np.abs(lat)) * 0.6)
    c = c * (0.86 + 0.5 * fine)[..., None]
    sunlit = np.clip((p * sun).sum(-1), -1, 1)
    # The rings' shadow on the clouds.
    k = -(p * axis).sum(-1) / ((sun * axis).sum() + 1e-6)
    s = p + sun * k[:, None]
    sr = np.linalg.norm(s, axis=-1)

    def ring(q):
        b = 0.62 + 0.5 * n3(q * 34, q * 0 + 3) - 0.30 * n3(q * 120, q * 0 + 9)
        return np.clip(b, 0, 1) * smooth(1.32, 1.36, q) * smooth(2.36, 2.30, q) * (1 - 0.92 * smooth(1.90, 1.905, q) * smooth(1.97, 1.965, q)) * (0.45 + 0.55 * smooth(1.45, 1.62, q))
    shade = np.where(k > 0, 1 - 0.75 * ring(sr), 1)
    light = smooth(-0.10, 0.55, sunlit) * np.clip(sunlit + 0.10, 0, 1) * shade
    rim = 1 - np.clip(-(p * d[on]).sum(-1), 0, 1)
    out[on] = c * (light * 1.75)[:, None] * rgb(1.0, 0.95, 0.88) + rgb(0.30, 0.42, 0.62) * (rim ** 3.2 * np.clip(sunlit + 0.28, 0, 1) * 1.0)[:, None] + c * 0.004
    edge = np.exp(-np.maximum(miss - r, 0) / 0.022) * ~on
    pl = d * (d * centre).sum(-1, keepdims=True) - centre
    pl = pl / (np.linalg.norm(pl, axis=-1, keepdims=True) + 1e-6)
    out += (edge * np.clip((pl * sun).sum(-1) + 0.25, 0, 1) * 0.42)[..., None] * rgb(0.40, 0.55, 0.80)
    # The rings.
    tr = (centre * axis).sum() / ((d * axis).sum(-1) + 1e-9)
    q = d * tr[..., None] - centre
    rr = np.linalg.norm(q, axis=-1) / r
    a = ring(rr) * (tr > 0) * (tr < np.where(on, t, np.inf))
    b = (q * sun).sum(-1)
    away = np.linalg.norm(q - sun * b[..., None], axis=-1)
    lum = np.where(b < 0, 0.03 + 0.97 * smooth(r * 0.985, r * 1.03, away), 1.0)
    col = mix(rgb(0.62, 0.50, 0.38), rgb(0.95, 0.86, 0.74), n3(rr * 22, rr * 0 + 1))
    out = out * (1 - a * 0.90)[..., None] + (a * lum * 0.62)[..., None] * col
    # A moon in front.
    mc, mr = np.array([-1.92, 0.78, 5.2], F), 0.20
    tm, _ = sphere(mc, mr)
    on = np.isfinite(tm)
    p = (d[on] * tm[on][:, None] - mc) / mr
    e = 0.02
    b0 = noise3(p * 4, n2, 7, 0.62)
    n = p - 0.55 * np.stack([(noise3((p + rgb(*(e if i == j else 0 for j in range(3)))) * 4, n2, 7, 0.62) - b0) / e for i in range(3)], -1) * 0.25
    n /= np.linalg.norm(n, axis=-1, keepdims=True)
    out[on] = (np.clip((n * sun).sum(-1), 0, 1) * 1.2)[:, None] * mix(rgb(0.34, 0.32, 0.31), rgb(0.66, 0.63, 0.60), b0) + 0.0015
    return out * 1.15


def headland(w, h, map_n=2600):
    """A lighthouse on the cliffs, the sun going down over the sea."""
    size, n1, n2 = 6000.0, Noise(101), Noise(102)

    def height(x, z):
        u = x - size * 0.5 - 40 + 0.10 * (z - 600)
        edge = u + 170 * (fbm(n2, x / 210, z / 210, 8, 0.58) - 0.5)
        body = (0.62 * smooth(-26, 16, edge) + 0.38 * smooth(4, 60, edge)) * smooth(1180, 880, z + 260 * (fbm(n2, x / 330 + 9, z / 330, 5) - 0.5)) * smooth(320, 470, z)
        top = 40 + 60 * smooth(60, 800, u) + 30 * fbm(n1, x / 90, z / 90, 8, 0.55)
        stacks = 0
        for sx, sz, sr, sh in ((-128, 905, 22, 46), (-205, 985, 12, 24), (-64, 815, 14, 30)):
            q = np.hypot(x - size * 0.5 - sx, z - sz) + sr * 1.1 * (fbm(n2, x / 19, z / 19, 5, 0.6) - 0.5)
            stacks = np.maximum(stacks, (sh + 28) * smooth(sr * 1.7, sr * 0.55, q) * (0.72 + 0.5 * fbm(n1, x / 8, z / 8, 4, 0.6)))
        return np.maximum(body * (top + 28), stacks) - 28

    land = Land(bake(map_n, 2000.0, lambda x, z: height(x + size * 0.5 - 1000, z)), 2000.0)
    ox = -(size * 0.5 - 1000)
    sky = Sky((-0.30, 0.055, 0.95), (0.09, 0.16, 0.40), (0.95, 0.46, 0.24), (2.0, 0.78, 0.22), (1, 0.58, 0.22), 26, 0.56,
              (1.55, 0.74, 0.44), (0.26, 0.21, 0.34), 57, cirrus=0.6, disc_size=0.0005)
    o, d = camera(w, h, (size * 0.5 - 92 + ox, 17, 330), 0.02, 0.055, 58)
    sl, kl = rgb(4.0, 1.75, 0.62), rgb(0.36, 0.33, 0.50)
    lx, lz = size * 0.5 + 62 + ox, 800.0
    ly = float(land.look(land.h, np.array([lx], F), np.array([lz], F))[0]) - 1

    def parts(p):
        x, y, z = p[..., 0], p[..., 1], p[..., 2]
        r = np.hypot(x, z)
        tower = np.maximum(r - (4.3 - 0.052 * y), np.abs(y - 15) - 15)
        deck = np.maximum(r - 4.3, np.abs(y - 30.4) - 0.45)
        lamp = np.maximum(r - 2.0, np.abs(y - 33) - 2.4)
        roof = np.maximum(r * 0.75 + (y - 37.4) * 0.66, 35.2 - y)
        house = box(p - rgb(-13, 3.0, 3), (7.5, 3.2, 5), 0.1)
        ridge = np.maximum(np.abs(p[..., 0] + 13) - 8, np.maximum(np.abs(z - 3) * 0.6 + (y - 10.2) * 0.8, 6.0 - y))
        return np.stack([tower, deck, lamp, roof, house, ridge], -1)

    base, mid = np.array([lx, ly, lz], F), rgb(-5, 17, 0)

    def paint(p, n, dd):
        p = p + mid
        k = parts(p).argmin(-1)
        y = p[..., 1]
        white, red = rgb(0.72, 0.70, 0.66), rgb(0.50, 0.05, 0.035)
        c = np.array([white, rgb(0.10, 0.10, 0.11), white, red, white, rgb(0.23, 0.10, 0.07)], F)[k]
        c = np.where(((k == 0) & (np.floor(y / 6) % 2 == 1))[..., None], red, c)
        q = c * (sl * np.clip((n * sky.sun).sum(-1), 0, 1)[..., None] + kl * (0.75 + 0.25 * n[..., 1])[..., None])
        x = p[..., 0]
        win = (k == 4) & (np.abs(y - 3.4) < 0.9) & (np.abs(np.abs(x + 13) - 3.5) < 0.9)
        q = np.where(win[..., None], rgb(3.2, 1.7, 0.6), q)
        return np.where((k == 2)[..., None], rgb(9.0, 6.4, 3.0), q)

    things = solid(lambda p: parts(p + mid).min(-1) * 0.9, paint, base + mid, 26)
    n3 = Noise(103)

    def col(x, y, z, n, hol, dist):
        f = fbm(n3, x / 40, z / 40, 5)
        rock = mix(rgb(0.10, 0.075, 0.062), rgb(0.34, 0.26, 0.20), smooth(0.25, 0.75, fbm(n3, x / 26 + z / 34, y / 2.6 + x / 30, 6, 0.6)))
        grass = mix(rgb(0.10, 0.115, 0.035), rgb(0.19, 0.16, 0.06), fbm(n3, x / 9, z / 9, 4)) * (0.6 + 0.8 * fbm(n3, x / 1.6, z / 1.6, 2))[..., None]
        return mix(rock, grass, smooth(0.55, 0.78, n[..., 1] + 0.2 * (f - 0.5)) * smooth(12, 22, y))

    water = dict(level=0.0, wave=0.17, deep=(0.010, 0.032, 0.045), glint=1.3, calm=4000.0, scale=(0.040, 0.105), mirror=0.95, seed=104)
    return land_scene(land, o, d, sky, col, sl, kl, water, 1 / 5200.0, things=things)


def forest(w, h):
    """Pine woods in the morning mist, the sun behind them."""
    n1 = Noise(111)
    y, x = np.mgrid[0:h, 0:w].astype(F)
    u, v = x / h, 1 - y / h
    sx, sy = 1.12, 0.66
    q = np.hypot(u - sx, v - sy)
    out = mix(rgb(0.95, 0.62, 0.36), rgb(0.30, 0.42, 0.55), smooth(0.35, 1.0, v)) * 0.9 + rgb(1.5, 0.85, 0.40) * np.exp(-q * 2.6)[..., None] + rgb(9, 6, 3.2) * smooth(0.060, 0.050, q)[..., None]
    wisp = fbm(n1, u * 1.6 + 2, v * 7, 6, 0.55)
    out = out * (0.86 + 0.34 * wisp)[..., None]
    rng = np.random.default_rng(12)
    layers = 8
    for k in range(layers):
        near = k / (layers - 1)
        ridge = 0.56 - 0.40 * near + (0.15 - 0.07 * near) * (fbm(n1, u * (1.1 + 0.6 * near) + 13 * k, u * 0 + 3.3 * k, 4) - 0.5) * 2.2
        scale = 0.045 + 0.40 * near ** 1.9
        mask = Image.new("L", (w * 2, h * 2), 0)
        dr = ImageDraw.Draw(mask)
        px = -0.1
        while px < w / h + 0.1:
            tall = scale * rng.uniform(0.62, 1.15)
            gx = int(np.clip(px * h, 0, w - 1))
            foot = float(ridge[0, gx]) - scale * 0.25
            cx, by = px * h * 2, (1 - foot) * h * 2
            hh = tall * h * 2
            tiers = int(9 + 16 * near)
            lean = rng.uniform(-0.01, 0.01) * hh
            pts_l, pts_r = [], []
            for t in range(tiers):
                f = t / tiers
                wid = hh * (0.015 + 0.165 * f ** 0.88)
                yy = by - hh * (1 - f)
                pts_l += [(cx - wid * rng.uniform(0.75, 1.12) + lean * (1 - f), yy + hh * 0.055), (cx - wid * 0.38 + lean * (1 - f), yy + hh * 0.040)]
                pts_r += [(cx + wid * rng.uniform(0.75, 1.12) + lean * (1 - f), yy + hh * 0.055), (cx + wid * 0.38 + lean * (1 - f), yy + hh * 0.040)]
            dr.polygon([(cx + lean, by - hh)] + pts_r + [(cx + wid * 0.2, by + hh), (cx - wid * 0.2, by + hh)] + pts_l[::-1], fill=255)
            px += tall * rng.uniform(0.13, 0.30)
        a = np.asarray(mask.resize((w, h), Image.LANCZOS), F) / 255
        a = np.maximum(a, smooth(-0.05 * near - 0.012, 0.03 * near, ridge + scale * (0.42 * near - 0.24) - v))
        haze = mix(rgb(0.96, 0.66, 0.42), rgb(0.40, 0.46, 0.52), smooth(0.1, 0.9, np.abs(u - sx)))
        dark = rgb(0.012, 0.022, 0.018)
        col = mix(haze * (0.62 + 0.5 * wisp)[..., None], np.broadcast_to(dark, haze.shape), 0.10 + 0.90 * near ** 0.62)
        fog = smooth(0.10 + 0.16 * near, -0.05, v - ridge + scale * 0.9) * (0.80 - 0.80 * near)
        col = mix(col, haze * 0.9, fog * (0.6 + 0.6 * wisp))
        out = mix(out, col, a)
        beam = np.exp(-q * 1.6) * (1 - near) * 0.10
        out = out + beam[..., None] * rgb(1.3, 0.8, 0.42)
    # Shafts of light from the sun.
    ang = np.arctan2(v - sy, u - sx)
    shafts = smooth(0.45, 0.78, n1(ang * 21 + 5, q * 0.6)) * np.exp(-q * 2.0) * smooth(0.05, 0.3, q) * smooth(0.1, -0.2, v - sy)
    return out + shafts[..., None] * rgb(0.10, 0.065, 0.035)


# ---------------------------------------------------------------------------------------------------------------
# A living room, for the real room behind the screens (light by path tracing)
# ---------------------------------------------------------------------------------------------------------------
ROOM_X, ROOM_Y0, ROOM_Y1 = 1.30, -0.95, 0.78  # what the picture covers: x / distance, y / distance


def room_things():
    """Boxes (lo, hi, brightness, texture) and balls (centre, radii, brightness). Metres, the viewer's eyes at 0."""
    B, E = [], []

    def b(x0, x1, y0, y1, z0, z1, c, tex=0):
        B.append(((x0, y0, z0), (x1, y1, z1), c, tex))

    f = -1.20  # the floor
    # Sideboard under the wall, on short legs, with things on it.
    b(-1.55, 1.05, f + 0.16, f + 0.72, 4.02, 4.46, 0.34, 3)
    for x in (-1.48, -0.2, 0.93):
        b(x, x + 0.05, f, f + 0.16, 4.08, 4.13, 0.12)
    b(-1.45, -1.40, f + 0.72, f + 1.03, 4.18, 4.40, 0.55), b(-1.39, -1.33, f + 0.72, f + 1.00, 4.18, 4.40, 0.22), b(-1.32, -1.28, f + 0.72, f + 1.05, 4.18, 4.40, 0.70)
    b(-1.27, -1.20, f + 0.72, f + 0.98, 4.18, 4.40, 0.38)
    E.append(((0.78, f + 0.86, 4.24), (0.11, 0.15, 0.11), 0.62))
    # A bookcase on the right.
    x0, x1, z0, z1 = 1.62, 2.52, 4.10, 4.46
    b(x0, x0 + 0.04, f, f + 2.05, z0, z1, 0.60), b(x1 - 0.04, x1, f, f + 2.05, z0, z1, 0.60), b(x0, x1, f, f + 2.05, z1 - 0.02, z1, 0.45)
    rng = np.random.default_rng(6)
    for k in range(6):
        y = f + 0.06 + k * 0.392
        b(x0, x1, y - 0.03, y, z0, z1, 0.60)
        if k == 5:
            break
        x = x0 + 0.06
        end = x1 - 0.06 - (0.30 if k in (1, 3) else 0.0)
        while x < end - 0.05:
            w = rng.uniform(0.022, 0.055)
            b(x, x + w - 0.003, y, y + rng.uniform(0.20, 0.31), z0 + 0.03 + rng.uniform(0, 0.03), z1 - 0.03, float(rng.choice([0.10, 0.18, 0.30, 0.45, 0.62, 0.75])))
            x += w
        if k == 1:
            E.append(((x1 - 0.20, y + 0.10, z0 + 0.17), (0.09, 0.10, 0.09), 0.70))
        if k == 3:
            b(x1 - 0.30, x1 - 0.08, y, y + 0.17, z0 + 0.05, z0 + 0.25, 0.30)
    # An armchair on the right, a sofa's end on the left.
    b(1.55, 2.40, f + 0.12, f + 0.42, 2.55, 3.35, 0.40), b(1.55, 1.72, f + 0.12, f + 0.62, 2.50, 3.35, 0.36), b(2.23, 2.40, f + 0.12, f + 0.62, 2.50, 3.35, 0.36)
    b(1.60, 2.36, f + 0.30, f + 0.95, 3.22, 3.42, 0.38)
    b(1.74, 2.21, f + 0.43, f + 0.53, 2.52, 3.20, 0.46)
    b(-2.52, -1.72, f + 0.10, f + 0.42, 1.75, 3.75, 0.24), b(-2.52, -2.24, f + 0.10, f + 0.86, 1.75, 3.75, 0.22), b(-2.52, -1.70, f + 0.10, f + 0.62, 3.62, 3.84, 0.22)
    b(-2.24, -1.70, f + 0.43, f + 0.54, 1.78, 2.68, 0.29), b(-2.24, -1.70, f + 0.43, f + 0.54, 2.71, 3.60, 0.29)
    b(-2.24, -2.12, f + 0.55, f + 0.88, 3.20, 3.58, 0.66), b(-2.24, -2.13, f + 0.55, f + 0.83, 2.78, 3.12, 0.42)
    # Rug, low table, a mug, a book, a remote.
    b(-1.45, 1.35, f, f + 0.015, 1.55, 3.55, 0.55, 2)
    b(-0.62, 0.62, f + 0.36, f + 0.40, 2.05, 2.72, 0.46, 3)
    for x in (-0.58, 0.53):
        for z in (2.09, 2.63):
            b(x, x + 0.05, f, f + 0.36, z, z + 0.05, 0.20)
    b(-0.40, -0.08, f + 0.40, f + 0.425, 2.28, 2.50, 0.72), b(-0.37, -0.10, f + 0.425, f + 0.445, 2.30, 2.48, 0.28)
    E.append(((0.30, f + 0.445, 2.36), (0.042, 0.050, 0.042), 0.80))
    # A plant in a pot beside the sofa's end, a floor lamp by the armchair.
    E.append(((-2.05, f + 0.17, 4.12), (0.17, 0.18, 0.17), 0.66))
    for k in range(26):  # long upright leaves
        a, r = rng.uniform(0, 2 * math.pi), 0.13 * math.sqrt(rng.uniform(0, 1))
        tall = rng.uniform(0.55, 1.15)
        E.append(((-2.05 + 1.5 * r * math.cos(a), f + 0.28 + tall / 2, 4.12 + r * math.sin(a)), (rng.uniform(0.022, 0.036), tall / 2, 0.012), float(rng.uniform(0.14, 0.42))))
    b(1.33, 1.35, f, f + 1.50, 3.94, 3.96, 0.12)
    E.append(((1.34, f + 0.015, 3.95), (0.16, 0.02, 0.16), 0.12))
    E.append(((1.34, f + 1.60, 3.95), (0.17, 0.17, 0.17), -2.2))  # (< 0: it shines)
    # Two framed pictures.
    b(-1.30, -0.62, 0.42, 0.90, 4.47, 4.50, 0.10), b(-1.26, -0.66, 0.46, 0.86, 4.46, 4.475, 0.70, 4)
    b(0.55, 1.05, 0.30, 0.95, 4.47, 4.50, 0.10), b(0.59, 1.01, 0.34, 0.91, 4.46, 4.475, 0.66, 5)
    # Skirting board, curtain at the window (left wall).
    b(-2.6, 2.6, f, f + 0.09, 4.48, 4.5, 0.72)
    for k in range(9):
        E.append(((-2.55, 0.05, 3.42 + 0.055 * k), (0.05, 1.6, 0.032), 0.70))
    return B, E


def room_part(args):
    w, h, spp, seed = args
    rng = np.random.default_rng(seed)
    B, E = room_things()
    lo, hi = np.array([q[0] for q in B], F), np.array([q[1] for q in B], F)
    bc = np.array([q[2] for q in B] + [q[2] for q in E] + [0.0], F)
    tex = np.array([q[3] for q in B] + [0] * len(E), np.int32)
    ec, er = np.array([q[0] for q in E], F), np.array([q[1] for q in E], F)
    rl, rh = np.array([-2.6, -1.2, -1.6], F), np.array([2.6, 1.30, 4.5], F)
    win = (-2.6, (-0.35, 0.95), (1.1, 3.35))  # the window: x, y, z
    n1 = Noise(121)
    # Things near each other are only looked at by the rays that come near them.
    all_lo, all_hi = np.concatenate([lo, ec - er]), np.concatenate([hi, ec + er])
    mid, left, groups = (all_lo + all_hi) / 2, set(range(len(all_lo))), []
    for x0, x1, z0, z1 in ((1.5, 2.6, 3.9, 4.6), (-2.6, -1.6, 3.8, 4.4), (-1.6, 1.5, 3.9, 4.6), (1.4, 2.6, 2.0, 3.6), (-2.6, -1.5, 1.0, 3.9), (-1.6, 1.5, 1.0, 3.7), (-9, 9, -9, 9)):
        m = [i for i in sorted(left) if x0 <= mid[i, 0] <= x1 and z0 <= mid[i, 2] <= z1]
        left -= set(m)
        if m:
            groups.append((all_lo[m].min(0) - 1e-3, all_hi[m].max(0) + 1e-3, m))

    def meet(o, d, far=None, any_hit=False):
        t = np.full(o.shape[0], np.inf, F) if far is None else far.copy()
        k = np.full(o.shape[0], -1, np.int32)
        inv = 1 / np.where(np.abs(d) < 1e-7, 1e-7, d)
        for g_lo, g_hi, members in groups:
            a, b = (g_lo - o) * inv, (g_hi - o) * inv
            tn, tf = np.minimum(a, b).max(-1), np.maximum(a, b).min(-1)
            w = np.flatnonzero((tn < tf) & (tf > 0) & (tn < t))
            if not w.size:
                continue
            ow, dw, iw, tt, kk = o[w], d[w], inv[w], t[w], k[w]
            for i in members:
                if i < len(B):
                    a, b = (lo[i] - ow) * iw, (hi[i] - ow) * iw
                    tn, tf = np.minimum(a, b).max(-1), np.maximum(a, b).min(-1)
                    on = (tn < tf) & (tn > 1e-3) & (tn < tt)
                else:
                    p, q = (ow - ec[i - len(B)]) / er[i - len(B)], dw / er[i - len(B)]
                    a, b, c = (q * q).sum(-1), (p * q).sum(-1), (p * p).sum(-1) - 1
                    s = b * b - a * c
                    tn = (-b - np.sqrt(np.maximum(s, 0))) / a
                    on = (s > 0) & (tn > 1e-3) & (tn < tt)
                tt[on], kk[on] = tn[on], i
            t[w], k[w] = tt, kk
        return t, k

    def surface(o, d):
        t, k = meet(o, d)
        with np.errstate(divide="ignore", invalid="ignore"):
            inv = 1 / np.where(np.abs(d) < 1e-7, 1e-7, d)
            wall = np.maximum((rl - o) * inv, (rh - o) * inv)
        tw = wall.min(-1)
        on = tw < t
        t = np.where(on, tw, t)
        p = o + d * t[:, None]
        n = np.zeros_like(d)
        ax = wall.argmin(-1)
        i = np.flatnonzero(on)
        n[i, ax[i]] = -np.sign(d[i, ax[i]])
        c = np.full(t.shape, 0.70, F)
        c[on & (ax == 1) & (d[:, 1] > 0)] = 0.80
        fl = on & (ax == 1) & (d[:, 1] < 0)
        if fl.any():  # boards
            x, z = p[fl, 0], p[fl, 2]
            row = np.floor(x / 0.135)
            along = z + 0.83 * ((row * 0.618) % 1) * 2
            piece = np.floor(along / 1.25)
            q = n1(row * 0.37 + 0.5, piece * 0.71 + 0.3)
            grain = fbm(n1, x * 34, z * 2.2 + row * 3, 4)
            gap = (np.abs((x / 0.135) % 1 - 0.5) > 0.485) | (np.abs((along / 1.25) % 1 - 0.5) > 0.498)
            c[fl] = (0.20 + 0.14 * q + 0.13 * grain) * np.where(gap, 0.45, 1)
        shine = np.zeros(t.shape, F)
        x, y, z = p[:, 0], p[:, 1], p[:, 2]
        w_on = on & (ax == 0) & (d[:, 0] < 0) & (y > win[1][0]) & (y < win[1][1]) & (z > win[2][0]) & (z < win[2][1])
        bar = (np.abs(z - 2.22) < 0.03) | (np.abs(y - 0.42) < 0.02)
        shine[w_on & ~bar] = 7.0 + 3 * smooth(0, 0.9, y[w_on & ~bar])
        bx = (~on) & (k < len(B)) & (k >= 0)
        if bx.any():
            j = k[bx]
            a, b = (lo[j] - o[bx]) * inv[bx], (hi[j] - o[bx]) * inv[bx]
            f = np.minimum(a, b).argmax(-1)
            m = np.zeros((j.size, 3), F)
            m[np.arange(j.size), f] = -np.sign(d[bx][np.arange(j.size), f])
            n[bx] = m
            cc = bc[j]
            u, v, ww = p[bx, 0], p[bx, 1], p[bx, 2]
            tx = tex[j]
            wood = 0.75 + 0.5 * fbm(n1, u * 3, v * 40 + ww * 22, 4)
            door = (np.abs((u + 1.55) / 0.65 % 1 - 0.5) > 0.485) & (f == 2)
            cc = np.where(tx == 3, cc * wood * np.where(door, 0.4, 1), cc)
            e = np.minimum(np.minimum(u + 1.45, 1.35 - u), np.minimum(ww - 1.55, 3.55 - ww))
            rug = np.where(e < 0.10, 0.20, np.where(e < 0.14, 0.62, np.where(np.abs(((u + ww) * 3.2) % 1 - 0.5) + np.abs(((u - ww) * 3.2) % 1 - 0.5) < 0.34, 0.26, 0.50)))
            cc = np.where(tx == 2, rug * (0.85 + 0.3 * n1(u * 60, ww * 60)), cc)
            hills = np.where(v < 0.60 + 0.10 * np.sin(u * 6) + 0.03 * np.sin(u * 17), 0.18, np.where(v < 0.68 + 0.05 * np.sin(u * 9 + 1), 0.36, 0.74))
            cc = np.where(tx == 4, hills, cc)
            disc = np.where(np.hypot(u - 0.80, v - 0.68) < 0.12, 0.16, np.where(np.abs(v - 0.50) < 0.008, 0.2, 0.72))
            c[bx] = np.where(tx == 5, disc, cc)
        el = (~on) & (k >= len(B))
        if el.any():
            j = k[el] - len(B)
            m = (p[el] - ec[j]) / (er[j] ** 2)
            n[el] = m / np.linalg.norm(m, axis=-1, keepdims=True)
            cc = bc[k[el]]
            shine[el] = np.where(cc < 0, -cc * 1.0, 0)
            c[el] = np.abs(np.where(cc < 0, 0.8, cc))
        return p, n, c, shine

    total = np.zeros(w * h, np.float64)
    yy, xx = np.mgrid[0:h, 0:w]
    xx, yy = xx.ravel(), yy.ravel()
    for _ in range(spp):
        u = ((xx + rng.random(xx.size)) / w * 2 - 1) * ROOM_X
        v = ROOM_Y1 - (yy + rng.random(xx.size)) / h * (ROOM_Y1 - ROOM_Y0)
        d = np.stack([u, v, np.ones_like(u)], -1).astype(F)
        d /= np.linalg.norm(d, axis=-1, keepdims=True)
        o, through = np.zeros_like(d), np.ones(xx.size, F)
        for depth in range(4):
            p, n, c, shine = surface(o, d)
            total += through * (shine if depth == 0 else np.where(shine < 4, np.minimum(shine, 1.2), 0))  # (the window: sampled below)
            through = through * c
            # Straight to a place on the window, or to the lamp's.
            r = rng.random((p.shape[0], 3)).astype(F)
            q = np.stack([np.full(p.shape[0], win[0] + 0.001), win[1][0] + r[:, 0] * (win[1][1] - win[1][0]), win[2][0] + r[:, 1] * (win[2][1] - win[2][0])], -1).astype(F)
            e = q - p
            L = np.linalg.norm(e, axis=-1)
            e /= L[:, None]
            cos1, cos2 = (n * e).sum(-1), -e[:, 0]
            good = (cos1 > 0) & (cos2 > 0)
            g_ = np.where(good, cos1 * cos2 / (math.pi * L * L) * 1.30 * 2.25 * 8.5, 0)
            _, k = meet(p + n * 2e-3, e, (L * 0.999).astype(F))
            total += through * np.where(k < 0, np.minimum(g_, 9 if depth == 0 else 2.0), 0)
            a, z = rng.random(p.shape[0]) * 2 * math.pi, rng.random(p.shape[0]) * 2 - 1
            s = np.sqrt(1 - z * z)
            d = n + np.stack([s * np.cos(a), s * np.sin(a), z], -1).astype(F) * 0.999
            d /= np.linalg.norm(d, axis=-1, keepdims=True)
            o = p + n * 2e-3
    return total.reshape(h, w) / spp


def room(out, w=1000, spp=64):
    h = int(w * (ROOM_Y1 - ROOM_Y0) / (2 * ROOM_X))
    jobs = 8
    with ProcessPoolExecutor(min(jobs, os.cpu_count() or 1)) as pool:
        light = sum(pool.map(room_part, [(w, h, spp // jobs, 900 + k) for k in range(jobs)])) / jobs
    # The headset's own cameras: black and white, soft, a little noise.
    small = np.asarray(Image.fromarray(light.astype(F)).filter(ImageFilter.MedianFilter(3)), F)
    light = np.where(light > small * 1.35 + 0.02, small, light)  # (single bright specks of the light's sampling)
    light = blur(light[..., None], 1)[..., 0]
    p = film(light[..., None] * 1.25)[..., 0]
    p = p + np.random.default_rng(4).normal(0, 0.010, p.shape)
    to_image(np.repeat(p[..., None], 3, -1)).save(os.path.join(out, "room.ppm"))


# ---------------------------------------------------------------------------------------------------------------
# A regatta for the interlaced recording: 1920 x 1080, 25 pictures a second, each made of two fields
# ---------------------------------------------------------------------------------------------------------------
def boat_layer(scale):
    """A sailing boat, drawn large. Returns RGBA (straight) and its size in picture points."""
    k = 3
    W, H = int(760 * scale), int(900 * scale)
    im = Image.new("RGBA", (W * k, H * k), (0, 0, 0, 0))
    dr = ImageDraw.Draw(im)
    s = scale * k
    P = lambda pts: [(x * s, y * s) for x, y in pts]

    def curve(a, b, c, n=26):
        return [((1 - t) ** 2 * a[0] + 2 * t * (1 - t) * b[0] + t * t * c[0], (1 - t) ** 2 * a[1] + 2 * t * (1 - t) * b[1] + t * t * c[1])
                for t in np.linspace(0, 1, n)]

    def shaded(outline, left, right, top_dark=0.0):
        """A panel whose light runs from left to right."""
        mask = Image.new("L", im.size, 0)
        ImageDraw.Draw(mask).polygon(P(outline), fill=255)
        xs = [p[0] * s for p in outline]
        t = np.clip((np.arange(im.size[0]) - min(xs)) / (max(xs) - min(xs)), 0, 1)[None, :, None]
        t = 0.5 - 0.5 * np.cos(t * math.pi)
        col = np.broadcast_to(np.array(left, F) * (1 - t) + np.array(right, F) * t, (im.size[1], im.size[0], 3)).copy()
        col *= 1 - top_dark * (1 - np.arange(im.size[1]) / im.size[1])[:, None, None]
        im.paste(to_image(col / 255), (0, 0), mask)

    mast = 372
    main = [(mast + 5, 48)] + curve((mast + 5, 48), (mast + 218, 430), (mast + 262, 706)) + curve((mast + 262, 706), (mast + 130, 728), (mast + 8, 712))
    jib = [(mast - 6, 118)] + curve((mast - 6, 118), (mast - 40, 480), (mast - 20, 700)) + curve((mast - 20, 700), (mast - 120, 730), (mast - 252, 728))
    shaded(main, (252, 250, 244), (196, 204, 216))
    shaded(jib, (214, 40, 34), (150, 20, 24))
    for f in (0.20, 0.40, 0.60, 0.80):  # seams and battens
        y = 48 + 664 * f
        x1 = mast + 5 + (0.60 * f + 0.38 * f * f) * 262
        dr.line(P([(mast + 6, y), (x1, y + 10)]), fill=(150, 158, 172), width=max(1, int(2.2 * s)))
    font = ImageFont.truetype(os.path.join(FONTS, "Inter-SemiBold.ttf"), int(78 * s))
    dr.text((mast * s + 36 * s, 396 * s), "27", font=font, fill=(36, 37, 40))
    dr.ellipse([(mast + 40) * s, 300 * s, (mast + 104) * s, 364 * s], outline=(36, 37, 40), width=int(9 * s))
    dr.line(P([(mast, 30), (mast, 770)]), fill=(58, 60, 66), width=int(9 * s))
    dr.line(P([(mast, 722), (mast + 276, 724)]), fill=(70, 72, 78), width=int(9 * s))
    for a, b in (((mast, 34), (92, 772)), ((mast, 34), (690, 768)), ((mast, 250), (mast + 58, 768)), ((mast, 250), (mast - 52, 768))):
        dr.line(P([a, b]), fill=(44, 46, 52), width=max(1, int(2.4 * s)))
    hull = [(70, 768)] + curve((70, 768), (390, 790), (704, 762)) + [(676, 838)] + curve((676, 838), (380, 868), (150, 846))
    shaded(hull, (24, 46, 92), (44, 82, 148))
    dr.line(P([(74, 771)] + curve((74, 771), (390, 793), (703, 765))), fill=(240, 240, 236), width=int(8 * s))
    dr.line(P(curve((122, 826), (390, 852), (684, 816))), fill=(205, 60, 40), width=int(6 * s))
    dr.polygon(P([(300, 768), (320, 742), (470, 742), (500, 772)]), fill=(236, 236, 230))
    for x in (340, 385, 430):
        dr.rounded_rectangle([x * s, 748 * s, (x + 26) * s, 762 * s], 5 * s, fill=(30, 40, 60))
    for x, c in ((560, (224, 150, 30)), (612, (206, 54, 44)), (250, (224, 150, 30))):  # the crew, far away
        dr.rounded_rectangle([x * s, 728 * s, (x + 26) * s, 774 * s], 11 * s, fill=c)
        dr.ellipse([(x + 4) * s, 704 * s, (x + 23) * s, 728 * s], fill=(60, 44, 38))
    return im.resize((W, H), Image.LANCZOS)


def regatta(out, pictures=6):
    """Writes the recording as YUV 4:2:0 fields woven into pictures (regatta.yuv), top field first."""
    w, h = 1920, 1080
    n = Noise(131)
    size = 2000.0

    def height(x, z):
        return smooth(1300, 1900, z) * (150 * eroded(n, x / 520 + 3, z / 520, 9) + 26) - 14

    land = Land(bake(900, size, height), size)
    sky = Sky((-0.55, 0.50, -0.60), (0.10, 0.26, 0.60), (0.60, 0.74, 0.88), (0.3, 0.25, 0.2), (1, 0.95, 0.86), 0, 0.50,
              (1.35, 1.35, 1.36), (0.60, 0.66, 0.76), 71)
    wide = 2300
    o, d = camera(wide, h, (1000, 7.5, 60), 0.0, 0.035, 62)
    n3 = Noise(133)

    def col(x, y, z, nn, hol, dist):
        return mix(rgb(0.095, 0.115, 0.045), rgb(0.030, 0.055, 0.022), smooth(0.35, 0.65, fbm(n3, x / 14, z / 14, 6)))

    water = dict(level=0.0, wave=0.24, deep=(0.010, 0.055, 0.085), glint=0.5, calm=900.0, scale=(0.09, 0.22), mirror=0.9, seed=134)
    back = grade(land_scene(land, o, d, sky, col, rgb(3.0, 2.8, 2.45), rgb(0.42, 0.52, 0.70), water, 1 / 2600.0), 0.95, 1.12, 0, 0.0)
    big, small = boat_layer(1.0), boat_layer(0.42)
    # (A boat's picture on the water, broken by the waves.)
    back = Image.fromarray((back * 255 + 0.5).astype(np.uint8))

    def shift(layer, x):
        """The layer moved by a part of a picture point."""
        i = math.floor(x)
        return layer.transform(layer.size, Image.AFFINE, (1, 0, i - x, 0, 1, 0), Image.BICUBIC), i

    def moment(t):
        """The view at `t` fields: the camera follows a little, the boats sail."""
        f, i = shift(back, 0.0)
        pan = 60 + 3.0 * t
        f = back.transform((w, h), Image.AFFINE, (1, 0, pan, 0, 1, 0), Image.BICUBIC)
        for layer, x0, y0, speed in ((small, 1310, 330, 3.0), (big, 565, 62, 10.0)):
            l, i = shift(layer, x0 + speed * t)
            wet = l.transpose(Image.FLIP_TOP_BOTTOM)
            a = np.asarray(wet, F).copy()
            hh = a.shape[0]
            for y in range(hh):
                a[y] = np.roll(a[y], int(round(9 * math.sin(y * 0.30) * (0.3 + y / 300) + 4 * math.sin(y * 0.83))), 0)
            a[..., 3] *= (0.42 * np.clip(1 - np.arange(hh) / (hh * 0.42), 0, 1))[:, None]
            foot = int(y0 + hh * 0.948)
            f.paste(Image.fromarray(a.astype(np.uint8), "RGBA").convert("RGB"), (i, foot - int(hh * 0.052)), Image.fromarray(a[..., 3].astype(np.uint8)))
            f.paste(l.convert("RGB"), (i, y0), l.getchannel("A"))
        return np.asarray(f, F) / 255

    def field(t):
        """What the camera collects for a field: open for half of it, each line with a part of its neighbours."""
        f = sum(moment(t + q) for q in (0.0, 0.17, 0.33, 0.5)) / 4
        f = np.pad(f, ((1, 1), (1, 1), (0, 0)), "edge")
        f = (f[:, :-2] + 2 * f[:, 1:-1] + f[:, 2:]) / 4
        return (f[:-2] + 2 * f[1:-1] + f[2:]) / 4

    noise = np.random.default_rng(8)
    with open(os.path.join(out, "regatta.yuv"), "wb") as fp:
        for k in range(pictures):
            a, b = field(2 * k), field(2 * k + 1)
            p = a.copy()
            p[1::2] = b[1::2]
            p = np.clip(p + noise.normal(0, 0.002, p.shape), 0, 1)
            y = 16 + 219 * (p @ np.array([0.2126, 0.7152, 0.0722]))
            u = 128 + 224 * (p @ np.array([-0.1146, -0.3854, 0.5]))
            v = 128 + 224 * (p @ np.array([0.5, -0.4542, -0.0458]))

            def half(c):  # (4:2:0 of an interlaced picture: every field's own chroma lines)
                c = (c[:, 0::2] + c[:, 1::2]) / 2
                r = np.empty((h // 2, w // 2))
                r[0::2] = (c[0::4] * 3 + c[2::4]) / 4
                r[1::2] = (c[1::4] + c[3::4] * 3) / 4
                return r
            for c in (y, half(u), half(v)):
                fp.write(np.clip(c + 0.5, 0, 255).astype(np.uint8).tobytes())


# ---------------------------------------------------------------------------------------------------------------
# Record covers
# ---------------------------------------------------------------------------------------------------------------
def words(im, title, artist, where="bottom", fill=(255, 255, 255), size=58):
    w, h = im.size
    dr = ImageDraw.Draw(im)
    big, small = (ImageFont.truetype(os.path.join(FONTS, "Inter-SemiBold.ttf"), size), ImageFont.truetype(os.path.join(FONTS, "Inter-Medium.ttf"), int(size * 0.46)))
    y = h - 60 - size * 1.75 if where == "bottom" else 54
    dr.text((56, y), title, font=big, fill=fill)
    dr.text((59, y + size * 1.25), artist.upper(), font=small, fill=fill)
    return im


def covers(out):
    N = 1000
    y, x = np.mgrid[0:N, 0:N].astype(F) / N
    grain = np.random.default_rng(3).normal(0, 0.012, (N, N, 1)).astype(F)
    made = {}

    def put(name, p, title, artist, **kw):
        made[name] = words(to_image(p + grain), title, artist, **kw)

    n = Noise(141)
    # Folded silk.
    a = fbm(n, x * 1.7, y * 1.7, 4)
    q = fbm(n, x * 1.3 + 2.2 * a + 3, y * 2.1 + 1.6 * a, 5)
    f = 0.5 + 0.5 * np.sin(q * 34)
    p = mix(mix(rgb(0.02, 0.05, 0.16), rgb(0.02, 0.44, 0.56), smooth(0.2, 0.75, q)), rgb(0.98, 0.62, 0.38), smooth(0.55, 0.85, q + 0.2 * (1 - y)))
    put("cover0", p * (0.42 + 0.72 * f ** 0.8)[..., None], "Glass Rivers", "Fjordlight")
    # Lights of a train passing by.
    p = np.broadcast_to(rgb(0.020, 0.018, 0.050), (N, N, 3)).copy()
    rng = np.random.default_rng(15)
    for k in range(90):
        t = rng.uniform(0, 1) ** 1.6
        yy = 0.52 + (rng.uniform(-1, 1)) * 0.42 * (0.12 + 0.9 * x) - 0.05
        s = 0.0008 + 0.006 * t * x
        c = [rgb(1.0, 0.45, 0.12), rgb(1.0, 0.80, 0.45), rgb(0.25, 0.55, 1.0), rgb(1.0, 0.16, 0.26)][k % 4]
        m = np.exp(-((y - yy) / s) ** 2) * smooth(0.0, 0.5, x + 0.4 * n(x * 0 + k, y * 0 + 2))
        p += (m * (0.3 + 0.9 * rng.random()))[..., None] * c * 0.55
        p += (np.exp(-np.abs(y - yy) / (s * 9)) * 0.045 * x)[..., None] * c
    put("cover1", p, "Night Trains", "Velvet Tram")
    # A low sun behind hills.
    p = mix(rgb(0.99, 0.80, 0.52), rgb(0.90, 0.36, 0.26), smooth(0.0, 0.62, y))
    p = mix(p, rgb(1.0, 0.95, 0.80), smooth(0.238, 0.236, np.hypot(x - 0.62, y - 0.42)))
    for k in range(6):
        ridge = 0.50 + 0.085 * k - 0.10 * (fbm(n, x * (1.4 + 0.3 * k) + 7 * k, x * 0 + k, 4) - 0.35) * (1.6 - 0.1 * k)
        p = mix(p, mix(rgb(0.72, 0.25, 0.24), rgb(0.10, 0.055, 0.13), k / 5), smooth(ridge - 0.0015, ridge + 0.0015, y))
    put("cover2", p, "Low Sun", "Paper Comets")
    # Circles.
    p = np.broadcast_to(rgb(0.93, 0.90, 0.83), (N, N, 3)).copy()
    for cx, cy, r, c in ((0.36, 0.38, 0.27, (0.86, 0.26, 0.18)), (0.62, 0.38, 0.27, (0.10, 0.26, 0.46)), (0.49, 0.58, 0.27, (0.94, 0.68, 0.20))):
        p = np.where((np.hypot(x - cx, y - cy) < r)[..., None], p * (rgb(*c) * 1.02), p)
    p = np.asarray(to_image(p).resize((N // 2, N // 2), Image.LANCZOS).resize((N, N), Image.BICUBIC), F) / 255
    put("cover3", p, "Three Rooms", "Marble & Oak", fill=(30, 32, 44), size=52)
    # Tide lines.
    e = fbm(n, x * 2.0 + 20, y * 2.0 + 4, 5)
    l = np.abs((e * 26) % 1 - 0.5) * 2
    p = mix(rgb(0.015, 0.09, 0.13), rgb(0.04, 0.32, 0.36), smooth(0.25, 0.75, e))
    p = mix(p, rgb(0.86, 0.95, 0.90), smooth(0.10, 0.03, l) * 0.9)
    put("cover4", p, "Tidal", "Lumen Choir")
    # Soft lights at night.
    p = mix(rgb(0.10, 0.045, 0.16), rgb(0.025, 0.030, 0.08), y)
    rng = np.random.default_rng(23)
    for k in range(120):
        cx, cy, r = rng.uniform(-0.05, 1.05), rng.normal(0.48, 0.17), rng.uniform(0.018, 0.072)
        c = [rgb(1.0, 0.55, 0.20), rgb(0.95, 0.20, 0.45), rgb(0.30, 0.50, 1.0), rgb(1.0, 0.82, 0.55), rgb(0.25, 0.85, 0.80)][int(rng.integers(0, 5))]
        q = np.hypot(x - cx, y - cy)
        p += (smooth(r, r * 0.94, q) * (0.55 + 0.45 * smooth(r * 0.6, r, q)) * rng.uniform(0.08, 0.36))[..., None] * c
    put("cover5", p, "Small Hours", "The Late Ferry")
    return made


# ---------------------------------------------------------------------------------------------------------------
# What is drawn, and how large
# ---------------------------------------------------------------------------------------------------------------
# name: (scene, width, height, light)
SCENES = {
    "skyward": (skyward, 1920, 1080, dict(exposure=0.95, sat=1.12)),
    "city": (city, 1920, 1080, dict(glow=0.05, vignette=0.15)),
    "planet": (planet, 1920, 1080, dict(vignette=0.1)),
    "headland": (headland, 1920, 1080, dict(exposure=0.80, sat=1.08)),
    "coast": (coast, 1920, 1280, dict(exposure=0.95, sat=1.10, vignette=0.12)),
    "balloons": (balloons, 1920, 1080, dict(sat=1.12)),
    "alps": (alps, 1440, 960, dict(exposure=0.95, sat=1.12)),
    "dunes": (dunes, 1440, 960, dict(exposure=0.80, sat=1.05)),
    "aurora": (aurora, 1440, 960, dict(exposure=0.75, vignette=0.15)),
    "aurora190": (partial(aurora, fisheye=5120), 1600, 1600, dict(exposure=0.75, vignette=0)),
    "forest": (forest, 1440, 960, dict(exposure=0.9)),
}


def draw(job):
    name, out = job
    if name == "regatta":
        regatta(out)
    elif name == "covers":
        for k, im in covers(out).items():
            im.save(os.path.join(out, k + ".ppm"))
    else:
        scene, w, h, light = SCENES[name]
        c = scene(w, h)
        if name == "headland":  # the HDR film: the light itself (hdr.jpg)
            bloom(c, 0.02).astype(F).tofile(os.path.join(out, "headland.rgbf"))
        to_image(grade(c, **light)).save(os.path.join(out, name + ".ppm"))
    return name


def jpeg(src, dst):
    os.makedirs(dst, exist_ok=True)
    for f in sorted(os.listdir(src)):
        if not f.endswith(".ppm"):
            continue
        im, path, quality = Image.open(os.path.join(src, f)), os.path.join(dst, f[:-4] + ".jpg"), 90
        while True:
            im.save(path, quality=quality, optimize=True, progressive=True, subsampling=0 if quality > 80 else 2)
            if os.path.getsize(path) <= 350_000 or quality <= 70:
                break
            quality -= 2
        print(f"{path}: {im.size[0]} x {im.size[1]}, {os.path.getsize(path) // 1000} KB, quality {quality}")


def main():
    if len(sys.argv) == 4 and sys.argv[1] == "--jpeg":
        return jpeg(sys.argv[2], sys.argv[3])
    if len(sys.argv) < 2 or sys.argv[1].startswith("-"):
        sys.exit(__doc__)
    out = sys.argv[1]
    os.makedirs(out, exist_ok=True)
    names = sys.argv[2:] or [*SCENES, "regatta", "covers", "room"]
    with ProcessPoolExecutor(int(os.environ.get("PAGE_JOBS", "3"))) as pool:  # (up to 2 GB each)
        for name in pool.map(draw, [(n, out) for n in names if n != "room"]):
            print("drawn:", name, flush=True)
    if "room" in names:
        room(out)
        print("drawn: room", flush=True)


if __name__ == "__main__":
    main()
