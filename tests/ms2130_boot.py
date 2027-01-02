#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Run the linked MS2130 or MS2131 firmware in uCsim: it must reach the main loop, take a new image out of the ROM loader's
hands before it touches USB, and know a restart from a power-up.
A release build has no trial boot: the same, but it never writes to the flash."""
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path
import random
import re
import sys

from ms2130s_boot import CLEAR_HEADER, MARK, bridge, dumps, put, run_simulator

CPU_CLK = 0xFF13        # 0 = the crystal. A reset at any other clock hangs a real MS2130 until a replug
ROM_SWITCH = 0xF20B     # src/reload.c: behind this instruction the ROM's loader runs
NEW, KNOWN = ([put(0x6104, [0x3c, 0xc3, 0xf6, 0xeb]), put(0x6110, mark)] for mark in ([0xff, 0xff], MARK))


def symbol(build, name):
    return int(re.search(rf"[CD]:\s+([\dA-Fa-f]+)\s+_{name}\b", (build / "open_ms2130.map").read_text())[1], 16)


def static(build, module, name):
    return int(re.search(rf"^ +([0-9A-F]{{6}}) .* _{name}:", (build / f"{module}.rst").read_text(), re.M)[1], 16)


def start(build, poll, image):
    store = re.search(r"^ +([0-9A-F]+) F5 C9 .*mov\s+_SPIDAT,a", (build / "spi_flash.rst").read_text(), re.M)
    return [
        'file "open_ms2130.ihx"', 'fill xram 0 65535 0', 'set mem xram 0xd156 7',
        put(0xd1d6, [7]), put(0xefe3, [0x10]), put(0xe003, [0x0f]), put(0xe09c, [0x55, 0x2b, 3, 0]),
        f'break {poll:#x}',
        'break sfr w 0xd6', 'commands 2 ' + bridge(0xd5, 0xd1, 0x4000),
        'break sfr w 0xde', 'commands 3 ' + bridge(0xdd, 0xd9, 0x3000),
        'break sfr w 0xdc', 'commands 4 ' + bridge(0xdd, 0xd9, 0x3000, True),
        # The flash: 6002 counts bytes, 6200 holds the first ones sent, 6100 the answers (see ms2130s_boot.py)
        *image,
        f'break {int(store[1], 16) + 2:#x}', 'commands 5 expression xram[0x6200+xram[0x6002]]=sfr[0xc9];'
        'expression sfr[0xc9]=xram[0x6100+xram[0x6002]];expression xram[0x6002]=xram[0x6002]+(xram[0x6002]<255);run',
        # The first write to a USB register: how many flash bytes had been sent by then, in 6003
        'break sfr w 0xd4', 'commands 6 expression xram[0x6003]=xram[0x6003]+(xram[0x6003]==0)*xram[0x6002];run',
        # The reset of the 8051, which leaves the XRAM alone: 6000 counts them, 6001 those at the fast clock
        'break xram w 0xffff', 'commands 7 expression xram[0x6000]=xram[0x6000]+1;'
        f'expression xram[0x6001]=xram[0x6001]+(xram[{CPU_CLK:#x}]!=0);reset;run',
        # The same for the MS2130's clock setup, in 6004
        f'break xram w {CPU_CLK:#x}', 'commands 8 expression xram[0x6004]=xram[0x6004]+(xram[0x6004]==0)*xram[0x6002];run',
        'run']


def request(build, cmd, image=()):
    """The host sends this over HID, with this image in the flash"""
    return ['fill xram 0x6100 0x62ff 0', put(0x6002, [0]), *image, put(symbol(build, "hid_cmd"), cmd),
            f'pc {static(build, "hid_cmd", "hid_handle_set_report"):#x}', 'run']


RESTART, RELOAD, ERASE = [0xb6, 0xff, 0xff, 1], [0xa4, 1, ord('L'), ord('D')], [0xfe]
CATCH = put(0x610c, [0x90, 0xff, 0xff, 0x74, 1, 0xf0, 0x80, 0xfe])   # the second read of a reload's check


def signal(build, seed):
    """A stream while the HDMI input locks, sends garbage, disappears and comes back. One 10 Hz check per main loop"""
    rnd = random.Random(seed)
    div = static(build, "hdmirx", "hdmi_poll_div")
    w16 = lambda v: [v & 255, v >> 8 & 255]
    good = [put(0xe003, [0x0f]), put(0xe09c, [0x55, 0x2b, 3, 0]), put(0xe14e, w16(2200)), put(0xe150, w16(1920)),
            put(0xe160, [0x80, 0x1a, 6, 0]), put(0xe168, w16(1080)), put(0xe170, w16(1125)), put(0xe180, [7, 0x11, 0, 0]),
            put(0xf618, w16(1920))]

    def garbage():
        at = [(0xe14e, 2), (0xe150, 2), (0xe160, 4), (0xe168, 2), (0xe170, 2), (0xe180, 2), (0xf618, 2), (0xe09c, 2),
              (0xe330, 4), (0xf620, 1)]
        out = [put(0xe09e, [rnd.choice([3, 3, 3, 1])])]
        for a, n in rnd.sample(at, rnd.randint(2, len(at))):
            out.append(put(a, rnd.choice([[0] * n, [255] * n, [1] + [0] * (n - 1), rnd.choices(range(256), k=n)])))
        return out

    gone = [put(0xe09c, [0] * 4), put(0xe180, [0] * 4)]
    out = [f'pc {symbol(build, "uvc_stream_start"):#x}', 'run']
    for n, regs in enumerate([good] * 5 + [garbage() for _ in range(14)] + [good] * 4 + [gone] * 14 + [good] * 5):
        out += [*regs, put(div, w16(15999)), put(0x470c, w16((n * 900 & 0x3fff) << 3)), 'run',
                'ds 0x80 0x87', 'di 0x20 0x2f']
    return out


def simulate(build, board, case):
    # hdmirx_poll() runs in the main loop only, usb_hid_poll() also in waits
    poll = symbol(build, "usb_hid_poll" if case in ('new', 'known') else "hdmirx_poll")
    why = symbol(build, "restart_dbg_why")
    trial = "_flash_trial_poll " in (build / "open_ms2130.map").read_text()
    state = symbol(build, "trial_dbg_state") if trial else 0x6006     # a release has none: a byte that stays 0
    answer = static(build, "hid_cmd", "hid_resp_buf")
    cmds = start(build, poll, KNOWN if case in ('known', 'restart', 'reload') else NEW) + ['run'] * 6
    fast_clock = put(CPU_CLK, [int(board == "ms2130")])
    tick = [put(static(build, "hdmirx", "hdmi_poll_div"), [0x7f, 0x3e]), 'run']     # the 10 Hz poll is due
    usb_works = [put(static(build, "usb_hid", "usb_config_val"), [1]), *tick * 29, f'dx {state:#x} {state + 7:#x}', *tick]
    if case.startswith('signal'):
        cmds += signal(build, int(case[6:]))
    elif case == 'proven':      # a host has set the card up: 3 s later the flash is worked on
        cmds += usb_works
    elif case == 'early':       # the header is still cleared
        cmds += [fast_clock, *request(build, RESTART)]
    elif case == 'restart':     # a new image has been written, which the program in RAM is not
        cmds += [fast_clock, *request(build, RESTART, NEW)]
    elif case in ('reload', 'refused'):     # "restart --reload", and the ROM loads a new image, here the same program
        cmds += [put(0xff10, [2]), f'break {ROM_SWITCH:#x}', 'commands 9 expression xram[0x6005]=xram[0x6005]+1;'
                 f'expression xram[0x6001]=xram[{CPU_CLK:#x}];reset;run', *request(build, RELOAD, [*KNOWN, CATCH]),
                 f'dx {answer:#x} {answer + 7:#x}', fast_clock, 'fill xram 0x6100 0x62ff 0', put(0x6002, [0, 0, 0]), *NEW,
                 f'pc {static(build, "hid_cmd", "reload_answer_read"):#x}', 'run', 'run']
    elif case == 'flash':       # another image is written in the first seconds of this one: that ends its trial
        cmds += [*request(build, ERASE), *usb_works]
    cmds += ['ds 0x80 0x87', f'dx {state:#x} {state + 7:#x}', f'dx {why:#x} {why + 7:#x}', 'dx 0x6000 0x6007',
             'dx 0x6200 0x6227']
    out = run_simulator(build, cmds, poll)
    rows = dumps(out)
    stack = {int(h, 16) for h in re.findall(r"^0x80 [0-9a-f]{2} ([0-9a-f]{2}) ", out, re.M)}
    assert len(stack) == 1, (case, 'the stack grows', stack)
    resets, fast, _, before_usb, before_clock = rows[0x6000][-1][:5]
    states = [r[0] for r in rows[state]]
    sent = b"".join(rows[a][-1] for a in range(0x6200, 0x6228, 8))
    cleared = CLEAR_HEADER.index(bytes([0x02, 0, 0, 0, 0, 0])) + 6
    restarted = case in ('early', 'restart')
    reloads = case == 'reload' or case == 'refused' and not trial
    count = rows[0x6000][-1][5]
    assert count == reloads, (case, count)
    if case in ('reload', 'refused'):       # 5: not while the header is cleared
        assert rows[answer][0][:3] == bytes([0xa4, 1, 0 if reloads else 5]), rows[answer][0].hex()
    assert (resets, fast, rows[why][-1][0]) == (restarted, 0, restarted), (case, resets, fast, rows[why][-1].hex())
    if not trial and not case.startswith('signal'):
        # (writing another image is a write, of course)
        assert (6 not in sent or case == 'flash') and not any(states), (case, states, sent.hex())
        return f"Release: {case}: the same start, without a trial and without a write to the flash"
    if case in ('new', 'reload'):           # its magic is overwritten, and only then comes USB
        assert sent[:cleared] == CLEAR_HEADER[:cleared] and before_usb >= cleared and states == [1], (before_usb, sent.hex())
        assert before_clock >= cleared or board == "ms2131", before_clock    # the MS2131 stays at the crystal
    elif case in ('known', 'early', 'restart'):     # only read
        assert sent[:18] == CLEAR_HEADER[:18] and 6 not in sent and states == [case == 'early'], (case, states, sent.hex())
    elif case == 'refused':
        assert states == [1], states
    elif case == 'flash':
        assert states == [0, 0], states
    elif case == 'proven':
        assert states[0] == 1 and states[1] > 1, (case, 'waits for USB, then goes on', states)
    else:
        bit = static(build, "hdmirx", "hdmi_locked")    # a bit address: from byte 0x20 on
        locked = [bytes.fromhex(h)[bit >> 3] >> (bit & 7) & 1 for h in re.findall(r"^0x20 ((?:[0-9a-f]{2} ){8})", out, re.M)]
        assert 1 in locked and 0 in locked[locked.index(1):] and locked[-1] == 1, (case, 'lock, loss, lock', locked)
    return {'new': "A new image is not bootable any more before it touches USB",
            'known': "One that has had USB working is left alone, and nothing is written",
            'proven': "With USB set up for 3 s, a new image starts to make itself bootable",
            'early': "A restart before that goes on with the trial",
            'restart': "A later one leaves the image in the flash alone",
            'reload': "A reload goes to the ROM loader, and a new image gets its trial",
            'refused': "It is refused while the header is not back",
            'flash': "Writing another image ends the trial"}.get(
                case, f"{case}: garbage, loss and return of the HDMI signal while streaming: no hang, the stack stays")


if __name__ == "__main__":
    with ThreadPoolExecutor(4) as pool:
        for text in pool.map(lambda case: simulate(Path(sys.argv[1]), sys.argv[2], case),
                             ('new', 'known', 'proven', 'early', 'restart', 'reload', 'refused', 'flash', 'signal1', 'signal2')):
            print(text)
