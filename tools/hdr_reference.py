#!/usr/bin/env python3
"""Reference numbers for docs/HDR_TO_SDR.md (development tool, not part of the player).

Written from the formulas in the design, independently of the player's C++, so that tests can
compare the two. Standard library only.

    tools/hdr_reference.py            the worked numbers
    tools/hdr_reference.py --curves   error of the design's 1D curve tables against the formulas
    tools/hdr_reference.py --lut      error of 3D tables (rejected, for the record)
    tools/hdr_reference.py --steps    output steps per input code (banding)
    tools/hdr_reference.py --taps     averaging before the conversion (half-size resolve, 180 / 360)
"""
import math
import random
import struct
import sys

# SMPTE ST 2084 / BT.2100 table 4
M1, M2 = 2610 / 16384, 2523 / 4096 * 128
C1, C2, C3 = 3424 / 4096, 2413 / 4096 * 32, 2392 / 4096 * 32
# BT.2100 table 5
HA = 0.17883277
HB, HC = 1 - 4 * HA, 0.5 - HA * math.log(4 * HA)
# BT.2087 (BT.709 -> BT.2020), inverted as in BT.2407
TO709 = ((1.660491, -0.587641, -0.072850),
         (-0.124550, 1.132900, -0.008349),
         (-0.018151, -0.100579, 1.118730))
WHITE = 203.0   # BT.2408 HDR reference white, cd/m2: SDR white
KNEE_D = 0.95   # gamut: distance below the luminance where compression starts (ours)
MMAX = 128.0    # largest linear value (in units of WHITE) the tone curve table covers


def pq_eotf(e):
    p = max(e, 0.0) ** (1 / M2)
    return 10000 * (max(p - C1, 0) / (C2 - C3 * p)) ** (1 / M1)


def pq_inv(nits):
    p = (max(nits, 0) / 10000) ** M1
    return ((C1 + C2 * p) / (1 + C3 * p)) ** M2


def to_scene(v):
    """HLG inverse OETF."""
    return v * v / 3 if v <= 0.5 else (math.exp((v - HC) / HA) + HB) / 12


def to_light(rgb, transfer):
    """Signal R'G'B' -> display light in cd/m2, source primaries."""
    if transfer == "pq":
        return [pq_eotf(v) for v in rgb]
    scene = [to_scene(v) for v in rgb]
    ys = 0.2627 * scene[0] + 0.6780 * scene[1] + 0.0593 * scene[2]
    return [1000 * ys ** 0.2 * v if ys > 0 else 0.0 for v in scene]  # gamma 1.2 at 1000 cd/m2


def eetf(nits, peak):
    """BT.2390 EETF, source black 0, target black 0, target peak WHITE."""
    src = pq_inv(peak)
    e1 = min(pq_inv(nits) / src, 1.0)
    top = pq_inv(WHITE) / src
    ks = 1.5 * top - 0.5
    if e1 > ks:
        t = (e1 - ks) / (1 - ks)
        e1 = ((2 * t**3 - 3 * t**2 + 1) * ks + (t**3 - 2 * t**2 + t) * (1 - ks)
              + (-2 * t**3 + 3 * t**2) * top)
    return pq_eotf(e1 * src)


def srgb_inv(v):
    return 12.92 * v if v <= 0.0031308 else 1.055 * v ** (1 / 2.4) - 0.055


def srgb(v):
    return v / 12.92 if v <= 0.04045 else ((v + 0.055) / 1.055) ** 2.4


def soft_gamut(c):
    """BT.709 linear: a channel far below the luminance (towards or past zero) is compressed, so it
    never goes negative. Only that channel changes."""
    y = 0.2126 * c[0] + 0.7152 * c[1] + 0.0722 * c[2]
    if y <= 1e-6:
        return [0.0, 0.0, 0.0]
    out = []
    for v in c:
        d = (y - v) / y  # 0 = grey, 1 = this channel is zero, above 1 = outside BT.709
        if d > KNEE_D:
            x = (d - KNEE_D) / (1 - KNEE_D)
            v = y * (1 - (KNEE_D + (1 - KNEE_D) * x / (1 + x)))
        out.append(v)
    return out


def convert(rgb, transfer="pq", bt2020=True, peak=1000.0, gain=1.0):
    """Signal R'G'B' in [0,1] -> SDR R'G'B' in [0,1] (sRGB curve)."""
    c = to_light([min(max(v, 0), 1) for v in rgb], transfer)
    if transfer == "hlg":
        peak = 1000.0
    if bt2020:
        c = [sum(TO709[i][j] * c[j] for j in range(3)) for i in range(3)]
    c = [max(v * gain, 0.0) for v in soft_gamut(c)]
    m = max(c)
    if m <= 0:
        return [0.0, 0.0, 0.0]
    scale = eetf(m, peak * gain) / m
    return [srgb_inv(min(v * scale / WHITE, 1.0)) for v in c]


