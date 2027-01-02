#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Run the linked MS2130S firmware in uCsim with synthetic DWC3 events."""
from concurrent.futures import ProcessPoolExecutor
from pathlib import Path
import re
import struct
import subprocess
import sys
import tempfile
import threading


def put(addr, data):
    return f"set mem xram {addr:#x} " + " ".join(map(str, data))


def bridge(addr, data, base, write=False):
    # Back the controller's last 4 KiB of SRAM and Cxxx registers with
    # separate simulator XRAM pages. Register reads return canned responses. SRAM below
    # 0xF000 (video and audio buffers) shares a page of its own at 0x7000.
    offset = f"{base}+((sfr[{addr+1}]&15)<<8)+sfr[{addr}]"
    if base == 0x3000:
        offset += f"+(sfr[{addr+1}]<240)*0x4000"
    commands = []
    for i in range(4):
        reg, mem = f"sfr[{data+i}]", f"xram[{offset}+{i}]"
        dst, src = (mem, reg) if write else (reg, mem)
        commands.append(f"expression {dst}={src}")
    return ";".join(commands) + ";run"


def dumps(out):
    """address -> every row that a dx printed there, in order. "set mem" echoes don't count: a dump has exactly one space
    after the address, and eight bytes per row."""
    rows = {}
    for addr, hexdata in re.findall(r"^0x(....) ((?:[0-9a-f]{2} ){8})", out, re.M):
        rows.setdefault(int(addr, 16), []).append(bytes.fromhex(hexdata))
    return rows


def run_simulator(build, cmds, poll):
    """Feed uCsim one script up to each "run", then wait until it has stopped at usb_hid_poll.
    It reads ahead while the program runs, so one long script could dump unfinished work."""
    stopped = re.compile(rb"^Stop at 0x%06x: .*Breakpoint" % poll, re.M)
    out = bytearray()
    with tempfile.TemporaryDirectory() as tmp:
        sim = subprocess.Popen(['s51', '-q', '-b', '-c', '-'], cwd=build, stdin=subprocess.PIPE,
                               stdout=subprocess.PIPE, stderr=subprocess.DEVNULL)
        timer = threading.Timer(90, sim.kill)
        timer.start()
        try:
            batch = []
            for n, cmd in enumerate(cmds):
                batch.append(cmd)
                if cmd != 'run' and n + 1 < len(cmds):
                    continue
                script = Path(tmp) / f'{n}.sim'
                script.write_text('\n'.join(batch) + '\n')
                batch = []
                sim.stdin.write(f'exec "{script}"\n'.encode())
                sim.stdin.flush()
                line = len(out)  # start of the first line not searched yet
                while cmd == 'run' and not stopped.search(out, line):
                    line = max(line, out.rfind(b"\n") + 1)
                    chunk = sim.stdout.read1(65536)
                    assert chunk, "simulator ended or timed out before returning to polling"
                    out += chunk
            sim.stdin.write(b'quit\n')
            sim.stdin.close()
            out += sim.stdout.read()
        finally:
            timer.cancel()
            sim.kill()
            sim.wait()
    return out.decode()


MARK = [0x4f, 0x4b]     # in the header of an image that has had USB working (src/flash_image.h)
# SPI bytes at the start: read the header's first 14 bytes, program the magic to 00 00, read again
CLEAR_HEADER = bytes.fromhex("03 00 00 00" + "ff" * 14 + "06 02 00 00 00 00 00 05 ff 03 00 00 00 ff ff")


