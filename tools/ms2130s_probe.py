#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Read HDMI timing or USB clock registers from stock MS2130S firmware via Linux hidraw."""
import argparse
import fcntl
from pathlib import Path

# Linux HIDIOCSFEATURE(9) and HIDIOCGFEATURE(9), asm-generic ioctl layout.
SET_FEATURE = 0xC0094806
GET_FEATURE = 0xC0094807
HID_ID = "HID_ID=0003:0000345F:00002132"


def find_device(name):
    nodes = []
    for node in Path("/sys/class/hidraw").glob("hidraw*"):
        if name and name != Path("/dev") / node.name:
            continue
        if HID_ID in (node / "device/uevent").read_text().splitlines():
            nodes.append(Path("/dev") / node.name)
    if not nodes:
        raise ValueError("No matching MS2130S (345f:2132) hidraw device")
    if len(nodes) > 1:
        raise ValueError("Select one MS2130S by path: " + ", ".join(map(str, nodes)))
    return nodes[0]


def read32(fd, addr):
    # Stock B5 echoes the opcode and big-endian address, followed by four
    # consecutive register bytes. Report ID 1 is part of both transfers.
    prefix = bytes([1, 0xB5, addr >> 8, addr & 0xff])
    request = bytearray(prefix).ljust(9, b"\0")
    reply = bytearray(9)
    reply[0] = 1
    if fcntl.ioctl(fd, SET_FEATURE, request) != 9:
        raise OSError("Short HID request")
    if fcntl.ioctl(fd, GET_FEATURE, reply) != 9 or reply[:4] != prefix:
        raise OSError(f"Invalid HID reply for 0x{addr:04X}. Close other HID clients.")
    return int.from_bytes(reply[4:8], "little")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("device", nargs="?", type=Path, help="/dev/hidrawN if multiple cards")
    parser.add_argument("--usb", action="store_true", help="dump stock USB clock and wrapper bytes")
    args = parser.parse_args()
    try:
        node = find_device(args.device)
        with node.open("r+b", buffering=0) as fd:
            if args.usb:
                for base in (0xD140, 0xD144, 0xD148, 0xD14C, 0xD150, 0xD154,
                             0xF004, 0xF008, 0xF00C, 0xF080, 0xF208, 0xF214, 0xF220, 0xF728, 0xF73C):
                    values = read32(fd, base).to_bytes(4, "little")
                    print(f"0x{base:04X}  {values.hex(' ')}")
                return
            htotal = read32(fd, 0xE14C) >> 16
            hact = read32(fd, 0xE150) & 0xffff
            vact = read32(fd, 0xE168) & 0xffff
            ticks = read32(fd, 0xE160)
    except (OSError, ValueError) as exc:
        parser.error(str(exc))
    print(f"{node} MS2130S HDMI RX: HACT={hact} VACT={vact} HTOTAL={htotal} ticks={ticks}")
    if 100000 <= ticks <= 1200000 and 0 < hact <= htotal and vact:
        print(f"Estimated refresh at 24 MHz: {24000000 / ticks:.3f} Hz")
    else:
        print("Timing out of range")


if __name__ == "__main__":
    main()
