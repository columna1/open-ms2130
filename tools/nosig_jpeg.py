#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Reference model of the firmware's MJPEG NO SIGNAL encoder (DC-only, restart per MCU row).

Usage: nosig_jpeg.py W H [phase] [out.jpg] [msg]   -> writes a JPEG and prints row stats.
msg: 0 = "NO SIGNAL" (default), 1 = "OUT OF RANGE" (amber indicator).
       nosig_jpeg.py W H reset [out.jpg]          -> the reset frame sent before live video.
"""
import sys

FONT = [
    [0x00] * 7,
    [0x11, 0x19, 0x15, 0x13, 0x11, 0x11, 0x11],  # N
    [0x0E, 0x11, 0x11, 0x11, 0x11, 0x11, 0x0E],  # O
    [0x0E, 0x11, 0x10, 0x0E, 0x01, 0x11, 0x0E],  # S
    [0x0E, 0x04, 0x04, 0x04, 0x04, 0x04, 0x0E],  # I
    [0x0E, 0x11, 0x10, 0x17, 0x11, 0x11, 0x0E],  # G
    [0x0E, 0x11, 0x11, 0x1F, 0x11, 0x11, 0x11],  # A
    [0x10, 0x10, 0x10, 0x10, 0x10, 0x10, 0x1F],  # L
    [0x11, 0x11, 0x11, 0x11, 0x11, 0x11, 0x0E],  # U
    [0x1F, 0x04, 0x04, 0x04, 0x04, 0x04, 0x04],  # T
    [0x1F, 0x10, 0x10, 0x1E, 0x10, 0x10, 0x10],  # F
    [0x1E, 0x11, 0x11, 0x1E, 0x14, 0x12, 0x11],  # R
    [0x1F, 0x10, 0x10, 0x1E, 0x10, 0x10, 0x1F],  # E
]
MSGS = [
    [1, 2, 0, 3, 4, 5, 1, 6, 7],                # NO SIGNAL
    [2, 8, 9, 0, 2, 10, 0, 11, 6, 1, 5, 12],    # OUT OF RANGE
]
MSG = MSGS[0]

BG = (22, 128, 128)
TEXT = (220, 128, 128)
DOT_DIM = (48, 132, 124)
DOT_LIT = (160, 160, 100)
DOT_OOR = (160, 72, 164)    # amber, OUT OF RANGE

# DC table: cat0 -> '0' (1 bit), cat1..7 -> 4 bits 1000..1110, cat8 -> 5 bits 11110
DC_BITS = [1, 0, 0, 7, 1] + [0] * 11   # counts of codes of length 1..16
DC_VALS = [0, 1, 2, 3, 4, 5, 6, 7, 8]
AC_BITS = [1] + [0] * 15               # single code '0' = EOB
AC_VALS = [0x00]


def dc_code(cat):
    if cat == 0:
        return 0, 1
    if cat <= 7:
        return 0x8 | (cat - 1), 4
    return 0x1E, 5


def layout(w, h):
    """Returns dict with geometry in MCU-row / pixel units (all block aligned)."""
    gp = 16 if w >= 1600 else 8                 # glyph pixel size (px), multiple of 8
    text_w = (6 * len(MSG) - 1) * gp
    text_x0 = ((w - text_w) // 2) & ~7 if text_w <= w else 1 << 30  # too narrow: no text
    rows_per_font_row = gp // 8                 # MCU rows (8 px tall) per glyph row
    seg_w, gap = (48, 32) if w >= 1600 else (32, 16)
    ind_w = 4 * seg_w + 3 * gap
    ind_x0 = ((w - ind_w) // 2) & ~15
    ind_rows = 2 if w >= 1600 else 1
    mcu_rows = h // 8
    text_rows = 7 * rows_per_font_row
    block_h = text_rows + 2 + ind_rows          # text, 2-row gap, indicator
    text_r0 = (mcu_rows - block_h) // 2
    ind_r0 = text_r0 + text_rows + 2
    return dict(gp=gp, text_x0=text_x0, rpf=rows_per_font_row, seg_w=seg_w, gap=gap,
                ind_x0=ind_x0, ind_rows=ind_rows, mcu_rows=mcu_rows, text_r0=text_r0,
                text_rows=text_rows, ind_r0=ind_r0)


def font_row_pixels(L, fr, x):
    """Is pixel x lit in font row fr?"""
    rel = x - L['text_x0']
    if rel < 0:
        return False
    col = rel // L['gp']
    ci, cc = divmod(col, 6)
    if ci >= len(MSG) or cc >= 5:
        return False
    return bool(FONT[MSG[ci]][fr] & (0x10 >> cc))


def ind_color(L, phase, x):
    rel = x - L['ind_x0']
    if rel < 0:
        return BG
    s, off = divmod(rel, L['seg_w'] + L['gap'])
    if s >= 4 or off >= L['seg_w']:
        return BG
    return (DOT_OOR if MSG is MSGS[1] else DOT_LIT) if s == phase else DOT_DIM


class Bits:
    def __init__(self):
        self.out = bytearray()
        self.acc = 0
        self.n = 0

    def put(self, code, n):
        for i in range(n - 1, -1, -1):
            self.acc = (self.acc << 1) | ((code >> i) & 1)
            self.n += 1
            if self.n == 8:
                self.out.append(self.acc)
                if self.acc == 0xFF:
                    self.out.append(0x00)
                self.acc = 0
                self.n = 0

    def flush(self):
        if self.n:
            self.put((1 << (8 - self.n)) - 1, 8 - self.n)


def enc_dc(b, diff):
    a = abs(diff)
    cat = a.bit_length()
    code, n = dc_code(cat)
    b.put(code, n)
    if cat:
        v = diff if diff > 0 else diff + (1 << cat) - 1
        b.put(v, cat)
    b.put(0, 1)  # EOB


def encode_row(w, colors):
    """colors(x) -> (Y,Cb,Cr) at 8-px granularity; chroma sampled at MCU start."""
    b = Bits()
    py = pcb = pcr = 0
    for m in range(w // 16):
        x = m * 16
        for bx in (x, x + 8):
            y = colors(bx)[0] - 128
            enc_dc(b, y - py)
            py = y
        _, cb, cr = colors(x)
        enc_dc(b, (cb - 128) - pcb); pcb = cb - 128
        enc_dc(b, (cr - 128) - pcr); pcr = cr - 128
    b.flush()
    return bytes(b.out)


def row_kinds(L, phase):
    """Per MCU row: ('bg',) / ('font', fr) / ('ind', phase)."""
    kinds = []
    for r in range(L['mcu_rows']):
        if L['text_r0'] <= r < L['text_r0'] + L['text_rows']:
            kinds.append(('font', (r - L['text_r0']) // L['rpf']))
        elif L['ind_r0'] <= r < L['ind_r0'] + L['ind_rows']:
            kinds.append(('ind', phase))
        else:
            kinds.append(('bg',))
    return kinds


def headers(w, h, dri=None):
    out = bytearray(b'\xff\xd8')
    out += b'\xff\xdb\x00\x43\x00' + bytes([8] + [1] * 63)       # DQT: DC q=8, AC q=1
    out += b'\xff\xc0\x00\x11\x08' + h.to_bytes(2, 'big') + w.to_bytes(2, 'big')
    out += b'\x03\x01\x21\x00\x02\x11\x00\x03\x11\x00'           # 4:2:2, all use Q0
    dht = bytes([0x00]) + bytes(DC_BITS) + bytes(DC_VALS) + bytes([0x10]) + bytes(AC_BITS) + bytes(AC_VALS)
    out += b'\xff\xc4' + (len(dht) + 2).to_bytes(2, 'big') + dht
    dri = w // 16 if dri is None else dri
    out += b'\xff\xdd\x00\x04' + dri.to_bytes(2, 'big')             # DRI = 1 MCU row
    out += b'\xff\xda\x00\x0c\x03\x01\x00\x02\x00\x03\x00\x00\x3f\x00'
    return bytes(out)


def build(w, h, phase=0):
    L = layout(w, h)
    rows = {}
    rows[('bg',)] = encode_row(w, lambda x: BG)
    for fr in range(7):
        rows[('font', fr)] = encode_row(w, lambda x, fr=fr: TEXT if font_row_pixels(L, fr, x) else BG)
    for p in range(4):
        rows[('ind', p)] = encode_row(w, lambda x, p=p: ind_color(L, p, x))
    kinds = row_kinds(L, phase)
    jpg = bytearray(headers(w, h))
    for r, k in enumerate(kinds):
        jpg += rows[k]
        jpg += bytes([0xFF, 0xD0 + (r & 7)]) if r < len(kinds) - 1 else b'\xff\xd9'
    return bytes(jpg), rows, L


def reset_frame(w, h):
    """Flat background with DRI 0 and no RSTn, sent before the handover to live video: the
    hardware encoder's frames have no DRI, and a decoder that keeps the last one (Intel QSV)
    then decodes only their first MCU row (issue #21)."""
    b = Bits()
    enc_dc(b, BG[0] - 128)                      # first Y block; the predictors then stay flat
    for _ in range(3):
        enc_dc(b, 0)
    for _ in range((w // 16) * (h // 8) - 1):
        for _ in range(4):
            enc_dc(b, 0)
    b.flush()
    return headers(w, h, 0) + bytes(b.out) + b'\xff\xd9'


if __name__ == '__main__':
    w, h = int(sys.argv[1]), int(sys.argv[2])
    if len(sys.argv) > 3 and sys.argv[3] == 'reset':
        jpg = reset_frame(w, h)
        open(sys.argv[4] if len(sys.argv) > 4 else '/dev/null', 'wb').write(jpg)
        print(f'{w}x{h}: reset frame={len(jpg)} B')
        sys.exit(0)
    phase = int(sys.argv[3]) if len(sys.argv) > 3 else 0
    MSG = MSGS[int(sys.argv[5])] if len(sys.argv) > 5 else MSGS[0]
    jpg, rows, L = build(w, h, phase)
    out = sys.argv[4] if len(sys.argv) > 4 else '/dev/null'
    open(out, 'wb').write(jpg)
    print(f'{w}x{h}: jpeg={len(jpg)} B, header={len(headers(w, h))} B, '
          f'max row={max(len(v) for v in rows.values())} B, bg row={len(rows[("bg",)])} B, layout={L}')
