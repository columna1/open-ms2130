#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Stream every (format, size, rate) a UVC device lists and check it.

usage: uvc_mode_matrix.py /dev/videoN [substring filter, e.g. "YUYV 1280x720@120"]
Per mode: frame count, measured fps (within 3 % of the request), error flags, exact YUY2
sizes, and that every MJPEG frame decodes at the right size (needs Pillow).
"""
import subprocess, sys, re, io, os
from PIL import Image
dev = sys.argv[1]; S = os.environ.get("TMPDIR", "/tmp")
out = subprocess.run(['v4l2-ctl', '-d', dev, '--list-formats-ext'], capture_output=True, text=True).stdout
modes = []; fmt = None; size = None
for l in out.splitlines():
    m = re.search(r"'(\w+)'", l)
    if m and '[' in l: fmt = m.group(1)
    m = re.search(r'Size: Discrete (\d+)x(\d+)', l)
    if m: size = (int(m.group(1)), int(m.group(2)))
    m = re.search(r'\(([\d.]+) fps\)', l)
    if m: modes.append((fmt, size, float(m.group(1))))
only = sys.argv[2] if len(sys.argv) > 2 else None
bad = 0
for fmt, (w, h), fps in modes:
    if only and only not in f'{fmt} {w}x{h}@{fps:g}': continue
    n = max(20, int(fps * 3))
    fn = f'{S}/uvc_mode_matrix.bin'
    r = subprocess.run(['v4l2-ctl', '-d', dev, f'--set-fmt-video=width={w},height={h},pixelformat={fmt}',
                        f'--set-parm={fps:g}', '--stream-mmap=4', f'--stream-count={n}', '--verbose',
                        f'--stream-to={fn}'], capture_output=True, text=True, timeout=60)
    log = r.stdout + r.stderr
    sizes = [int(x) for x in re.findall(r'bytesused: (\d+)', log)]
    ts = [float(x) for x in re.findall(r' ts: ([\d.]+)', log)]
    errs = log.count('error')
    got = len(sizes)
    meas = (len(ts) - 6) / (ts[-1] - ts[5]) if len(ts) > 10 else 0
    note = ''
    if fmt == 'YUYV':
        wrong = sum(1 for s in sizes if s != w * h * 2)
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
    ok = got == n and not errs and not note and abs(meas - fps) / fps < 0.03
    bad += not ok
    print(f"{'OK ' if ok else 'BAD'} {fmt} {w}x{h} @{fps:g}: {got}/{n} frames, {meas:.2f} fps, {errs} err{note}", flush=True)
print('BAD total', bad)
