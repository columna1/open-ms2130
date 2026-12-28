#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Compares the frames tests/nosig_test.c got from src/nosig.c with tools/nosig_jpeg.py:
per frame size and message, screen, screen, reset frame, screen, screen.

Usage: nosig_check.py DIR [ms2130s]
"""
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent.parent / 'tools'))
import nosig_jpeg as m  # noqa: E402

SIZES = [(1920, 1080), (1600, 1200), (1360, 768), (1280, 1024), (1280, 960), (1280, 720), (1024, 768),
         (800, 600), (720, 576), (720, 480), (640, 480), (640, 360), (384, 216), (320, 240), (2560, 1440)]
if sys.argv[2:] == ['ms2130s']:
    SIZES += [(3840, 2160), (4096, 2160), (2560, 1080), (1920, 1200), (1280, 800)]

bad = 0
for w, h in SIZES:
    reset = m.reset_frame(w, h)
    for msg in (0, 1):
        m.MSG = m.MSGS[msg]
        screen = m.build(w, h, 0)[0]
        want = screen + screen + reset + screen + screen
        got = (Path(sys.argv[1]) / f'{w}x{h}_{msg}.mjpg').read_bytes()
        if got != want:
            at = next((i for i, (a, b) in enumerate(zip(got, want)) if a != b), min(len(got), len(want)))
            print(f'{w}x{h} message {msg}: {len(got)} B, expected {len(want)} B, first difference at byte {at}')
            bad += 1
print(f'nosig_check: {2 * len(SIZES) - bad} of {2 * len(SIZES)} streams match tools/nosig_jpeg.py')
sys.exit(1 if bad else 0)