def make_table(n, transfer):
    g = [i / (n - 1) for i in range(n)]
    return [[round(v * 1023) / 1023 for v in convert((r, gr, b), transfer)] for b in g for gr in g for r in g]


def lookup(table, n, rgb):
    pos = [min(max(v, 0), 1) * (n - 1) for v in rgb]
    i = [min(int(p), n - 2) for p in pos]
    f = [p - q for p, q in zip(pos, i)]
    out = [0.0, 0.0, 0.0]
    for corner in range(8):
        d = [(corner >> a) & 1 for a in range(3)]
        w = 1.0
        for a in range(3):
            w *= f[a] if d[a] else 1 - f[a]
        v = table[((i[2] + d[2]) * n + i[1] + d[1]) * n + i[0] + d[0]]
        out = [o + w * x for o, x in zip(out, v)]
    return out


def curves(transfer, peak=1000.0, gain=1.0, n=1024):
    """The four 1D curves of the design (section 3), as the GPU holds them (16-bit float)."""
    def half(v):
        return struct.unpack("e", struct.pack("e", v))[0]
    g = [i / (n - 1) for i in range(n)]
    light = [half(gain * pq_eotf(v) / WHITE if transfer == "pq" else to_scene(v)) for v in g]
    scale = [0.0] + [eetf((u**4 * MMAX) * WHITE, peak * gain) / (u**4 * MMAX * WHITE) for u in g[1:]]
    scale[0] = scale[1]
    return [light, [half(v) for v in scale], [half(srgb_inv(u**4)) for u in g],
            [half(gain * 1000 / WHITE * (u**4) ** 0.2) for u in g]]


def tap(curve, u):
    """Linear filtering between entries; u in [0,1], filter weight kept to 8 bits."""
    x = min(max(u, 0), 1) * (len(curve) - 1)
    i = min(int(x), len(curve) - 2)
    f = round((x - i) * 256) / 256
    return curve[i] * (1 - f) + curve[i + 1] * f


def convert_curves(t, rgb, transfer="pq"):
    light, scale, encode, ootf = t
    c = [tap(light, v) for v in rgb]
    if transfer == "hlg":
        ys = 0.2627 * c[0] + 0.6780 * c[1] + 0.0593 * c[2]
        k = tap(ootf, ys ** 0.25)
        c = [v * k for v in c]
    c = [sum(TO709[i][j] * c[j] for j in range(3)) for i in range(3)]
    c = [max(v, 0.0) for v in soft_gamut(c)]
    k = tap(scale, (max(c) / MMAX) ** 0.25)
    return [tap(encode, min(max(v * k, 0), 1) ** 0.25) for v in c]


def curve_error():
    rnd = random.Random(1)
    points = [[i / 2000] * 3 for i in range(2001)] + [[rnd.random() for _ in range(3)] for _ in range(6000)]
    for transfer, peak in (("pq", 400), ("pq", 1000), ("pq", 4000), ("hlg", 1000)):
        for gain in (0.75, 1.0, 1.5):
            t = curves(transfer, peak, gain)
            err = sorted(max(abs(a - b) * 255 for a, b in zip(convert_curves(t, p, transfer),
                                                               convert(p, transfer, True, peak, gain)))
                         for p in points)
            print(f"{transfer:3} 1D curves, P {peak:4}, g {gain:4}: mean {sum(err)/len(err):.3f}  "
                  f"max {err[-1]:.3f}  (8-bit output codes)")


def lookup_tetra(table, n, rgb):
    """Four fetches: along the grey diagonal only the two grey corners are used."""
    pos = [min(max(v, 0), 1) * (n - 1) for v in rgb]
    i = [min(int(p), n - 2) for p in pos]
    f = [p - q for p, q in zip(pos, i)]
    order = sorted(range(3), key=lambda a: -f[a])
    weights = [1 - f[order[0]], f[order[0]] - f[order[1]], f[order[1]] - f[order[2]], f[order[2]]]
    out = [0.0, 0.0, 0.0]
    for k, w in enumerate(weights):
        v = table[(i[2] * n + i[1]) * n + i[0]]
        out = [o + w * x for o, x in zip(out, v)]
        if k < 3:
            i[order[k]] += 1
    return out


