#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""tools/pack_fw.py: the checks behind `make verify` for code at fixed addresses (Makefile PACK_CHECK)."""
import contextlib
import io
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent.parent / "tools"))
import pack_fw  # noqa: E402

SWITCH = bytes.fromhex("F000000000000080FE")   # CODE 0xF20B, src/reload.c
CATCH = bytes.fromhex("90FFFF7401F080FE")      # CODE 0xF6E3, src/reload_catch.c
PINS = [(0xF20B, SWITCH), (0xF6E3, CATCH)]


def ihex(addr: int, data: bytes) -> str:
    rec = bytes([len(data), addr >> 8, addr & 0xFF, 0]) + data
    return ":" + (rec + bytes([-sum(rec) & 0xFF])).hex().upper() + "\n"


def layout_ok(img: bytes, pins, code_len=None, max_code_len=None) -> bool:
    with contextlib.redirect_stdout(io.StringIO()), contextlib.redirect_stderr(io.StringIO()):
        return pack_fw.verify_image(img) and pack_fw.verify_layout(img, pins, code_len, max_code_len)


def main() -> int:
    end = ":00000001FF\n"
    # Segments at fixed addresses: the gap in between is 0xFF, the image ends with the last one
    text = ihex(0x0000, b"\x02\x00\x10") + ihex(0xF20B, SWITCH) + ihex(0xF6E3, CATCH) + end
    code = pack_fw.parse_ihex(text)
    assert len(code) == 0xF6EB and code[3:0xF20B] == b"\xff" * (0xF20B - 3)
    img = pack_fw.pack_image(code)
    # 0xF71F bytes on the MS2130: within the first 64 KB, which is all the flash tool writes (the settings and the
    # saved EDID are above it)
    assert len(img) == 0x30 + 0xF6EB + 4 == 0xF71F < 0x10000
    assert layout_ok(img, PINS, 0xF6EB)
    assert layout_ok(img, [])                           # no PACK_CHECK: nothing is asked
    assert not layout_ok(img, PINS, 0xF6EC)
    # The MS2131 has code behind the catch, and its serial number at 0xFC40: the image ends before that flash page
    assert layout_ok(img, PINS, None, 0xFBCC)
    for size, fits in ((1, True), (0xFBCC - 0xF6EB, True), (0xFBCC - 0xF6EB + 1, False)):
        longer = pack_fw.pack_image(bytes(code) + b"\x12" * size)
        assert layout_ok(longer, PINS, None, 0xFBCC) == fits == (len(longer) <= 0xFC00)
    assert not layout_ok(img, [(0xF6E4, CATCH)])
    assert not layout_ok(img, [(0xF6E3, CATCH + b"\x00")])   # runs past the end of the code

    # One wrong byte in either piece
    for addr in (0xF20B, 0xF213, 0xF6E3, 0xF6EA):
        bad = bytearray(code)
        bad[addr] ^= 0x01
        assert not layout_ok(pack_fw.pack_image(bytes(bad)), PINS, 0xF6EB)

    # Code that has grown into a fixed segment: the linker says nothing, the packer must
    grown = ihex(0xF200, bytes(16)) + ihex(0xF20B, SWITCH) + end
    try:
        pack_fw.parse_ihex(grown)
    except ValueError as e:
        assert "0xF20B" in str(e)
    else:
        raise AssertionError("overlapping segments were accepted")

    # Records the reader must refuse: a length byte that does not fit the line (too long: the checksum
    # byte would become code; too short: data would be dropped), a line with no record in it, a segment
    # base, which it does not apply, and a file that stops before its end record
    for bad_text in (":080000000102F5\n" + end, ":01000000010203F9\n" + end, ":\n" + end, ":0000\n" + end,
                     ":020000021000EC\n" + ihex(0, b"\xAA") + end, ihex(0, b"\xAA")):
        try:
            pack_fw.parse_ihex(bad_text)
        except ValueError:
            pass
        else:
            raise AssertionError(f"a malformed Intel HEX file was accepted: {bad_text!r}")
    # Still read: a start address record (ignored) and a linear base address
    assert pack_fw.parse_ihex(":0400000500000010E7\n" + ihex(0, b"\xAA") + end) == b"\xAA"
    assert pack_fw.parse_ihex(":020000040001F9\n" + ihex(2, b"\xAA") + end) == b"\xff" * 0x10002 + b"\xAA"

    # An image without the second piece (an older release) fails the check, not the checksums
    short = pack_fw.pack_image(code[:0xE8AE])
    assert layout_ok(short, []) and not layout_ok(short, PINS)
    print("pack_fw: all tests passed")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
