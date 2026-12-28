#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Decode the Pi pattern `pat counter` (tools/pi_kms_pattern.py) from a raw YUYV capture.

    check_counter.py frames.yuyv|- W H [--quiet]

The Pi draws a 16-bit frame counter as blocks in 16 strips from the first to the last line
and page-flips every vblank. Per captured frame this prints the strips' counters: different
values = a tear (the frame holds two source frames) above the first strip that differs, and
the step between frames shows drops and repeats (2 per frame for a 30 fps capture of a 60 Hz
source). Exit status 1 if any frame tore, or if there is none.
"""
import sys
import numpy as np


STRIPS = 16


def strips(h):
    """The first line of each strip, and their height, as tools/pi_kms_pattern.py draws them"""
    sh = max(4, h // 48)
    return [min(k * h // (STRIPS - 1), h - sh) for k in range(STRIPS)], sh


def decode(Y, w, y0, sh):
    bw = w // 18
    v = 0
    for b in range(16):
        x0 = bw + b * bw
        blk = Y[y0 + sh // 4: y0 + sh - sh // 4, x0 + bw // 4: x0 + 3 * bw // 4]
        v = (v << 1) | (1 if blk.mean() > 128 else 0)
    return v


def main():
    args = [a for a in sys.argv[1:] if not a.startswith("--")]
    quiet = "--quiet" in sys.argv
    if len(args) < 3:
        sys.exit(__doc__)
    path, w, h = args[0], int(args[1]), int(args[2])
    fsz = w * h * 2
    src = sys.stdin.buffer if path == "-" else open(path, "rb")   # "-": stream from a pipe
    ys, sh = strips(h)
    torn, steps, prev, n, where = 0, {}, None, 0, {}
    while True:
        buf = src.read(fsz)
        if len(buf) < fsz:
            break
        f, n = n, n + 1
        Y = np.frombuffer(buf, dtype=np.uint8).reshape(h, w * 2)[:, 0::2]
        c = [decode(Y, w, y, sh) for y in ys]
        t = c[0]
        if len(set(c)) > 1:
            torn += 1
            k = next(i for i in range(1, STRIPS) if c[i] != c[i - 1])
            where[k] = where.get(k, 0) + 1
        if prev is not None:
            d = (t - prev) & 0xFFFF
            steps[d] = steps.get(d, 0) + 1
        prev = t
        if not quiet or len(set(c)) > 1:
            print(f"frame {f}: " + " ".join(str(x) for x in c) + ("  TORN" if len(set(c)) > 1 else ""))
    if not n:
        sys.exit(f"{path}: less than one {w}x{h} frame")
    print(f"{n} frames, {torn} torn (tear above strip k at line ~k*{h}/{STRIPS - 1}: "
          f"{dict(sorted(where.items()))}), steps {dict(sorted(steps.items()))}")
    sys.exit(1 if torn else 0)


if __name__ == "__main__":
    main()
