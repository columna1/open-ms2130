#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Hardware regression test for #44 (Linux, ffmpeg, numpy, one capture stick).

Run tools/pi_kms_pattern.py at 2560x1440 60 Hz with 'pat counter'.
Use tearfree, USB 3, YUY2. From the project root after make ctl:
    python3 tests/tearfree.py /dev/video0 --starts 40
    python3 tests/tearfree.py /dev/video0 --starts 12 --stress

Stress adds a short burst of read-only HID status requests during each stream.
The counter advances by two between captured frames. A repeat or skip affects the
whole frame. Different counters within one frame indicate a tear.
"""
import argparse
from pathlib import Path
import subprocess
import sys

import numpy as np

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools"))
from check_counter import STRIPS, decode

W, H = 2560, 1440
SKIP, CHECK = 20, 90


def capture(device, stress):
    cmd = ["ffmpeg", "-nostdin", "-v", "error", "-f", "v4l2", "-input_format", "yuyv422",
           "-video_size", f"{W}x{H}", "-framerate", "30", "-i", device,
           "-frames:v", str(SKIP + CHECK), "-c:v", "copy", "-f", "rawvideo", "-"]
    sh = H // 48
    ys = [min(k * H // (STRIPS - 1), H - sh) for k in range(STRIPS)]
    torn = []
    steps = 0
    with subprocess.Popen(cmd, stdout=subprocess.PIPE) as stream:
        for frame in range(SKIP + CHECK):
            data = stream.stdout.read(W * H * 2)
            if len(data) != W * H * 2:
                sys.exit(f"Capture stopped at frame {frame}")
            if frame < SKIP:
                continue
            if stress and frame == SKIP + 25:
                for _ in range(3):
                    subprocess.run(["build/open-ms2130-ctl", "json"], check=True,
                                   stdout=subprocess.DEVNULL, timeout=5)
            y = np.frombuffer(data, dtype=np.uint8).reshape(H, W * 2)[:, ::2]
            values = [decode(y, W, H, row, sh) for row in ys]
            if len(set(values)) > 1:
                torn.append(frame)
            if frame > SKIP and (values[0] - prev) % 65536 == 2:
                steps += 1
            prev = values[0]
    if stream.returncode or steps < CHECK // 2:
        sys.exit("Check capture and the 60 Hz input counter pattern")
    return torn


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("device")
    parser.add_argument("--starts", type=int, default=40)
    parser.add_argument("--stress", action="store_true")
    args = parser.parse_args()
    if args.starts < 1:
        parser.error("--starts must be positive")
    total = affected = 0
    for i in range(args.starts):
        torn = capture(args.device, args.stress)
        print(f"Start {i + 1}: torn frames {torn}", flush=True)
        total += len(torn)
        affected += bool(torn)
    print(f"{total}/{CHECK * args.starts} torn, {affected}/{args.starts} starts affected")
    return int(bool(total))


if __name__ == "__main__":
    sys.exit(main())
