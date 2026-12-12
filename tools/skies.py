"""Draws the launcher's weather skies: sd/backgrounds/sky-<kind>[-night].jpg, 1024 x 600.

Kinds follow wxKind in ui.cpp: clear, partly, cloudy, fog, rain, snow, storm; each by day and by night. Generated
here (gradients, soft noise clouds, stars), so there's no image licence to worry about. The panel dims them further
and blurs them behind the cards; replace any file with a photo of your own if you prefer.

    python tools/skies.py [out folder]     (default sd/backgrounds; then tools/sd_upload.py copies it to a panel)
"""
import os
import sys

import numpy as np
from PIL import Image

W, H = 1024, 600
rng = np.random.default_rng(7)  # fixed: the same skies every run


def noise(scale, octaves=5):
    """Smooth value noise in [0, 1], features about `scale` px wide."""
    out = np.zeros((H, W))
    amp, total = 1.0, 0.0
    for o in range(octaves):
        s = max(2, int(scale / 2 ** o))
        gh, gw = H // s + 2, W // s + 2
        grid = Image.fromarray((rng.random((gh, gw)) * 255).astype(np.uint8))
        layer = np.asarray(grid.resize((gw * s, gh * s), Image.BICUBIC), float)[:H, :W] / 255
        out += layer * amp
        total += amp
        amp *= 0.5
    return out / total


def gradient(top, bottom, curve=1.0):
    t = (np.linspace(0, 1, H) ** curve)[:, None, None]
    return np.asarray(top, float) * (1 - t) + np.asarray(bottom, float) * t * np.ones((H, W, 3))


def glow(img, cx, cy, radius, color, strength):
    y, x = np.mgrid[0:H, 0:W]
    d = np.sqrt((x - cx) ** 2 + (y - cy) ** 2) / radius
    a = np.clip(1 - d, 0, 1) ** 2 * strength
    return img * (1 - a[..., None]) + np.asarray(color, float) * a[..., None]


def clouds(img, cover, color, scale=260, soft=0.12, top=0.0):
    """cover 0..1: how much of the sky; top: fade clouds out above this fraction of the height."""
    n = noise(scale)
    a = np.clip((n - (1 - cover)) / soft, 0, 1)
    if top:
        a *= np.clip(np.linspace(-top, 1, H) * 3, 0, 1)[:, None]
    shade = (0.75 + 0.25 * noise(scale / 3, 3))[..., None]  # lit tops, darker bellies
    return img * (1 - a[..., None]) + np.asarray(color, float) * shade * a[..., None]


def stars(img, n, bright=230):
    for _ in range(n):
        x, y = rng.integers(0, W), rng.integers(0, int(H * 0.75))
        b = bright * rng.uniform(0.3, 1)
        img[y, x] = np.maximum(img[y, x], b)
    return img


def streaks(img, n, color, length, angle=0.25, alpha=0.35):
    for _ in range(n):
        x, y = rng.integers(-60, W), rng.integers(-length, H)
        for i in range(length):
            xx, yy = int(x + i * angle), y + i
            if 0 <= xx < W and 0 <= yy < H:
                img[yy, xx] = img[yy, xx] * (1 - alpha) + np.asarray(color) * alpha
    return img


def flakes(img, n):
    for _ in range(n):
        x, y, r = rng.integers(0, W), rng.integers(0, H), rng.integers(1, 3)
        img[max(0, y - r):y + r, max(0, x - r):x + r] = img[max(0, y - r):y + r, max(0, x - r):x + r] * 0.3 + 230 * 0.7
    return img


def sky(kind, night):
    if night:
        img = gradient((6, 10, 26), (24, 34, 64), 0.8)
    else:
        img = gradient((38, 104, 186), (150, 196, 232), 0.9)
    if kind in ("clear", "partly"):
        if night:
            img = stars(img, 500)
            img = glow(img, 800, 120, 260, (120, 140, 190), 0.35)
            img = glow(img, 800, 120, 34, (235, 238, 245), 1.0)  # the moon
        else:
            img = glow(img, 820, 110, 520, (255, 230, 170), 0.55)
            img = glow(img, 820, 110, 70, (255, 250, 230), 1.0)  # the sun
    if kind == "partly":
        img = clouds(img, 0.35, (70, 80, 105) if night else (245, 247, 250), top=0.15)
    if kind == "cloudy":
        img = gradient((40, 46, 58), (70, 78, 92)) if night else gradient((110, 125, 145), (170, 180, 192))
        img = clouds(img, 0.75, (60, 66, 80) if night else (215, 220, 228), soft=0.3)
    if kind == "fog":
        img = gradient((40, 44, 52), (70, 74, 82)) if night else gradient((150, 158, 166), (200, 204, 208))
        haze = noise(420, 3)[..., None]
        img = img * (0.85 + 0.15 * haze)
    if kind in ("rain", "storm"):
        img = gradient((14, 18, 26), (40, 48, 60)) if night else gradient((60, 70, 86), (110, 120, 134))
        img = clouds(img, 0.8, (30, 34, 44) if night else (80, 88, 102), soft=0.35)
        if kind == "storm":
            img = glow(img, 300, 140, 420, (150, 120, 220), 0.35)  # lightning inside the clouds
        img = streaks(img, 420, (170, 185, 205), 40)
    if kind == "snow":
        img = gradient((30, 36, 50), (60, 68, 84)) if night else gradient((140, 150, 166), (200, 206, 214))
        img = clouds(img, 0.6, (70, 76, 92) if night else (225, 228, 234), soft=0.35)
        img = flakes(img, 600)
    return Image.fromarray(np.clip(img, 0, 255).astype(np.uint8))


def main():
    out = sys.argv[1] if len(sys.argv) > 1 else os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(__file__))), "sd", "backgrounds")
    os.makedirs(out, exist_ok=True)
    for kind in ("clear", "partly", "cloudy", "fog", "rain", "snow", "storm"):
        for night in (False, True):
            name = f"sky-{kind}{'-night' if night else ''}.jpg"
            sky(kind, night).save(os.path.join(out, name), quality=90)  # baseline JPEG: the panel's decoder needs it
            print(name)


if __name__ == "__main__":
    main()
