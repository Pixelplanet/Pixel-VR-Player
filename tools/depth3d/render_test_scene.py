#!/usr/bin/env python3
"""Render a small moving 3D scene with ray/sphere and ground intersections."""
import math
import os
import sys

import numpy as np


def render(path, frame, width=960, height=540):
    aspect = width / height
    u = (np.arange(width, dtype=np.float32) + 0.5) / width * 2 - 1
    v = 1 - (np.arange(height, dtype=np.float32) + 0.5) / height * 2
    xx, yy = np.meshgrid(u * aspect, v)
    cam = np.array([0.10 * math.sin(frame * 0.15), 1.15, -4.8], dtype=np.float32)
    target = np.array([0.0, 0.9, 2.2], dtype=np.float32)
    forward = target - cam
    forward /= np.linalg.norm(forward)
    right = np.cross(forward, np.array([0, 1, 0], dtype=np.float32))
    right /= np.linalg.norm(right)
    up = np.cross(right, forward)
    dirs = forward[None, None, :] + xx[:, :, None] * right + yy[:, :, None] * up
    dirs /= np.linalg.norm(dirs, axis=2, keepdims=True)
    color = np.zeros((height, width, 3), dtype=np.float32)
    horizon = np.clip((dirs[:, :, 1] + 0.08) / 0.65, 0, 1)
    color[:, :, 0] = 0.20 + 0.22 * horizon
    color[:, :, 1] = 0.30 + 0.30 * horizon
    color[:, :, 2] = 0.42 + 0.40 * horizon
    nearest = np.full((height, width), np.inf, dtype=np.float32)
    normals = np.zeros((height, width, 3), dtype=np.float32)
    object_color = np.zeros_like(color)

    spheres = [
        (np.array([-1.15, 0.66, 1.25], dtype=np.float32), 0.66, (0.90, 0.19, 0.08)),
        (np.array([0.00, 0.48, 2.55], dtype=np.float32), 0.48, (0.08, 0.72, 0.25)),
        (np.array([1.10, 0.78, 3.40], dtype=np.float32), 0.78, (0.10, 0.30, 0.95)),
        (np.array([0.45, 0.28 + 0.04 * math.sin(frame * 0.3), 0.35], dtype=np.float32), 0.28, (0.92, 0.72, 0.08)),
    ]
    for center, radius, base in spheres:
        oc = cam - center
        b = np.sum(dirs * oc[None, None, :], axis=2)
        c = float(np.dot(oc, oc) - radius * radius)
        disc = b * b - c
        hit = disc >= 0
        t = -b - np.sqrt(np.maximum(disc, 0))
        hit &= t > 0.01
        hit &= t < nearest
        p = cam[None, None, :] + t[:, :, None] * dirs
        n = (p - center) / radius
        nearest[hit] = t[hit]
        normals[hit] = n[hit]
        object_color[hit] = base

    ground_hit = dirs[:, :, 1] < -1e-5
    ground_t = -cam[1] / np.where(ground_hit, dirs[:, :, 1], -1)
    ground_hit &= (ground_t > 0.01) & (ground_t < nearest)
    gp = cam[None, None, :] + ground_t[:, :, None] * dirs
    checker = (np.floor(gp[:, :, 0] * 1.4) + np.floor(gp[:, :, 2] * 1.4)).astype(np.int32) & 1
    ground = np.where(checker[:, :, None] == 0, np.array([0.30, 0.31, 0.32]), np.array([0.48, 0.48, 0.46]))
    ground_n = np.zeros_like(normals)
    ground_n[:, :, 1] = 1
    normals[ground_hit] = ground_n[ground_hit]
    object_color[ground_hit] = ground[ground_hit]
    nearest[ground_hit] = ground_t[ground_hit]

    light = np.array([-3.0, 5.0, -2.0], dtype=np.float32)
    light /= np.linalg.norm(light)
    diffuse = np.clip(np.sum(normals * light[None, None, :], axis=2), 0, 1)
    shade = 0.22 + 0.78 * diffuse
    surface = object_color * shade[:, :, None]
    mask = np.isfinite(nearest)
    color[mask] = surface[mask]
    # A distant wall and thin posts make perspective/depth boundaries legible.
    color = np.clip(color, 0, 1)
    rgb = (color * 255).astype(np.uint8)
    with open(path, "wb") as f:
        f.write(f"P6\n{width} {height}\n255\n".encode("ascii"))
        f.write(rgb.tobytes())
    # Depth along the view axis, inf for the sky (for tools/depth3d/check_model.py).
    return nearest * (dirs @ forward)


def main():
    out = sys.argv[1] if len(sys.argv) > 1 else "/tmp/pixelvr-depth3d-scene"
    width = int(sys.argv[2]) if len(sys.argv) > 2 else 960
    height = int(sys.argv[3]) if len(sys.argv) > 3 else 540
    os.makedirs(out, exist_ok=True)
    for i in range(12):
        render(os.path.join(out, f"render_{i:02d}.ppm"), i, width, height)
    print(f"rendered 12 synthetic 3D frames into {out}")


if __name__ == "__main__":
    main()
