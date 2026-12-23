#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""KMS test-pattern server for the Raspberry Pi 5 HDMI-A-1 output (runs on the Pi).

Drives the stick's HDMI input with exact pixel values and no compositor in the way:
  sudo systemctl stop lightdm            # release DRM master (restart it when done)
  sudo python3 pi_kms_pattern.py &       # needs python3-kms++ (pykms) and numpy
  echo 'mode 1024 768 60' > /tmp/kmsctl  # acks are appended to /tmp/kmsack

Commands (one per line on the FIFO /tmp/kmsctl, created by root: chmod 666 it):
  mode W H HZ               set a mode from the sink's EDID (closest refresh)
  modeline KHZ HD HSS HSE HT VD VSS VSE VT [+hsync|-hsync|+vsync|-vsync|interlace ...]
                            set an arbitrary mode (not limited to the EDID; out-of-range tests)
  bpc N                     connector "max bpc" (8 / 10 / 12: deep colour if the EDID allows it)
  range auto|full|limited   connector "Broadcast RGB" (AVI Q follows only if the EDID sets QS)
  colorspace NAME           connector "Colorspace" (AVI colorimetry), e.g. Default, BT2020_RGB
  hdr pq|hlg|sdr|off        HDR_OUTPUT_METADATA (DRM InfoFrame, BT.2020 primaries, 1000 nit);
                            pixel values are sent unchanged, only the InfoFrames change
  pat patches               6x4 exact RGB patches (colour / quantization-range tests)
  pat geom                  1-px white border + 3x3 fiducial squares (scaling / placement)
  pat counter [color]       16-bit frame counter in 16 strips from the top line to the bottom
                            line, page-flipped every vblank (drops / repeats / tearing and
                            where it tears: tools/check_counter.py). color: yellow and blue
                            blocks, which shows chroma from another frame than the luma
  pat solid R G B | pat ramp
  pat steps gray|r|g|b      16 x 16 grid of all 256 codes on that channel (value = row * 16 + col)
  off | on [HZ]             disable / re-enable the CRTC (NO SIGNAL transitions)
  quit
