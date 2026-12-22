#!/usr/bin/env python3
"""Run a converted model through depth3d_test (the player's own inference code) on the synthetic scene of
render_test_scene.py: video frames against the true distances, then the same scene as a still picture (a second
pass at twice the size) against the video frame's map. Needs numpy. Exit 0 = sane.

  check_model.py <model.ncnn.param> <depth3d_test binary>
"""
import os
import subprocess
import sys
import tempfile

import numpy as np

from render_test_scene import render

WIDTH, HEIGHT = 1920, 1080
FRAMES = (0, 5, 10)
# Rank correlation of depth and true nearness, over the picture and within its rows. (This scene, "lower in the
# picture is nearer" alone: 0.94 and 0. The good model: 0.998 and 0.75.)
MIN_CORRELATION = 0.96
MIN_ROW_CORRELATION = 0.5
# The picture's map and the video frame's. (Plain correlation: a picture's map has faint noise in the sky, where
# ranks are all ties. Good: 0.999 and 0.92; mirrored: 0.997 and 0.70; 40 of 1024 pixels off: 0.996 and 0.51.)
MIN_STILL_CORRELATION = 0.98
MIN_STILL_ROW_CORRELATION = 0.8


def read_ppm(path):
    with open(path, "rb") as f:
        assert f.readline() == b"P6\n"
        w, h = map(int, f.readline().split())
        assert f.readline() == b"255\n"
        return np.frombuffer(f.read(), np.uint8).reshape(h, w, 3)


def ranks(values):
    _, inverse, counts = np.unique(values, return_inverse=True, return_counts=True)
    return (np.cumsum(counts) - (counts - 1) / 2.0)[inverse]


def correlation(a, b):
    return float(np.corrcoef(a.ravel(), b.ravel())[0, 1])


def in_rows(a):
    return a - a.mean(axis=1, keepdims=True)


def check_frame(label, depth, distance):
    h, w = depth.shape
    ys = ((np.arange(h) + 0.5) * HEIGHT / h).astype(int)
    xs = ((np.arange(w) + 0.5) * WIDTH / w).astype(int)
    near = 1.0 / distance[np.ix_(ys, xs)]  # (sky: 0)
    a, b = ranks(near.ravel()).reshape(h, w), ranks(depth.ravel()).reshape(h, w)
    whole, rows = correlation(a, b), correlation(in_rows(a), in_rows(b))
    spread = float(depth.max() - depth.min())
    good = whole >= MIN_CORRELATION and rows >= MIN_ROW_CORRELATION and spread >= 128
    print("%s: rank correlation with the true nearness %.3f, within rows %.3f, range %d of 255: %s"
          % (label, whole, rows, spread, "ok" if good else "BAD"))
    return good


def check_still(still, video):
    h, w = video.shape
    small = still.reshape(h, 2, w, 2).mean(axis=(1, 3))
    whole, rows = correlation(video, small), correlation(in_rows(video), in_rows(small))
    good = whole >= MIN_STILL_CORRELATION and rows >= MIN_STILL_ROW_CORRELATION
    print("picture: correlation with the video frame's map %.3f, within rows %.3f: %s"
          % (whole, rows, "ok" if good else "BAD"))
    return good


def main():
    if len(sys.argv) != 3:
        sys.exit(__doc__)
    model, test_bin = (os.path.abspath(a) for a in sys.argv[1:])
    ok = True
    with tempfile.TemporaryDirectory() as tmp:
        images, truth, depths = [], [], []
        for i in FRAMES:
            images.append(os.path.join(tmp, "in_%02d.ppm" % i))
            truth.append(render(images[-1], i, WIDTH, HEIGHT))
        out = os.path.join(tmp, "out")
        subprocess.run([test_bin, model, images[0], out, *images[1:], "--cpu"], check=True, timeout=600)
        for n, distance in enumerate(truth):
            depth = read_ppm(os.path.join(out, "frame_%02d_depth.ppm" % n))[:, :, 0].astype(np.float32)
            depths.append(depth)
            ok = check_frame("frame %d" % FRAMES[n], depth, distance) and ok
        subprocess.run([test_bin, "--still", model, out, images[0]], check=True, timeout=600)
        still = np.fromfile(os.path.join(out, "in_00_1024x576.u16"), np.uint16).reshape(576, 1024)
        ok = check_still(still.astype(np.float32), depths[0]) and ok
    print("MODEL " + ("OK" if ok else "FAILED: the depth maps do not match the scene"))
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