def lut_error():
    rnd = random.Random(1)
    # "picture": colours near grey (chroma up to 0.15 of the signal range); "cube": anything.
    sets = {
        "grey ramp": [[i / 4000] * 3 for i in range(4001)],
        "picture": [[min(max(y + rnd.uniform(-.15, .15), 0), 1) for _ in range(3)]
                    for y in (rnd.uniform(0, .75) for _ in range(20000))],
        "cube": [[rnd.random() for _ in range(3)] for _ in range(20000)],
    }
    for transfer in ("pq", "hlg"):
        for n in (17, 33, 65):
            table = make_table(n, transfer)
            for kind, fn in (("trilinear", lookup), ("tetrahedral", lookup_tetra)):
                for name, points in sets.items():
                    err = sorted(max(abs(a - b) * 255 for a, b in zip(fn(table, n, p), convert(p, transfer)))
                                 for p in points)
                    print(f"{transfer:3} {n:2}^3 {kind:11} {name:9} mean {sum(err)/len(err):.2f}  "
                          f"99% {err[int(len(err)*.99)]:.2f}  max {err[-1]:.2f}  (8-bit output codes)")


def steps():
    for bits, scale in (("8-bit", 219), ("10-bit", 876)):
        for nits in (1, 5, 26, 100, 203, 600):
            e = pq_inv(nits)
            d = convert([e + 1 / scale] * 3)[0] - convert([e] * 3)[0]
            print(f"{bits:6} PQ at {nits:4} cd/m2: one input code = {d * 255:.2f} output codes")


def taps():
    """Sections 3 and 4: what averaging before the conversion does, black against a grey of `white` cd/m2."""
    def code(e):
        return round(convert([e] * 3)[0] * 255)

    for white in (203, 1000):
        for lit, n in ((1, 2), (1, 4)):
            v = [pq_inv(white)] * lit + [0.0] * (n - lit)
            exact = sum(srgb(convert([e] * 3)[0]) for e in v) / n
            limited = [min(e, pq_inv(400)) for e in v]
            print(f"{lit} of {n} at {white:4}: exact {round(srgb_inv(exact) * 255):3}  signal {code(sum(v) / n):3}  "
                  f"4th power {code((sum(e**4 for e in v) / n) ** 0.25):3}  "
                  f"limited to 400: {code((sum(e**4 for e in limited) / n) ** 0.25):3}  "
                  f"SDR code average {round(sum(convert([e] * 3)[0] for e in v) / n * 255):3}")


def worked():
    def row(name, rgb, transfer="pq", **kw):
        out = convert(rgb, transfer, **kw)
        print(f"{name:34} in {' '.join(f'{v:.4f}' for v in rgb)}  out {' '.join(f'{v:.4f}' for v in out)}"
              f"  = {' '.join(str(round(v * 255)) for v in out)}")

    for nits in (0, 0.1, 1, 5, 26, 100, 203, 400, 1000, 10000):
        row(f"PQ grey {nits} cd/m2", [pq_inv(nits)] * 3)
    for name, i in (("red", 0), ("green", 1), ("blue", 2)):
        rgb = [0.0, 0.0, 0.0]
        rgb[i] = pq_inv(203)
        row(f"PQ 2020 {name} 203", rgb)
    row("PQ 2020 red 1000", [pq_inv(1000), 0, 0])
    row("PQ 709-primaries red 203", [pq_inv(203), 0, 0], bt2020=False)
    row("PQ warm (600, 300, 80)", [pq_inv(600), pq_inv(300), pq_inv(80)])
    row("PQ skin-like (90, 60, 45)", [pq_inv(90), pq_inv(60), pq_inv(45)])
    row("PQ grey 203, peak 4000", [pq_inv(203)] * 3, peak=4000.0)
    row("PQ grey 1000, peak 4000", [pq_inv(1000)] * 3, peak=4000.0)
    for nits in (26, 203):
        row(f"PQ grey {nits}, darker (0.75)", [pq_inv(nits)] * 3, gain=0.75)
        row(f"PQ grey {nits}, brighter (1.5)", [pq_inv(nits)] * 3, gain=1.5)
    for v in (0.0, 0.25, 0.5, 0.75, 1.0):
        row(f"HLG grey {v}", [v] * 3, "hlg")
    row("HLG 2020 red 0.75", [0.75, 0, 0], "hlg")


if __name__ == "__main__":
    if "--curves" in sys.argv:
        curve_error()
    elif "--lut" in sys.argv:
        lut_error()
    elif "--taps" in sys.argv:
        taps()
    elif "--steps" in sys.argv:
        steps()
    else:
        worked()
