#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Aspect-ratio test chart (circles, inscribed square, grid, corner dots) drawn at the
source's native resolution, so any stretch or squash in a capture is obvious.

    python3 tools/test_chart.py 1024 768 chart_1024x768.png

Used for the README pillarbox/letterbox captures (README.md, a Raspberry Pi shows
it as the source). Needs Pillow; uses Noto Sans if installed, else Pillow's default font.
"""
import sys
from PIL import Image, ImageDraw, ImageFont
w, h = int(sys.argv[1]), int(sys.argv[2]); out = sys.argv[3]
im = Image.new("RGB", (w, h), (24, 26, 32)); d = ImageDraw.Draw(im)
s = h / 1080
step = h // 8
for x in range(w // 2 % step, w, step): d.line([(x, 0), (x, h)], fill=(60, 64, 76), width=max(1, round(2*s)))
for y in range(h // 2 % step, h, step): d.line([(0, y), (w, y)], fill=(60, 64, 76), width=max(1, round(2*s)))
d.rectangle([0, 0, w-1, h-1], outline=(230, 230, 230), width=max(2, round(6*s)))
cx, cy = w/2, h/2
r = h*0.36
d.ellipse([cx-r, cy-r, cx+r, cy+r], outline=(255, 255, 255), width=max(2, round(8*s)))
d.ellipse([cx-r*0.55, cy-r*0.55, cx+r*0.55, cy+r*0.55], outline=(80, 200, 255), width=max(2, round(6*s)))
sq = r*0.55/1.4142
d.rectangle([cx-sq, cy-sq, cx+sq, cy+sq], outline=(255, 190, 60), width=max(2, round(5*s)))
cr = h*0.09
cols = [(235, 80, 80), (90, 210, 110), (80, 140, 255), (240, 200, 70)]
for i, (px, py) in enumerate([(cr*1.3, cr*1.3), (w-cr*1.3, cr*1.3), (cr*1.3, h-cr*1.3), (w-cr*1.3, h-cr*1.3)]):
    d.ellipse([px-cr, py-cr, px+cr, py+cr], fill=cols[i])
def font(name, size):
    try:
        return ImageFont.truetype(f"/usr/share/fonts/noto/NotoSans-{name}.ttf", size)
    except OSError:
        return ImageFont.load_default(size)
f = font("Bold", round(56*s))
g = font("Regular", round(34*s))
from math import gcd
k = gcd(w, h); ar = f"{w//k}:{h//k}".replace("8:5", "16:10")
d.text((cx, cy - 22*s), f"{w}×{h}", font=f, fill=(255, 255, 255), anchor="mm")
d.text((cx, cy + 36*s), f"{ar} input", font=g, fill=(200, 200, 210), anchor="mm")
im.save(out)
