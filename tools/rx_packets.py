#!/usr/bin/env python3
"""Snapshot the HDMI receiver's packet registers on an open-ms2130 card (Linux, hidraw), to find
where an InfoFrame lands: save one snapshot while the source doesn't send it and one while it
does, then diff them.

  rx_packets.py save FILE      read 0xE300-0xE5FF and the packet status 0xEF80-0xEF8F
  rx_packets.py diff A B       the 32-bit words that differ between two snapshots
  rx_packets.py find FILE      InfoFrame OUIs in a snapshot (Dolby, HDMI 1.4, HDMI Forum, HDR10+),
                               and the vendor InfoFrame the receiver holds, decoded if it's Dolby's

Read-only: HID op 0xB5, one byte at a time, as one script at a time. The receiver's HDCP
registers (0xE0C0-0xE0FF) are outside the ranges read. Take snapshots with a signal locked: with
no signal the firmware resets the receiver every few seconds, and reads during a reset are junk.
The receiver keeps the last InfoFrame of each kind, so a snapshot can show one from an earlier
source; the diff is what tells. Where the vendor InfoFrame (VSIF) lands and that 0xEF80 bit 15
marks a fresh one: EvoSems' measurements on an MS2130S."""
import fcntl
import glob
import os
import sys

RANGES = [(0xE300, 0xE600), (0xEF80, 0xEF90)]
OUIS = {"Dolby": b"\x46\xd0\x00", "HDMI 1.4": b"\x03\x0c\x00", "HDMI Forum": b"\xd8\x5d\xc4",
        "HDR10+": b"\x8b\x84\x90"}
KNOWN = [(0xE3A0, 0xE3B0, "AVI InfoFrame"), (0xE4C0, 0xE4E0, "DRM (HDR) InfoFrame"),
         (0xE3E0, 0xE3E8, "VSIF OUI, checksum, length"), (0xE368, 0xE380, "VSIF PB4..PB27"),
         (0xEF80, 0xEF84, "packet status (bit 15 = VSIF, 18 = AVI, 30 = DRM)")]


def ioc(nr, size):  # _IOC(READ|WRITE, 'H', nr, size): HIDIOCSFEATURE / HIDIOCGFEATURE
    return (3 << 30) | (size << 16) | (ord("H") << 8) | nr


def open_card():
    for path in sorted(glob.glob("/sys/class/hidraw/hidraw*")):
        with open(path + "/device/uevent") as f:
            ev = f.read()
        if "0000345F:0000213" in ev.upper():  # MS2130 or MS2131
            name = next((l.split("=", 1)[1] for l in ev.splitlines() if l.startswith("HID_NAME=")), "?")
            node = "/dev/" + os.path.basename(path)
            print(f"{name} at {node}", file=sys.stderr)
            return os.open(node, os.O_RDWR)
    sys.exit("no MS2130 / MS2131 found")


def read(fd, addr):
    fcntl.ioctl(fd, ioc(0x06, 9), bytearray([0, 0xB5, addr >> 8, addr & 0xFF]).ljust(9, b"\0"))
    buf = bytearray(9)
    fcntl.ioctl(fd, ioc(0x07, 9), buf)
    r = buf[1:]
    if r[0] != 0xB5 or r[1] != addr >> 8 or r[2] != addr & 0xFF:
        sys.exit(f"unexpected answer at {addr:04X}: {bytes(r).hex()} (is open-ms2130 running?)")
    return r[3]


def word(fd, a):
    """Read until two reads in a row agree (a receiver reset can land in the middle). Counters never
    do, e.g. 0xE390 with a live signal: take the last value then."""
    last = None
    for _ in range(5):
        w = bytes(read(fd, a + i) for i in range(4))
        if w == last:
            return w
        last = w
    print(f"note: {a:04X} keeps changing", file=sys.stderr)
    return last


