#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Stream every (format, size, rate) a UVC device lists and check it.

usage: uvc_mode_matrix.py /dev/videoN [substring filter, e.g. "YUYV 1280x720@120"]
Per mode: frame count, measured fps (within 3 % of the request), error flags, the exact size of uncompressed
frames, and that every MJPEG frame decodes at the right size (needs Pillow). Exit status 1 if a mode is bad,
if the modes can't be listed, or if none matches the filter. A mode that gives no result in 60 s (or in
UVC_MODE_TIMEOUT seconds) is bad, and the next one is tried.
"""
import subprocess, sys, re, io, os
BYTES = {'YUYV': 2, 'NV12': 1.5, 'RGB3': 3, 'BGR3': 3}      # per pixel; the last three: MS2130S
if len(sys.argv) < 2: sys.exit(__doc__.strip())
dev = sys.argv[1]; S = os.environ.get("TMPDIR", "/tmp")
LIMIT = float(os.environ.get("UVC_MODE_TIMEOUT", "60"))
r = subprocess.run(['v4l2-ctl', '-d', dev, '--list-formats-ext'], capture_output=True, text=True)
if r.returncode: sys.exit(f"can't list the modes of {dev}: {(r.stderr or r.stdout).strip()}")
modes = []; fmt = None; size = None
for l in r.stdout.splitlines():
    m = re.search(r"'(\w+)'", l)
    if m and '[' in l: fmt = m.group(1)
    m = re.search(r'Size: Discrete (\d+)x(\d+)', l)
    if m: size = (int(m.group(1)), int(m.group(2)))
    m = re.search(r'\(([\d.]+) fps\)', l)
    if m: modes.append((fmt, size, float(m.group(1))))
if not modes: sys.exit(f'{dev} lists no modes')     # a metadata node: v4l2-ctl exits with 0 there
only = sys.argv[2] if len(sys.argv) > 2 else ''
modes = [(f, s, r) for f, s, r in modes if only in f'{f} {s[0]}x{s[1]}@{r:g}']
if not modes: sys.exit(f'no mode of {dev} matches "{only}"')
if any(f not in BYTES for f, s, r in modes):      # MJPEG frames get decoded: say so now, not after the other modes
    try: from PIL import Image
    except ImportError: sys.exit('the MJPEG modes need Pillow (python3 -m pip install pillow); '
                                 'a filter such as "YUYV" tests the others without it')
bad = 0
for fmt, (w, h), fps in modes:
    n = max(20, int(fps * 3))
    fn = f'{S}/uvc_mode_matrix.bin'
    try:
        r = subprocess.run(['v4l2-ctl', '-d', dev, f'--set-fmt-video=width={w},height={h},pixelformat={fmt}',
                            f'--set-parm={fps:g}', '--stream-mmap=4', f'--stream-count={n}', '--verbose',
                            f'--stream-to={fn}'], capture_output=True, text=True, timeout=LIMIT)
    except subprocess.TimeoutExpired:       # the stream hung: say so and go on, the later modes still count
        bad += 1
        print(f"BAD {fmt} {w}x{h} @{fps:g}: no result in {LIMIT:g} s", flush=True)
        continue
    log = r.stdout + r.stderr
    sizes = [int(x) for x in re.findall(r'bytesused: (\d+)', log)]
    ts = [float(x) for x in re.findall(r' ts: ([\d.]+)', log)]
    errs = log.count('error')
    got = len(sizes)
    meas = (len(ts) - 6) / (ts[-1] - ts[5]) if len(ts) > 10 else 0
    note = ''
    if fmt in BYTES:
        wrong = sum(1 for s in sizes if s != w * h * BYTES[fmt])
        if wrong: note += f' {wrong} wrong-size'
    else:
        data = open(fn, 'rb').read(); off = 0; dec = 0
        for s in sizes:
            try:
                im = Image.open(io.BytesIO(data[off:off + s])); im.load()
                if im.size != (w, h): note += f' jpeg {im.size}'
                else: dec += 1
            except Exception: pass
            off += s
        if dec != got: note += f' {got - dec} undecodable'
    if r.returncode: note += f' v4l2-ctl exit {r.returncode}'    # all frames came, and it still failed
    ok = got == n and not errs and not note and abs(meas - fps) / fps < 0.03
    bad += not ok
    print(f"{'OK ' if ok else 'BAD'} {fmt} {w}x{h} @{fps:g}: {got}/{n} frames, {meas:.2f} fps, {errs} err{note}", flush=True)
print('BAD total', bad)
sys.exit(1 if bad else 0)
