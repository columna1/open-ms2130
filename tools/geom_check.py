#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Check scaling/placement of a capture of tools/pi_kms_pattern.py "pat geom".

usage: geom_check.py capture.yuv OUT_W OUT_H IN_W IN_H   (raw YUYV, the last frame is used)
Prints the fiducial-edge error vs ideal (dy/dx, in output px, after the firmware pillarbox /
letterbox maths), the border rows/columns and the bar fill.
"""
import sys, numpy as np
fn, w, h, iw, ih = sys.argv[1], *map(int, sys.argv[2:6])
d = np.fromfile(fn, dtype=np.uint8); n = len(d)//(w*h*2)
f = d[(n-1)*w*h*2:n*w*h*2].reshape(h, w*2)[:, 0::2].astype(int)
# display window (pillar/letterbox, as firmware)
dw, dh = w, h
if iw*h < w*ih: dw = (iw*h + ih//2)//ih & ~1
elif iw*h > w*ih: dh = (ih*w + iw//2)//iw & ~1
if w - dw <= 4: dw = w
if h - dh <= 4: dh = h
px, py = ((w-dw)//2) & ~1, (h-dh)//2
s = max(4, ih//20)
def exp(c0, inn, disp, pad):
    a = c0 - s//2
    return [round(pad + a*disp/inn), round(pad + (a+s)*disp/inn)]
ey = []; ex = []
for fr in (0.1, 0.5, 0.9):
    ey += exp(int(ih*fr), ih, dh, py); ex += exp(int(iw*fr), iw, dw, px)
thr = 140
col = f[:, px + dw//2]; row = f[py + dh//2, :]
my = [y for y in range(py+2, py+dh-2) if (col[y] > thr) != (col[y-1] > thr)]
mx = [x for x in range(px+2, px+dw-2) if (row[x] > thr) != (row[x-1] > thr)]
dy = [a-b for a, b in zip(my, ey)] if len(my) == 6 else my
dx = [a-b for a, b in zip(mx, ex)] if len(mx) == 6 else mx
cx = px + dw//2; cy = py + dh//2
print(f"{iw}x{ih}->{w}x{h} disp {dw}x{dh}@{px},{py}  dy {dy} dx {dx}  "
      f"top {f[py:py+2, cx].tolist()} bot {f[py+dh-2:py+dh, cx].tolist()} "
      f"left {f[cy, px:px+2].tolist()} right {f[cy, px+dw-2:px+dw].tolist()} bar {f[0,0]},{f[h-1,w-1]}")