def simulate(build, ss, dead_flash=False, hang=False, restart=False, reload=False):
    symbols = (build / "open_ms2130.map").read_text()
    poll = int(re.search(r"C:\s+([\dA-Fa-f]+)\s+_usb_hid_poll\b", symbols)[1], 16)
    trial_boot = "_flash_trial_poll " in symbols        # not in a release: no byte to the flash before USB
    # a release has none of the trial boot's variables: bytes that stay 0
    cleared, trial_state = (int(re.search(rf"D:\s+([\dA-Fa-f]+)\s+_trial_dbg_{s}\b", symbols)[1], 16) if trial_boot else a
                            for s, a in (("cleared", 0x6010), ("state", 0x6018)))
    listing = (build / "spi_flash.rst").read_text()
    store = re.search(r"^ +([0-9A-F]+) F5 C9 .*mov\s+_SPIDAT,a", listing, re.M)
    after_store = int(store[1], 16) + 2
    # 3xxx = DMA, 4xxx = register responses, 5xxx = register writes.
    cmds = ['file "open_ms2130.ihx"', 'fill xram 0 65535 0',
            f'set mem xram 0xd156 {7 if ss else 2}',
            # HDMI: receiver clock locked, PHY transactions complete, 5V and a stable clock
            put(0xd1d6, [7]), put(0xefe3, [0x10]), put(0xe003, [0x0f]), put(0xe09c, [0x55, 0x2b, 3, 0]),
            f'break {poll:#x}',
            'break sfr w 0xd6', 'commands 2 expression xram[0x6004]=1;' + bridge(0xd5, 0xd1, 0x4000),
            'break sfr w 0xde', 'commands 3 ' + bridge(0xdd, 0xd9, 0x3000),
            'break sfr w 0xdc', 'commands 4 ' + bridge(0xdd, 0xd9, 0x3000, True),
            # A write to GEVNTCOUNT acknowledges one event. Filling the data registers for a
            # read stops here as well: 6004 tells them apart.
            'break sfr w 0xd4', 'commands 5 expression xram[0x440c]=xram[0x440c]'
            '-4*(sfr[0xd5]==12)*((sfr[0xd6]&15)==4)*(xram[0x440c]>0)*(xram[0x6004]==0);expression xram[0x6004]=0;' + bridge(0xd5, 0xd1, 0x5000, True),
            # Boot-time SPI: 6000 counts bytes, 6100 holds the flash's replies, 6200 the
            # bytes sent. The header reads as valid, then as cleared.
            # With dead_flash everything after the first header read answers FF.
            f'fill xram 0x6100 0x61ff {0xff if dead_flash else 0x5a}', put(0x6104, [0x3c, 0xc3]),
            *([] if dead_flash else [put(0x611f, [0, 0])]),
            *([put(0x6110, MARK)] if hang else []),
            f'break {after_store:#x}',
            'commands 6 expression xram[0x6200+xram[0x6000]]=sfr[0xc9];'
            'expression sfr[0xc9]=xram[0x6100+xram[0x6000]];'
            f'expression xram[0x6100+xram[0x6000]]={0xff if dead_flash else 0x5a};'
            'expression xram[0x6000]=xram[0x6000]+1;run',
            'run', 'dx 0x6200 0x6227', f'dx {cleared:#x} {cleared + 7:#x}', 'dx 0xd140 0xd157', 'dx 0xf738 0xf73f',
            'dx 0x5700 0x570f', 'dx 0x3800 0x380f',
            f'set mem xram 0x470c {4 if ss else 0}']
    if hang:
        # An image with the mark. Run on until the watchdog is armed, then loop forever at FFF0 shortly before
        # it is due. "late": after USB has worked for a while
        ticks, why = (int(re.search(rf"D:\s+([\dA-Fa-f]+)\s+_{s}\b", symbols)[1], 16) for s in ("wd_ticks", "restart_dbg_why"))
        cmds.extend(['run'] * 6 + [put(ticks, [0xf0, 0x21]), 'set mem rom 0xfff0 0x80 0xfe', 'pc 0xfff0',
                                  put(0x1fe8, [int(hang == 'late')]), 'fill xram 0x6100 0x61ff 0x5a', put(0x6104, [0x3c, 0xc3]),
                                  put(0x6110, MARK), put(0x611f, [0, 0]), put(0x6000, [0]),
                                  'run', 'dx 0x1fc0 0x1fd7', f'dx {why:#x} {why + 7:#x}',
                                  'dx 0x6200 0x6227', f'dx {cleared:#x} {cleared + 7:#x}'])
        out = run_simulator(build, cmds, poll)
        found = re.findall(r"^0x(....) ((?:[0-9a-f]{2} ){8})", out, re.M)
        rows = {int(a, 16): bytes.fromhex(h) for a, h in found}
        # The power-up only read the header
        first = {}
        for a, h in found:
            first.setdefault(int(a, 16), bytes.fromhex(h))
        boot, again = (b"".join(r[a] for a in range(0x6200, 0x6228, 8)) for r in (first, rows))
        assert (boot[:18] == CLEAR_HEADER[:18] or not trial_boot) and 6 not in boot and not first[cleared][0], boot.hex()
        record = rows[0x1fc0] + rows[0x1fc8]
        assert record[:3] == bytes([0xa5, 0x5a, 1]), record.hex()
        assert record[8:10] == bytes([0xff, 0xf0]), record.hex()  # PC of the loop
        if hang == 'late':
            assert rows[why][0] == 0x80 and 6 not in again and not rows[cleared][0], again.hex()
        else:
            assert rows[why][0] == 0x81, rows[why].hex()
            if trial_boot: assert again[:33] == CLEAR_HEADER and rows[cleared][0] == 1, again.hex()
            else: assert 6 not in again, again.hex()
        print(f"A simulated hang {'after' if hang == 'late' else 'before'} USB had worked restarted the firmware and left its address")
        return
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
        if setup.startswith(('80', '81', 'a1', 'a2', 'c1')):
            cmds.extend(['dx 0x3810 0x381f', 'dx 0x3890 0x38af', 'dx 0x3000 0x37ff', 'dx 0x3c00 0x3fff'])
            events(0x42, 0x20c0)  # IN complete, OUT status ready
            # The S core can write the old SETUP TRB back this late. It must
            # not land on the OUT status TRB.
            cmds.append(put(0x3800, struct.pack("<4I", 0xfb00, 0, 8, 0xc23)))
            cmds.extend(['dx 0x3820 0x382f', 'dx 0x5800 0x581f'])
            events(0x40)  # OUT status complete
        else:
            if data:
                cmds.append('dx 0x3828 0x382b')  # OUT data TRB length
                cmds.append(put(0x3c00, data))
                events(0x40)
            events(0x20c2, 0x42)

    events(0x101, 0x201)  # bus reset, connect done
    control("80 06 00 01 00 00 12 00")
    control("00 05 03 00 00 00 00 00")
    control("80 06 00 02 00 00 00 0c")
    control("00 09 01 00 00 00 00 00")
    control("81 06 00 22 04 00 17 00")
    control("a1 81 00 01 01 00 22 00")  # UVC probe
    # Volume and mute: range, set to -6 dB, read back; sampling rate of the endpoint
    control("a1 82 00 02 02 02 02 00")
    control("21 01 00 02 02 02 02 00", struct.pack("<h", -6 * 256))
    control("a1 81 00 02 02 02 02 00")
    control("21 01 00 01 02 02 01 00", b"\1")
    control("a1 81 00 01 02 02 01 00")
    control("a2 81 00 01 82 00 03 00")

    def report(payload):
        control("21 09 01 03 04 00 09 00", bytes.fromhex("01 " + payload).ljust(9, b"\0"))

    if restart:
        # "open-ms2130-ctl restart" writes FFFF = 1. The flash header is valid by now
        core, why = (int(re.search(rf"[CD]:\s+([\dA-Fa-f]+)\s+_{s}\b", symbols)[1], 16)
                     for s in ("dwc3_core_init", "restart_dbg_why"))
        cmds.extend([f'break {core:#x}', 'commands 7 dx 0x5700 0x5707;run'])
        cmds.extend(['run'] * 150)      # the waits in hdmirx_init() poll USB too: get to the main loop
        report("b6 ff ff 01")
        cmds.extend(['fill xram 0x6100 0x61ff 0x5a', put(0x6104, [0x3c, 0xc3]), 'fill xram 0x6200 0x62ff 0', put(0x6000, [0]),
                     put(0x4704, [0, 0, 0, 0x80])])   # DCTL reads as running
        for n in range(1, 4):   # the 10 Hz poll looks at the USB time in DSTS every 8th pass, then takes 8 more
            cmds.extend([put(0x470c, struct.pack("<I", (1 << 22) | (n * 900) << 3 | (4 if ss else 0)))] + ['run'] * 20)
        cmds.extend(['dx 0x6200 0x620f', f'dx {why:#x} {why + 7:#x}', f'dx {trial_state:#x} {trial_state + 7:#x}', 'dx 0x1fc0 0x1fc7',
                     'dx 0x1fe4 0x1feb', 'dx 0xf060 0xf067'])
        pos = 0                 # a new event buffer
        events(0x101, 0x201)
        control("80 06 00 01 00 00 12 00")
        rows = dumps(run_simulator(build, cmds, poll))
        assert rows[why][-1][0] == 1, "did not restart"
        # The controller was stopped and reset before its new set-up
        assert rows[0x5700][-1][4:] == bytes.fromhex("00 00 00 40"), rows[0x5700][-1].hex()
        # The header was read and left alone, with nothing to put back; not a watchdog restart
        sent = rows[0x6200][-1] + rows[0x6208][-1]
        assert (sent[:4] == bytes([3, 0, 0, 0]) or not trial_boot) and 6 not in sent, sent.hex()
        assert rows[trial_state][-1][0] == 0 and rows[0x1fc0][-1][:3] == bytes([0xa5, 0x5a, 0]) and rows[0x1fe4][-1][0] == 0
        assert rows[0x3c08][-1][:4] == bytes.fromhex(f"5f 34 {PID} 21"), rows[0x3c08][-1].hex()   # USB ID
        print("A simulated restart on request connected again")
        return

    if reload:
        # HID A4: into the ROM with a reset. Here the "ROM" starts the same program again
        why = int(re.search(r"D:\s+([\dA-Fa-f]+)\s+_restart_dbg_why\b", symbols)[1], 16)
        ask, answer = "a4 01 4c 44", "a1 01 01 03 04 00 09 00"
        cmds.extend(['set mem sfr 0xfa 1', 'break sfr w 0xfe',
                     'commands 7 expression xram[0x6008]=sfr[0xfa]+2;expression xram[0x6009]=xram[0x6009]+1;pc 0;run'])
        cmds.extend(['run'] * 150)
        header = ['fill xram 0x6100 0x61ff 0x5a', put(0x6104, [0x3c, 0xc3]), put(0x6000, [0])]
        if trial_boot:
            cmds.extend([put(trial_state, [1])] + header)
            report(ask)             # the header is not written back yet: refused
            control(answer)
            cmds.append(put(trial_state, [5]))
        cmds.extend(header)
        report(ask)
        control(answer)
        cmds.extend(header + [put(0x611f, [0, 0]), put(0x4704, [0, 0, 0, 0x80])])
        for n in range(1, 4):
            cmds.extend([put(0x470c, struct.pack("<I", (1 << 22) | (n * 900) << 3 | (4 if ss else 0)))] + ['run'] * 20)
        cmds.extend(['dx 0x6008 0x600f', f'dx {why:#x} {why + 7:#x}', f'dx {cleared:#x} {cleared + 7:#x}'])
        rows = dumps(run_simulator(build, cmds, poll))
        answers = [r[1:4] for r in rows[0x3c00] if r[1] == 0xa4]
        assert answers[0] == bytes([0xa4, 1, 5 if trial_boot else 0]) and answers[-1] == bytes([0xa4, 1, 0]), answers
        assert rows[0x6008][-1][:2] == bytes([2, 1]), rows[0x6008][-1].hex()    # FA was 0, one reset
        assert rows[why][-1][0] == 0    # a cold start, with its own trial boot
        if trial_boot: assert rows[cleared][-1][0] == 1
        print("A simulated reload went through the ROM's reset")
        return

    report("b5 d1 48")
    control("a1 01 01 03 04 00 09 00")
    report("a1 04")
    control("a1 01 01 03 04 00 09 00")
    # Settings: the S has no latency mode, and this flash's ID leaves no room for the store
    for setting in ("a2 01", "a2 04 01 01", "a2 04 01 00", "a2 84 01 01"):
        report(setting)
        control("a1 01 01 03 04 00 09 00")
    # Trace SPI bytes after startup. Model a NOR that is always ready.
    cmds.extend(['commands 6 expression /x sfr[0xc9];expression sfr[0xc9]=0x5a;run'])
    report("fe")
    # The first page, then a short last one: this must not complete the header.
    # tests/flash_update_test.c covers whole images.
    page = bytes.fromhex("3c c3") + bytes(range(2, 256))
    report("f8 01 00 00 00 01 00")
    for i in range(0, 256, 6):
        report("f8 00 " + page[i:i+6].hex())
    report("f8 01 01 80 00 00 04")
    report("f8 00 11 22 33 44")
    report("f7 01 01 80 30 00 04")
    report("f7 00")
    control("a1 01 01 03 04 00 40 00")  # ms213x_flash reads 64 bytes from an S device
    # Whole-page requests: start, page 0 as one transfer, status, then read two pages
    control("41 01 %s 21 04 00 00 00" % PID)   # this board's product ID
    control("41 02 00 00 04 00 00 01", page)
    control("c1 04 00 00 04 00 08 00")
    control("c1 03 00 00 04 00 00 02")
    report("f8 01 01 80 30 00 04")
    events(0x101, 0x201)
    control("80 06 00 01 00 00 12 00")
    control("00 09 01 00 00 00 00 00")
    report("f8 00 55 66 77 88")  # stale continuation must not program flash
    control("21 09 01 03 04 00 09 00", bytes([0xfe]) + bytes(8))  # invalid report ID
    cmds.extend(['dx 0xd1c0 0xd1d7', 'dx 0xf900 0xf907', 'dx 0xf060 0xf067', 'dx 0xe000 0xe007'])
    out = run_simulator(build, cmds, poll)
    stops = re.findall(rf"^Stop at 0x{poll:06x}: .*Breakpoint", out, re.M)
    assert len(stops) == cmds.count('run'), "firmware did not return to polling after each event group"
    rows = dumps(out)
    if dead_flash:
        assert rows[cleared][0][0] == 0
        assert rows[0x5700][0][4:] == bytes.fromhex("00 00 00 80")  # DCTL.RUN_STOP
        print("Simulated boot with a dead flash reached USB")
        return
    boot = b"".join(rows[addr][0] for addr in range(0x6200, 0x6228, 8))
    if trial_boot: assert boot[:33] == CLEAR_HEADER and rows[cleared][0][0] == 1, boot.hex()
    else: assert 6 not in boot, boot.hex()
    assert rows[0xd140][0] == bytes.fromhex("20 02 00 20 00 03 00 00")
    assert rows[0xd148][0] == bytes.fromhex("64 00 00 00 00 00 00 00")
    assert rows[0xf738][0][4:6] == bytes([2, 3])
    assert rows[0xd150][0][0] == 1
    assert rows[0x5700][0][4:] == bytes.fromhex("00 00 00 80")  # DCTL.RUN_STOP
    assert rows[0x3800][0][:4] == bytes.fromhex("00 fb 00 00")  # SETUP buffer
    lengths = [int.from_bytes(row[:4], "little") for row in rows[0x3818]]
    # Longer than 1 KB: two chained TRBs (1 KB at FC00, the rest at F000)
    total = 2855 if ss else 2021
    chain = [rows[addr][1] for addr in range(0x3890, 0x38b0, 8)]
    assert chain[0][:2] == b"\0\xfc" and chain[1] == struct.pack("<2I", 1024, 0x455), chain
    assert chain[2][:2] == b"\0\xf0" and chain[3] == struct.pack("<2I", total - 1024, 0xc53), chain
    lengths[1] = total
    assert lengths == [18, total, 23, 34, 2, 2, 1, 3, 9, 9, 9, 9, 9, 9, 9, 8, 512, 18], lengths
    responses = [b"".join(rows[addr][i] for addr in [*range(0x3c00, 0x4000, 8), *range(0x3000, 0x3800, 8)])[:n]
                 for i, n in enumerate(lengths)]
    # DEPCMDPAR1 and the TRB size/control words for every status-OUT stage.
    for i, (status, out_cmd, in_cmd) in enumerate(zip(rows[0x3828], rows[0x5800], rows[0x5810], strict=True)):
        assert status == struct.pack("<2I", 0, 0xc43)
        assert out_cmd[4:] == struct.pack("<I", 0xf820)
        assert in_cmd[4:] == struct.pack("<I", 0xf890 if i == 1 else 0xf810)
    assert len(rows[0x3828]) == len(lengths)
    device, config, hid, probe, vol_min, vol, mute, rate, reg, info, no_latency, hpd_on, hpd_off, unsaved, flash, status, _, reset = responses
    assert struct.unpack('<h', vol_min)[0] < -20 * 256 and vol == struct.pack('<h', -6 * 256)
    assert mute == b'\1' and rate == (48000).to_bytes(3, 'little')
    assert device == reset and device[8:12] == bytes.fromhex(f"5f 34 {PID} 21")
    assert device[7] == (9 if ss else 64)
    assert config[2:5] == struct.pack("<HB", len(config), 5)
    parts, at = [], 0
    while at < len(config):
        assert config[at], at
        parts.append(config[at:at + config[at]])
        at += config[at]
    assert at == len(config)
    interfaces = {p[2]: (p[4], p[5], p[6]) for p in parts if p[1] == 4}
    assert interfaces == {0: (0, 14, 1), 1: (1, 14, 2), 2: (0, 1, 1), 3: (1, 1, 2), 4: (1, 3, 0)}
    first = next(i for i, p in enumerate(parts) if p[1] == 4 and p[2] == 1)
    audio = next(i for i, p in enumerate(parts) if p[1] == 0x0b and p[2] == 2)
    streaming = [p for p in parts[first:audio] if p[1] == 0x24]
    assert streaming[0][3] == 4 and len(streaming[0]) == 17
    assert int.from_bytes(streaming[0][4:6], "little") == sum(map(len, streaming))
    offered, formats = set(), []
    for p in streaming[1:]:  # each format, then its frames
        if p[2] in (4, 6):
            formats.append((p[2], p[4], 0, p[5:9], p[21] if p[2] == 4 else 16))
        elif p[2] in (5, 7):
            kind, count, n, name, bpp = formats[-1]
            formats[-1] = (kind, count, n + 1, name, bpp)
            assert p[2] == kind + 1 and p[3] == n + 1 and len(p) == 26 + 4 * p[25]
            w, h, low, high, size, default = struct.unpack_from("<HHIIII", p, 5)
            ivals = struct.unpack_from(f"<{p[25]}I", p, 26)
            fps = [round(1e7 / i) for i in ivals]
            assert size == w * h * bpp // 8 and list(ivals) == sorted(set(ivals)) and default in ivals
            assert default == (166666 if 60 in fps else ivals[0])
            assert low == min(size * 8 * fps[-1], 2**32 - 1) and high == min(size * 8 * fps[0], 2**32 - 1)
            offered |= {(name if kind == 4 else b"MJPG", w, h, f) for f in fps}
    assert [(k, name if k == 4 else None) for k, _, _, name, _ in formats] == [
        (4, b"YUY2"), (6, None), (4, b"NV12"), (4, bytes.fromhex("7deb36e4"))]
    assert all(count == n for _, count, n, _, _ in formats)
    missing = STOCK[ss] - offered
    assert not missing, f"stock modes missing: {sorted(missing)}"
    for w, h in [(1280, 800), (640, 360), (384, 216), (320, 240), (1920, 1200)] + [(2560, 1080)] * ss:
        assert (b"MJPG", w, h, 60) in offered, (w, h)
        assert not (ss or w <= 640) or (b"YUY2", w, h, 60) in offered, (w, h)
    assert not ss or {(b"YUY2", 1280, 720, 144), (b"NV12", 1280, 720, 240)} <= offered
    assert (b"YUY2", 1600, 1200, 10) in offered and (b"MJPG", 1024, 768, 10) in offered
    assert [p for p in parts if p[1] in (5, 0x30)] == [bytes.fromhex(x) for x in (
        ("07 05 83 02 00 04 00", "06 30 0f 00 00 00", "09 05 82 0d c0 00 04 00 00", "06 30 00 00 c0 00",
         "07 05 84 03 40 00 10", "06 30 00 00 40 00") if ss else
        ("07 05 83 02 00 02 00", "09 05 82 0d c0 00 04 00 00", "07 05 84 03 40 00 10"))]
    assert next(p for p in parts if p[1] == 0x21)[6:9] == bytes([0x22, len(hid), 0])
    size, payload = struct.unpack("<2I", probe[18:26])
    assert probe[2:4] == b"\1\1" and size == 1920 * 1080 * 2 and payload == (29696 if ss else 15360)
    assert hid[7:9] == bytes([0x85, 1]) and hid[-5:] == bytes.fromhex("95 08 b1 02 c0")
    assert reg == bytes.fromhex("01 b5 d1 48 64 00 00 00 00")
    assert no_latency[:5] == bytes.fromhex('01 a2 01 00 00') and unsaved[:6] == bytes.fromhex('01 a2 84 ff 01 01')
    assert hpd_on[:5] == bytes.fromhex('01 a2 04 01 01') and hpd_off[:5] == bytes.fromhex('01 a2 04 00 01')
    assert info[:3] == bytes.fromhex("01 a1 04") and info[3] >= 15, info.hex()
    # HDMI receiver clock, EDID header, DDC handed back with hot-plug high
    assert rows[0xd1c0][-1] == bytes.fromhex("10 02 00 20 00 02 00 01")
    assert rows[0xd1c8][-1] == bytes.fromhex("35 55 55 05 00 00 00 00")
    assert rows[0xf900][-1] == bytes.fromhex("00 ff ff ff ff ff ff 00")
    assert rows[0xf060][-1][2:4] == bytes([0, 0x0a]) and rows[0xe000][-1][0] == 1
    assert status == bytes.fromhex("4f 46 01 01 01 00 00 00")  # version 1, active, page 1 next
    # Every OUT data TRB takes whole packets. The page is one short packet or exactly four.
    sizes = {int.from_bytes(bytes.fromhex(x), "little") for x in
             re.findall(r"^0x3828 ((?:[0-9a-f]{2} ){4})(?![0-9a-f]{2} )", out, re.M)}
    assert sizes == ({512} if ss else {64, 256}), sizes
    assert flash[:5] == bytes.fromhex("01 5a 5a 5a 5a")
    trace = bytes(int(x, 16) for x in re.findall(
        rf"^([0-9a-f]+)\n90\nSimulation started, PC=0x{after_store:06x}", out, re.M))
    expected = bytes.fromhex(
        "06 20 00 00 00 05 ff"                       # FE erases the header's sector only
        "06 02 00 00 00 ff ff" + page[2:].hex() +    # page 0, magic withheld
        "05 ff"
        "03 01 80 30 ff ff ff ff"
        # whole-page requests; the 256 queued data bytes don't pass spi_xfer()
        "06 20 00 00 00 05 ff" "06 02 00 00 00 05 ff" "03 00 00 00" "03 00 01 00")
    assert trace == expected, trace.hex()
    print(("SuperSpeed" if ss else "High-Speed") + " simulated boot, EP0, SPI and reset passed")


