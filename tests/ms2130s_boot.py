#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Run the linked MS2130S firmware in uCsim with synthetic DWC3 events."""
from pathlib import Path
import re
import struct
import subprocess
import sys
import tempfile


def put(addr, data):
    return f"set mem xram {addr:#x} " + " ".join(map(str, data))


def bridge(addr, data, base, write=False):
    # Back the controller's last 4 KiB of SRAM and Cxxx registers with
    # separate simulator XRAM pages. Register reads return canned responses.
    offset = f"{base}+((sfr[{addr+1}]&15)<<8)+sfr[{addr}]"
    commands = []
    for i in range(4):
        reg, mem = f"sfr[{data+i}]", f"xram[{offset}+{i}]"
        dst, src = (mem, reg) if write else (reg, mem)
        commands.append(f"expression {dst}={src}")
    return ";".join(commands) + ";run"


def simulate(build, ss):
    symbols = (build / "open_ms2130.map").read_text()
    poll = int(re.search(r"C:\s+([\dA-Fa-f]+)\s+_usb_hid_poll\b", symbols)[1], 16)
    # 3xxx = DMA, 4xxx = register responses, 5xxx = register writes.
    cmds = ['file "open_ms2130.ihx"', 'fill xram 0 65535 0',
            f'set mem xram 0xd156 {7 if ss else 2}', f'break {poll:#x}',
            'break sfr w 0xd6', 'commands 2 ' + bridge(0xd5, 0xd1, 0x4000),
            'break sfr w 0xde', 'commands 3 ' + bridge(0xdd, 0xd9, 0x3000),
            'break sfr w 0xdc', 'commands 4 ' + bridge(0xdd, 0xd9, 0x3000, True),
            'break sfr w 0xd4', 'commands 5 ' + bridge(0xd5, 0xd1, 0x5000, True),
            'run', 'dx 0xd140 0xd157', 'dx 0xf738 0xf73f',
            'dx 0x5700 0x570f', 'dx 0x3800 0x380f',
            f'set mem xram 0x470c {4 if ss else 0}']
    pos = 0

    def events(*words):
        nonlocal pos
        for word in words:
            cmds.append(put(0x3a00 + pos, struct.pack("<I", word)))
            pos = (pos + 4) % 256
        cmds.extend([put(0x440c, [4 * len(words)]), 'run'])

    def control(setup, data=b''):
        cmds.append(put(0x3b00, bytes.fromhex(setup)))
        events(0x40)  # SETUP complete
        if setup.startswith(('80', '81', 'a1')):
            cmds.extend(['dx 0x3800 0x380f', 'dx 0x3c00 0x3c4f'])
            events(0x42, 0x20c0, 0x40)  # IN complete, OUT status ready/complete
        else:
            if data:
                cmds.append(put(0x3c00, data))
                events(0x40)
            events(0x20c2, 0x42)

    events(0x101, 0x201)  # bus reset, connect done
    control("80 06 00 01 00 00 12 00")
    control("00 05 03 00 00 00 00 00")
    control("80 06 00 02 00 00 ff 00")
    control("00 09 01 00 00 00 00 00")
    control("81 06 00 22 04 00 17 00")

    def report(payload):
        control("21 09 01 03 04 00 09 00", bytes.fromhex("01 " + payload).ljust(9, b"\0"))

    report("b5 d1 48")
    control("a1 01 01 03 04 00 09 00")
    # Trace SPI bytes after startup. Model a NOR that is always ready.
    listing = (build / "spi_flash.rst").read_text()
    store = re.search(r"^ +([0-9A-F]+) F5 C9 .*mov\s+_SPIDAT,a", listing, re.M)
    after_store = int(store[1], 16) + 2
    cmds.extend([f'break {after_store:#x}',
                 'commands 6 expression /x sfr[0xc9];expression sfr[0xc9]=0x5a;run'])
    report("fe")
    report("f8 01 01 80 30 00 04")
    report("f8 00 11 22 33 44")
    report("f7 01 01 80 30 00 04")
    report("f7 00")
    control("a1 01 01 03 04 00 09 00")
    report("f8 01 01 80 30 00 04")
    events(0x101, 0x201)
    control("80 06 00 01 00 00 12 00")
    control("00 09 01 00 00 00 00 00")
    report("f8 00 55 66 77 88")  # stale continuation must not program flash
    control("21 09 01 03 04 00 09 00", bytes([0xfe]) + bytes(8))  # invalid report ID
    with tempfile.TemporaryDirectory() as tmp:
        script = Path(tmp) / 'boot.sim'
        script.write_text('\n'.join(cmds) + '\n')
        out = subprocess.run(['s51', '-q', '-b', '-c', '-'], cwd=build,
                             input=f'exec "{script}"\nquit\n', text=True,
                             capture_output=True, timeout=15, check=True).stdout
    stops = re.findall(rf"^Stop at 0x{poll:06x}: .*Breakpoint", out, re.M)
    assert len(stops) == cmds.count('run'), "firmware did not return to polling after each event group"
    # Ignore "set mem" echoes. The dx dumps have exactly one space after
    # the address and eight bytes per row.
    rows = {}
    for addr, hexdata in re.findall(r"^0x(....) ((?:[0-9a-f]{2} ){8})", out, re.M):
        rows.setdefault(int(addr, 16), []).append(bytes.fromhex(hexdata))
    assert rows[0xd140][0] == bytes.fromhex("20 02 00 20 00 03 00 00")
    assert rows[0xd148][0] == bytes.fromhex("64 00 00 00 00 00 00 00")
    assert rows[0xf738][0][4:6] == bytes([2, 3])
    assert rows[0xd150][0][0] == 1
    assert rows[0x5700][0][4:] == bytes.fromhex("00 00 00 80")  # DCTL.RUN_STOP
    assert rows[0x3800][0][:4] == bytes.fromhex("00 fb 00 00")  # SETUP buffer
    lengths = [int.from_bytes(row[:4], "little") for row in rows[0x3808]]
    assert lengths == [8, 18, 76 if ss else 70, 23, 9, 9, 18], lengths
    responses = [b"".join(rows[addr][i] for addr in range(0x3c00, 0x3c50, 8))[:n]
                 for i, n in enumerate(lengths[1:])]
    device, config, hid, reg, flash, reset = responses
    assert device == reset and device[8:12] == bytes.fromhex("5f 34 32 21")
    assert device[7] == (9 if ss else 64)
    assert config[2:5] == bytes([len(config), 0, 5])
    for i in range(4):
        assert config[9+i*9:18+i*9] == bytes([9, 4, i, 0, 0, 255, 0, 0, 0])
    assert config[45:51] == bytes([9, 4, 4, 0, 1, 3])
    assert config[60:63] == bytes([0x22, len(hid), 0])
    assert config[63:70] == bytes.fromhex("07 05 84 03 40 00 10")
    assert config[70:] == (bytes.fromhex("06 30 00 00 40 00") if ss else b"")
    assert hid[7:9] == bytes([0x85, 1]) and hid[-5:] == bytes.fromhex("95 08 b1 02 c0")
    assert reg[:5] == bytes.fromhex("01 b5 d1 48 64")
    assert flash[:5] == bytes.fromhex("01 5a 5a 5a 5a")
    trace = bytes(int(x, 16) for x in re.findall(
        rf"^([0-9a-f]+)\n90\nSimulation started, PC=0x{after_store:06x}", out, re.M))
    expected = bytearray.fromhex("06 d8 00 00 00 05 ff")
    for sector in range(9):
        expected.extend([6, 0x20, 1, sector * 16, 0, 5, 255])
    expected.extend(bytes.fromhex("06 02 01 80 30 11 22 33 44 05 ff 03 01 80 30 ff ff ff ff"))
    assert trace == expected, trace.hex()
    print(("SuperSpeed" if ss else "High-Speed") + " simulated boot, EP0, SPI and reset passed")


if __name__ == "__main__":
    for ss in (False, True):
        simulate(Path(sys.argv[1] if len(sys.argv) > 1 else 'build-ms2130s'), ss)