"""
import os, sys, time, select, struct
import numpy as np
import pykms

FIFO, ACK = "/tmp/kmsctl", "/tmp/kmsack"

# Patch list for the colour test (R, G, B); 6 x 4 grid
PATCHES = [
    (0, 0, 0), (255, 255, 255), (128, 128, 128), (16, 16, 16), (235, 235, 235), (64, 64, 64),
    (255, 0, 0), (0, 255, 0), (0, 0, 255), (0, 255, 255), (255, 0, 255), (255, 255, 0),
    (4, 4, 4), (8, 8, 8), (24, 24, 24), (32, 32, 32), (192, 192, 192), (250, 250, 250),
    (128, 0, 0), (0, 128, 0), (0, 0, 128), (200, 100, 50), (50, 100, 200), (240, 240, 240),
]

card = pykms.Card("/dev/dri/card2")
res = pykms.ResourceManager(card)
conn = res.reserve_connector("HDMI-A-1")
crtc = res.reserve_crtc(conn)
plane = res.reserve_generic_plane(crtc)

state = {"w": 0, "h": 0, "fbs": [], "cur": 0, "pat": "patches", "args": [], "count": 0,
         "range": 0, "modeb": None}


def ack(msg):
    with open(ACK, "a") as f:
        f.write(f"{time.time():.3f} {msg}\n")


def arr(fb):
    m = np.frombuffer(fb.map(0), dtype=np.uint8)
    return m.reshape(fb.height, fb.stride(0))[:, :fb.width * 4].reshape(fb.height, fb.width, 4)


def fill(a, x0, y0, x1, y1, rgb):
    a[y0:y1, x0:x1, 0] = rgb[2]
    a[y0:y1, x0:x1, 1] = rgb[1]
    a[y0:y1, x0:x1, 2] = rgb[0]


def draw(a, pat, args, w, h):
    a[:] = 0
    if pat == "patches":
        cw, ch = w // 6, h // 4
        for i, rgb in enumerate(PATCHES):
            cx, cy = i % 6, i // 6
            fill(a, cx * cw, cy * ch, (cx + 1) * cw, (cy + 1) * ch, rgb)
    elif pat == "steps":
        mask = {"gray": (1, 1, 1), "r": (1, 0, 0), "g": (0, 1, 0), "b": (0, 0, 1)}[args[0]]
        for v in range(256):
            cx, cy = v % 16, v // 16
            fill(a, cx * w // 16, cy * h // 16, (cx + 1) * w // 16, (cy + 1) * h // 16,
                 tuple(v * m for m in mask))
    elif pat == "solid":
        fill(a, 0, 0, w, h, tuple(int(v) for v in args[:3]))
    elif pat == "ramp":
        # 32 vertical bands, values 0,8,..,248 then top quarter 0..31 fine steps
        for i in range(32):
            x0, x1 = i * w // 32, (i + 1) * w // 32
            fill(a, x0, h // 4, x1, h, (i * 8 + 4,) * 3 if False else (min(255, i * 8),) * 3)
            fill(a, x0, 0, x1, h // 4, (i,) * 3)
    elif pat == "geom":
        # 1-px white border + 3x3 fiducial squares at 10/50/90 % + colour-coded corner px
        fill(a, 0, 0, w, h, (40, 40, 40))
        fill(a, 0, 0, w, 1, (255, 255, 255)); fill(a, 0, h - 1, w, h, (255, 255, 255))
        fill(a, 0, 0, 1, h, (255, 255, 255)); fill(a, w - 1, 0, w, h, (255, 255, 255))
        s = max(4, h // 20)
        for fx in (0.1, 0.5, 0.9):
            for fy in (0.1, 0.5, 0.9):
                cx, cy = int(w * fx), int(h * fy)
                fill(a, cx - s // 2, cy - s // 2, cx - s // 2 + s, cy - s // 2 + s, (255, 255, 255))
    elif pat == "hash":
        # Gray, every pixel a function of its position: v = (x * 37 + y * 101 + (x ^ y)) & 255.
        # A capture can be checked pixel by pixel (lost or interpolated columns, misplaced
        # lines): see tools/check_hash.py. Gray keeps the chroma at 128 for 4:2:2.
        x = np.arange(w, dtype=np.uint32)[None, :]
        y = np.arange(h, dtype=np.uint32)[:, None]
        v = ((x * 37 + y * 101 + (x ^ y)) & 255).astype(np.uint8)
        a[:, :, 0] = v
        a[:, :, 1] = v
        a[:, :, 2] = v
    elif pat == "counter":
        fill(a, 0, 0, w, h, (60, 60, 60))
        # moving vertical bar (tear visibility)
    return a


COUNTER_STRIPS = 16


def draw_counter(a, n, w, h, color=False):
    # The 16-bit counter as blocks in 16 strips spread over the frame (first at line 0, last
    # ending at the last line): a capture whose strips disagree holds two source frames, and
    # the first strip that differs locates the tear to h / 16 lines (tools/check_counter.py)
    # color: yellow and blue instead of white and black, so that luma and chroma both hold it
    on, off = ((255, 255, 0), (0, 0, 255)) if color else ((255,) * 3, (0,) * 3)
    bw = w // 18
    sh = max(4, h // 48)
    for k in range(COUNTER_STRIPS):
        y0 = min(k * h // (COUNTER_STRIPS - 1), h - sh)
        for b in range(16):
            x0 = bw + b * bw
            fill(a, x0 + 2, y0, x0 + bw - 2, y0 + sh, on if (n >> (15 - b)) & 1 else off)


MODE_FLAGS = {"+hsync": 0x1, "-hsync": 0x2, "+vsync": 0x4, "-vsync": 0x8, "interlace": 0x10}


def custom_mode(v):
    m = pykms.Videomode()
    m.clock = int(v[0])
    (m.hdisplay, m.hsync_start, m.hsync_end, m.htotal,
     m.vdisplay, m.vsync_start, m.vsync_end, m.vtotal) = (int(x) for x in v[1:9])
    flags = 0
    for f in v[9:]:
        flags |= MODE_FLAGS[f]
    m.flags = flags or (MODE_FLAGS["+hsync"] | MODE_FLAGS["+vsync"])
    m.vrefresh = round(m.clock * 1000.0 / (m.htotal * m.vtotal))
    m.name = f"{m.hdisplay}x{m.vdisplay}"
    return m


def setup_mode(w, h, hz, m=None):
    if m is None:
        modes = [m for m in conn.get_modes() if m.hdisplay == w and m.vdisplay == h
                 and not (m.flags & 0x10)]
        if not modes:
            ack(f"ERR no mode {w}x{h}")
            return False
        m = min(modes, key=lambda m: abs(m.clock * 1000.0 / (m.htotal * m.vtotal) - hz))
    state["m"] = m
    real = m.clock * 1000.0 / (m.htotal * m.vtotal)
    fbs = [pykms.DumbFramebuffer(card, w, h, "XR24") for _ in range(2)]
    modeb = m.to_blob(card)
    req = pykms.AtomicReq(card)
    req.add(conn, "CRTC_ID", crtc.id)
    req.add(conn, "Broadcast RGB", state["range"])
    req.add(crtc, {"ACTIVE": 1, "MODE_ID": modeb.id})
    req.add(plane, {"FB_ID": fbs[0].id, "CRTC_ID": crtc.id,
                    "SRC_X": 0, "SRC_Y": 0, "SRC_W": w << 16, "SRC_H": h << 16,
                    "CRTC_X": 0, "CRTC_Y": 0, "CRTC_W": w, "CRTC_H": h})
    for fb in fbs:
        draw(arr(fb), state["pat"], state["args"], w, h)
    r = req.commit_sync(allow_modeset=True)
    state.update(w=w, h=h, fbs=fbs, cur=0, modeb=modeb)
    ack(f"OK mode {w}x{h} {real:.3f}Hz clock={m.clock} {m.htotal}x{m.vtotal} r={r}")
    return True


def set_range(v):
    state["range"] = v
    req = pykms.AtomicReq(card)
    req.add(conn, "Broadcast RGB", v)
    r = req.commit_sync(allow_modeset=True)
    ack(f"OK range {v} r={r}")


def redraw():
    for fb in state["fbs"]:
        draw(arr(fb), state["pat"], state["args"], state["w"], state["h"])
    ack(f"OK pat {state['pat']} {' '.join(state['args'])}")


def flip():
    state["cur"] ^= 1
    fb = state["fbs"][state["cur"]]
    a = arr(fb)
    draw_counter(a, state["count"] & 0xFFFF, state["w"], state["h"], state["args"] == ["color"])
    req = pykms.AtomicReq(card)
    req.add(plane, "FB_ID", fb.id)
    req.commit_sync()
    state["count"] += 1


if not os.path.exists(FIFO):
    os.mkfifo(FIFO)
fd = os.open(FIFO, os.O_RDONLY | os.O_NONBLOCK)
keep = os.open(FIFO, os.O_WRONLY)  # avoid EOF when writers close
buf = b""
setup_mode(1920, 1080, 60)
ack("READY")
while True:
    timeout = 0 if state["pat"] == "counter" else 0.05
    r, _, _ = select.select([fd], [], [], timeout)
    if r:
        buf += os.read(fd, 4096)
        while b"\n" in buf:
            line, buf = buf.split(b"\n", 1)
            p = line.decode().split()
            if not p:
                continue
            try:
                if p[0] == "mode":
                    setup_mode(int(p[1]), int(p[2]), float(p[3]))
                elif p[0] == "modeline":
                    m = custom_mode(p[1:])
                    setup_mode(m.hdisplay, m.vdisplay, 0, m)
                elif p[0] == "bpc":
                    req = pykms.AtomicReq(card)
                    req.add(conn, "max bpc", int(p[1]))
                    r = req.commit_sync(allow_modeset=True)
                    ack(f"OK bpc {p[1]} r={r}")
                elif p[0] == "colorspace":
                    req = pykms.AtomicReq(card)
                    req.add(conn, "Colorspace", {v: k for k, v in conn.get_prop("Colorspace").enums.items()}[p[1]])
                    r = req.commit_sync(allow_modeset=True)
                    ack(f"OK colorspace {p[1]} r={r}")
                elif p[0] == "hdr":
                    blob_id = 0
                    if p[1] != "off":
                        eotf = {"sdr": 0, "pq": 2, "hlg": 3}[p[1]]
                        # struct hdr_output_metadata: u32 type, then hdr_metadata_infoframe
                        # (eotf, type, 3 primaries + white point in 0.00002 units, luminances)
                        prim = [(35400, 14600), (8500, 39850), (6550, 2300)]  # BT.2020 G, B, R
                        data = struct.pack("<IBB8H4H", 0, eotf, 0,
                                           *[c for xy in prim for c in xy], 15635, 16450,
                                           1000, 50, 1000, 400)
                        state["hdrblob"] = pykms.Blob(card, data + bytes(32 - len(data)))
                        blob_id = state["hdrblob"].id
                    req = pykms.AtomicReq(card)
                    req.add(conn, "HDR_OUTPUT_METADATA", blob_id)
                    r = req.commit_sync(allow_modeset=True)
                    ack(f"OK hdr {p[1]} r={r}")
                elif p[0] == "range":
                    set_range({"auto": 0, "full": 1, "limited": 2}[p[1]])
                elif p[0] == "pat":
                    state["pat"], state["args"] = p[1], p[2:]
                    state["count"] = 0
                    redraw()
                elif p[0] == "off":
                    req = pykms.AtomicReq(card)
                    req.add(conn, "CRTC_ID", 0)
                    req.add(crtc, {"ACTIVE": 0, "MODE_ID": 0})
                    req.add(plane, {"FB_ID": 0, "CRTC_ID": 0})
                    r = req.commit_sync(allow_modeset=True)
                    state["fbs"] = []
                    ack(f"OK off r={r}")
                elif p[0] == "on":
                    if len(p) == 1 and state.get("m") is not None:
                        setup_mode(state["w"], state["h"], 0, state["m"])
                    else:
                        setup_mode(state["w"], state["h"], float(p[1]) if len(p) > 1 else 60)
                elif p[0] == "quit":
                    ack("BYE")
                    sys.exit(0)
                else:
                    ack(f"ERR unknown {p}")
            except Exception as e:  # keep serving
                ack(f"ERR {p} {e!r}")
    if state["pat"] == "counter" and state["fbs"]:
        flip()
