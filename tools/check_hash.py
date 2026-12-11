#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Check a raw YUYV capture of the Pi pattern `pat hash` (tools/pi_kms_pattern.py).

    check_hash.py frames.yuyv W H [X0 Y0] [--frame N] [--png out.png]

The source pixel at (x, y) is gray v = (x * 37 + y * 101 + (x ^ y)) & 255. The capture is
W x H YUYV; X0, Y0 = source position of its top-left pixel (a 1:1 crop, default 0 0).
Luma is matched to v through the per-frame best-fit line (the CSC maps 0..255 to 16..235),
then every pixel more than 3 codes off counts as wrong. A scaled or half-width store shows
up as nearly every pixel wrong; bad SDRAM reads as scattered words or whole lines.
"""
import sys
import numpy as np


def main():
    args = [a for a in sys.argv[1:]]
    frame_sel, png = None, None
    if "--frame" in args:
        i = args.index("--frame"); frame_sel = int(args[i + 1]); del args[i:i + 2]
    if "--png" in args:
        i = args.index("--png"); png = args[i + 1]; del args[i:i + 2]
    if len(args) < 3:
        sys.exit(__doc__)
    path, w, h = args[0], int(args[1]), int(args[2])
    x0 = int(args[3]) if len(args) > 3 else 0
    y0 = int(args[4]) if len(args) > 4 else 0
    raw = np.fromfile(path, dtype=np.uint8)
    fsz = w * h * 2
    n = raw.size // fsz
    if n == 0:
        sys.exit(f"{path}: {raw.size} bytes, less than one {w}x{h} frame")
    x = np.arange(x0, x0 + w, dtype=np.uint32)[None, :]
    y = np.arange(y0, y0 + h, dtype=np.uint32)[:, None]
    v = ((x * 37 + y * 101 + (x ^ y)) & 255).astype(np.float64)
    frames = range(n) if frame_sel is None else [frame_sel]
    worst = 0
    for f in frames:
        fr = raw[f * fsz:(f + 1) * fsz].reshape(h, w * 2)
        Y = fr[:, 0::2].astype(np.float64)
        C = fr[:, 1::2].astype(np.float64)
        a, b = np.polyfit(v.ravel(), Y.ravel(), 1)
        err = np.abs(Y - (a * v + b))
        bad = err > 3.0
        nb = int(bad.sum())
        rows = np.nonzero(bad.any(axis=1))[0]
        cols_bad = bad.sum(axis=0)
        msg = (f"frame {f}: Y = {a:.4f} * v + {b:.2f}, wrong {nb} px ({100.0 * nb / (w * h):.4f} %),"
               f" rows with errors {rows.size}, chroma {C.mean():.1f} +- {C.std():.2f}")
        if rows.size:
            msg += f", first bad rows {rows[:8].tolist()}"
            worst_rows = np.argsort(bad.sum(axis=1))[::-1][:4]
            msg += f", worst rows {[(int(r), int(bad[r].sum())) for r in worst_rows]}"
            msg += f", worst cols {[(int(c), int(cols_bad[c])) for c in np.argsort(cols_bad)[::-1][:4]]}"
        print(msg)
        worst = max(worst, nb)
        if png and f == frames[0]:
            try:
                from PIL import Image
                img = np.clip(err * 16, 0, 255).astype(np.uint8)
                Image.fromarray(img).save(png)
            except ImportError:
                print("(no PIL: --png skipped)")
    sys.exit(1 if worst else 0)


if __name__ == "__main__":
    main()