def locked(fd):
    fcntl.ioctl(fd, ioc(0x06, 9), bytearray([0, 0xA1, 0]).ljust(9, b"\0"))
    buf = bytearray(9)
    fcntl.ioctl(fd, ioc(0x07, 9), buf)
    return buf[1] == 0xA1 and bool(buf[3] & 1)  # status page 0, d0 bit 0 = HDMI locked


def load(name):
    snap = {}
    with open(name) as f:
        for line in f:
            if line.strip() and not line.startswith("#"):
                a, b = line.split()
                snap[int(a, 16)] = bytes.fromhex(b)
    return snap


def label(a):
    return next((t for lo, hi, t in KNOWN if lo <= a < hi), "")


def save(name):
    fd = open_card()
    if not locked(fd):
        print("warning: no HDMI signal locked; the snapshot may hold junk from receiver resets", file=sys.stderr)
    with open(name, "w") as f:
        f.write("# address, 4 bytes in address order\n")
        for lo, hi in RANGES:
            for a in range(lo, hi, 4):
                f.write(f"{a:04X} {word(fd, a).hex()}\n")
    os.close(fd)
    print(f"saved {name}")


def diff(a, b):
    sa, sb = load(a), load(b)
    n = 0
    for addr in sorted(sa):
        if sa[addr] != sb.get(addr):
            n += 1
            extra = ""
            if addr == 0xEF80:
                va, vb = int.from_bytes(sa[addr], "little"), int.from_bytes(sb[addr], "little")
                new = [i for i in range(32) if vb >> i & 1 and not va >> i & 1]
                extra = f"  newly set bits: {new}" if new else ""
            print(f"{addr:04X}  {sa[addr].hex(' ')}  ->  {sb[addr].hex(' ')}  {label(addr)}{extra}")
    print(f"{n} words differ")


def find(name):
    snap = load(name)
    for lo, hi in RANGES:
        data = b"".join(snap[a] for a in range(lo, hi, 4))
        for what, oui in OUIS.items():
            i = data.find(oui)
            while i >= 0:
                print(f"{what} OUI at {lo + i:04X}  (bytes around: {data[max(0, i - 4):i + 8].hex(' ')})")
                i = data.find(oui, i + 1)
    vsif(snap)


def byte(snap, a):
    return snap[a & ~3][a & 3]


def vsif(snap):
    """The VSIF in the receiver: OUI (PB1..PB3), checksum (PB0) and length at 0xE3E0, PB4.. at 0xE368"""
    oui = bytes(byte(snap, 0xE3E0 + i) for i in range(3))
    n = byte(snap, 0xE3E4) & 0x1F
    if not 4 <= n <= 27:
        print(f"VSIF slot: length {n}, nothing to decode")
        return
    pb = [byte(snap, 0xE3E3)] + list(oui) + [byte(snap, 0xE368 + i) for i in range(n - 3)]
    ok = (0x81 + 1 + n + sum(pb)) & 0xFF == 0
    fresh = byte(snap, 0xEF81) & 0x80
    name = next((w for w, o in OUIS.items() if o == oui), oui[::-1].hex("-"))
    print(f"VSIF slot: {name}, length {n}, checksum {'ok' if ok else 'BAD'}, "
          f"{'fresh (0xEF80 bit 15 set)' if fresh else 'old (0xEF80 bit 15 clear: maybe left from before)'}")
    if name == "Dolby":  # PB4: bit 1 = Dolby Vision signal, bit 0 = low latency
        print(f"  Dolby Vision signal: {pb[4] >> 1 & 1}, low latency: {pb[4] & 1}, PB4..: {bytes(pb[4:]).hex(' ')}")


if __name__ == "__main__":
    cmds = {"save": (save, 1), "diff": (diff, 2), "find": (find, 1)}
    if len(sys.argv) < 2 or sys.argv[1] not in cmds or len(sys.argv) != 2 + cmds[sys.argv[1]][1]:
        sys.exit(__doc__)
    fn, _ = cmds[sys.argv[1]]
    fn(*sys.argv[2:])
