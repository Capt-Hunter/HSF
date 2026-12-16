# The picture of d3d12_scene's --world for any camera angle, and how far a saved picture is from it. Keep the numbers the same as in the shader there.
import sys
import numpy as np

TAN = np.tan(0.5)
RADIUS = 3.5
FAR = 500.0


def hash_(x, y):
    with np.errstate(over='ignore'):
        a = (np.floor(x).astype(np.int64) + 10000).astype(np.uint32)
        b = (np.floor(y).astype(np.int64) + 10000).astype(np.uint32)
        n = a * np.uint32(374761393) + b * np.uint32(668265263)
        n = (n ^ (n >> np.uint32(13))) * np.uint32(1274126177)
        return ((n ^ (n >> np.uint32(16))) & np.uint32(255)).astype(np.float32) / 255.0


def paint(x, y):
    return np.stack([hash_(x, y), hash_(x + 37, y + 37), hash_(x + 91, y + 91)], -1) * 0.8 + 0.1


def disc(o, dx, dz, ax, az, r):
    px, pz = o[0] - ax, o[2] - az
    a = dx * dx + dz * dz
    b = px * dx + pz * dz
    h = b * b - a * (px * px + pz * pz - r * r)
    t = (-b - np.sqrt(np.maximum(h, 0))) / a
    return np.where((h >= 0) & (t > 0), t, 1e9)


def world(yaw, w, h, columns=None, rows=None):
    """The picture (0 to 255), each pixel's depth, and where the character is."""
    xs = (np.arange(w) if columns is None else columns) + 0.5
    ys = (np.arange(h) if rows is None else rows) + 0.5
    nx, ny = np.meshgrid(xs / w * 2 - 1, 1 - ys / h * 2)
    aspect = w / h
    f, r = np.array([np.sin(yaw), 0, np.cos(yaw)]), np.array([np.cos(yaw), 0, -np.sin(yaw)])
    eye = -f * RADIUS
    dx = f[0] + r[0] * nx * TAN * aspect
    dy = ny * TAN
    dz = f[2] + r[2] * nx * TAN * aspect
    t = np.full(nx.shape, FAR)
    c = paint(np.degrees(np.arctan2(dx, dz)) / 2 + 500, np.degrees(np.arctan2(dy, np.hypot(dx, dz))) / 2 + 500) * np.array([0.6, 0.8, 1.0])
    own = np.zeros(nx.shape, bool)
    k = np.where(dy < 0, -1.6 / np.minimum(dy, -1e-9), 1e9)
    m = k < 60
    t = np.where(m, k, t)
    c = np.where(m[..., None], paint((eye[0] + dx * k) / 0.5, (eye[2] + dz * k) / 0.5) * np.array([0.8, 0.9, 0.5]), c)
    for i in range(28):
        a, q = i * 2.399963, 4.6 + 0.4 * i
        k = disc(eye, dx, dz, np.sin(a) * q, np.cos(a) * q, 0.18)
        y = dy * k
        m = (k < t) & (y > -1.6) & (y < 1.5)
        t = np.where(m, k, t)
        c = np.where(m[..., None], paint(np.full(y.shape, i + 200.0), y / 0.3 + 200) * 0.5 + np.array([0.4, 0.2, 0.1]), c)
    k = disc(eye, dx, dz, 0, 0, 0.32)
    y = dy * k
    m = (k < t) & (y < 0.1)
    t, own = np.where(m, k, t), own | m
    stripe = np.where((y / 0.2) % 1 < 0.5, 1.0, 0.6)
    c = np.where(m[..., None], np.array([0.95, 0.15, 0.1]) * stripe[..., None], c)
    a = dx * dx + dy * dy + dz * dz
    b = eye[0] * dx - 0.35 * dy + eye[2] * dz
    q = eye[0] ** 2 + eye[2] ** 2 + 0.35 ** 2 - 0.06
    hh = b * b - a * q
    k = np.where(hh > 0, (-b - np.sqrt(np.maximum(hh, 0))) / a, 1e9)
    m = (k > 0) & (k < t)
    t, own = np.where(m, k, t), own | m
    c = np.where(m[..., None], np.array([1.0, 0.8, 0.6]), c)
    return np.clip(c, 0, 1) * 255, t, own


def find_yaw(picture, low, high, apart=8):
    """The camera angle (radians) whose picture fits best, from every `apart`th pixel away from the character and the screen's edges."""
    h, w = picture.shape[:2]
    cols, rows = np.arange(w // 8, w - w // 8, apart), np.arange(h // 10, h - h // 10, apart)
    seen = picture[rows][:, cols].astype(float)

    def off(yaw):
        c, _, own = world(yaw, w, h, cols, rows)
        return np.abs(c - seen).mean(-1)[~own].mean()
    at = np.arange(low, high, 0.0020)
    best = at[int(np.argmin([off(y) for y in at]))]
    for step in (0.0006, 0.0002, 0.00005):
        near = best + np.arange(-4, 5) * step
        best = near[int(np.argmin([off(y) for y in near]))]
    return float(best), off(best)