def modes(name, *groups):
    return {(name, w, h, f) for sizes, rates in groups for w, h in sizes for f in rates}


# Every mode the stock firmware lists, read from its descriptors (docs/MS2130S.md)
SD, HD, FHD = [(720, 576), (720, 480), (640, 480)], [(1280, 720)], [(1920, 1080)]
QHD, UHD, DCI = [(2560, 1440)], [(3840, 2160)], [(4096, 2160)]
R4 = (60, 50, 30, 25)
BGR = bytes.fromhex("7deb36e4")
STOCK = {
    True: modes(b"MJPG", (FHD + HD, (240, 144, 120) + R4), (SD + UHD + DCI, R4), (QHD, (144, 120) + R4))
    | modes(b"YUY2", (FHD + SD, R4), (HD, (120,) + R4), (UHD, (30, 25)), (QHD, (50, 30, 25)))
    | modes(b"NV12", (FHD, (120,) + R4), (HD + SD + QHD, R4), (UHD, (30, 25)))
    | modes(BGR, (FHD + SD, R4), (HD, (120,) + R4), (QHD, (30, 25))),
    False: modes(b"MJPG", (FHD + HD + SD, R4))
    | modes(b"YUY2", (HD, (25,)), ([(720, 576)], (50, 30, 25)), (SD[1:], R4))
    | modes(b"NV12", (HD, (30, 25)), (SD, R4)) | modes(BGR, (SD, (30, 25))),
}


# Low byte of the product ID; at module level, as the worker processes need it too
PID = '33' if sys.argv[2:] == ['ms2131s'] else '32'

if __name__ == "__main__":
    build = Path(sys.argv[1] if len(sys.argv) > 1 else 'build-ms2130s')
    with ProcessPoolExecutor() as pool:  # searching the simulators' output takes most of the time
        for run in [pool.submit(simulate, build, *args) for args in ((False,), (True,), (True, True), (True, False, 'early'), (True, False, 'late'), (True, False, False, True), (False, False, False, True), (True, False, False, False, True))]:
            run.result()
