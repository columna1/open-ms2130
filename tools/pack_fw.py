#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Pack Intel HEX (.ihx) or raw 8051 binary into MS2130 SPI flash format (3C C3)."""
import argparse
import struct
import sys
from pathlib import Path

HEADER_LEN = 0x30
MAX_CODE_LEN = 0x10000 - HEADER_LEN - 4
MS2130S_CODE_LEN = 0x18000
MS2130S_IMAGE_LEN = HEADER_LEN + MS2130S_CODE_LEN + 4
MS2130S_ERASE_END = 0x19000       # end of the last sector that an update erases (src/flash_update.c)
MS2130S_LINK_MAX = 0xFC00


def parse_ihex(text: str) -> bytes:
    mem = {}
    max_addr = 0
    ext_base = 0
    for line_no, raw in enumerate(text.splitlines(), 1):
        line = raw.strip()
        if not line:
            continue
        if not line.startswith(":"):
            raise ValueError(f"Invalid Intel HEX at line {line_no}")
        b = bytes.fromhex(line[1:])
        # The length byte must agree with the line, or the checksum byte would be taken as code
        if len(b) < 5 or len(b) != b[0] + 5:
            raise ValueError(f"Intel HEX record length error at line {line_no}")
        if (sum(b) & 0xFF) != 0:
            raise ValueError(f"Intel HEX checksum error at line {line_no}")
        length = b[0]
        addr = (b[1] << 8) | b[2]
        rec_type = b[3]
        data = b[4 : 4 + length]
        if rec_type == 0x00:
            base = ext_base + addr
            for i, val in enumerate(data):
                # Two segments at one address: code has grown into a segment with a fixed place
                if base + i in mem:
                    raise ValueError(f"Intel HEX line {line_no}: address 0x{base + i:04X} is written twice (segments overlap)")
                mem[base + i] = val
            if base + length > max_addr:
                max_addr = base + length
        elif rec_type == 0x01:
            break
        elif rec_type == 0x04 and length == 2:
            ext_base = ((data[0] << 8) | data[1]) << 16
        elif rec_type not in (0x03, 0x05):
            # 3 and 5 only name a start address. Anything else (2: a segment base) would move the data
            # after it; SDCC writes none of them
            raise ValueError(f"Intel HEX line {line_no}: record type {rec_type:02X} is not supported")
    else:
        raise ValueError("Intel HEX file has no end record (cut short?)")
    out = bytearray([0xFF] * max_addr)
    for addr, val in mem.items():
        out[addr] = val
    return bytes(out)


def calc_header_csum(hdr: bytes) -> int:
    return sum(hdr[i] for i in range(0x02, HEADER_LEN) if i < 0x0C or i > 0x0F) & 0xFFFF


def calc_code_csum(code: bytes) -> int:
    return sum(code) & 0xFFFF


def make_header(length: int) -> bytes:
    """The same on all boards. The stock MS2130S and MS2131S images have their build date at 0x0C..0x0F
    (14 19 08 0D: 2025-08-13), which the checksum leaves out; it stays FF here, as in stock MS2130 images."""
    hdr = bytearray([0xFF] * HEADER_LEN)
    hdr[0:4] = struct.pack(">HH", 0x3CC3, length)
    hdr[8:12] = bytes.fromhex("80000000")       # ROM bootloader flags
    return bytes(hdr)


def pack_image(code: bytes) -> bytes:
    if len(code) == 0 or len(code) > MAX_CODE_LEN:
        raise ValueError(f"Code size {len(code)} out of range (1..{MAX_CODE_LEN})")
    hdr = make_header(len(code))
    hdr_csum = calc_header_csum(hdr)
    code_csum = calc_code_csum(code)
    trailer = struct.pack(">HH", hdr_csum, code_csum)
    return hdr + code + trailer


def template_header(template: bytes) -> bytes:
    """The header of a stock backup, for a card whose header is another than make_header()'s."""
    if not verify_image(template, ms2130s=True):
        raise ValueError("Invalid MS2130S template")
    if template[2:4] != b"\x80\x00":
        raise ValueError("Unknown MS2130S header layout")
    if any(byte != 0xff for byte in template[MS2130S_IMAGE_LEN:MS2130S_ERASE_END]):
        raise ValueError("Template has data in the final firmware erase sector")
    return template[:HEADER_LEN]


def pack_ms2130s(code: bytes, header: bytes = make_header(0x8000)) -> bytes:
    """Use one flat link and make the upper CODE window identical in both banks."""
    if not 0 < len(code) <= MS2130S_LINK_MAX:
        raise ValueError(f"MS2130S flat link must fit in {MS2130S_LINK_MAX:#x} bytes")
    flat = code.ljust(0x10000, b"\xff")
    payload = flat + flat[0x8000:]
    return header + payload + struct.pack(">HH", calc_header_csum(header), calc_code_csum(payload))


def parse_pin(text: str) -> tuple:
    """ADDR=BYTES, both hex: the code bytes an image must have at a CODE address."""
    addr, _, want = text.partition("=")
    try:
        return int(addr, 16), bytes.fromhex(want)
    except ValueError:
        raise argparse.ArgumentTypeError(f"not ADDR=BYTES in hex: {text}") from None


def verify_layout(data: bytes, pins=(), code_len=None, max_code_len=None) -> bool:
    """The code at fixed addresses (Makefile PACK_CHECK). The image has passed verify_image()."""
    n = (data[2] << 8) | data[3]
    code = data[HEADER_LEN : HEADER_LEN + n]
    ok = True
    if code_len is not None and n != code_len:
        print(f"ERROR: code length is 0x{n:04X}, expected 0x{code_len:04X}", file=sys.stderr)
        ok = False
    if max_code_len is not None and n > max_code_len:
        print(f"ERROR: code length is 0x{n:04X}, at most 0x{max_code_len:04X} fit", file=sys.stderr)
        ok = False
    for addr, want in pins:
        got = code[addr : addr + len(want)]
        if got != want:
            print(f"ERROR: CODE 0x{addr:04X} holds {got.hex(' ').upper() or 'nothing'}, expected {want.hex(' ').upper()}", file=sys.stderr)
            ok = False
    if ok and pins:
        # What is left for the firmware below the first fixed address: the 0xFF bytes in front of it
        first = min(addr for addr, _ in pins)
        free = first - len(code[:first].rstrip(b"\xff"))
        print(f"[OK] fixed code at {', '.join(f'0x{addr:04X}' for addr, _ in pins)}; {free} B free below 0x{first:04X}"
              + (f", {max_code_len - n} B at the end" if max_code_len is not None else ""))
    return ok


def verify_image(data: bytes, *, ms2130s: bool = False) -> bool:
    if len(data) < HEADER_LEN + 4 or data[0] != 0x3C or data[1] != 0xC3:
        print("ERROR: Invalid magic or truncated image", file=sys.stderr)
        return False
    # MS2130S stock images have a fixed banked payload. The 16-bit
    # length in the header alone would locate the trailer 64 KiB early.
    code_len = MS2130S_CODE_LEN if ms2130s else int.from_bytes(data[2:4], "big")
    expected_len = HEADER_LEN + code_len + 4
    if len(data) < expected_len:
        print(f"ERROR: Truncated image ({len(data)} < {expected_len})", file=sys.stderr)
        return False
    hdr_csum = calc_header_csum(data[:HEADER_LEN])
    code_csum = calc_code_csum(data[HEADER_LEN : HEADER_LEN + code_len])
    stored_hdr, stored_code = struct.unpack_from(">HH", data, HEADER_LEN + code_len)
    ok = (hdr_csum == stored_hdr) and (code_csum == stored_code)
    status = "OK" if ok else "MISMATCH"
    print(
        f"[{status}] code_len=0x{code_len:04X} ({code_len} B) "
        f"hdr_csum=0x{hdr_csum:04X} (stored 0x{stored_hdr:04X}) "
        f"code_csum=0x{code_csum:04X} (stored 0x{stored_code:04X})"
    )
    return ok


def main() -> int:
    ap = argparse.ArgumentParser(description="Pack/verify MS2130 SPI flash images")
    mode = ap.add_mutually_exclusive_group()
    mode.add_argument("--verify", action="store_true", help="Verify an existing MS2130 .bin image")
    mode.add_argument("--verify-ms2130s", action="store_true",
                      help="Check the MS2130S firmware region of a stock image or raw dump")
    mode.add_argument("--ms2130s", action="store_true", help="Pack a flat build for the MS2130S or MS2131S")
    mode.add_argument("--ms2130s-template", type=Path, metavar="BACKUP",
                      help="The same with the header of this verified stock backup")
    ap.add_argument("--pin", type=parse_pin, action="append", default=[], metavar="ADDR=BYTES",
                    help="With --verify: the code must have these bytes at this CODE address (hex)")
    ap.add_argument("--code-len", type=lambda v: int(v, 16), metavar="LEN", help="With --verify: the code length (hex)")
    ap.add_argument("--max-code-len", type=lambda v: int(v, 16), metavar="LEN", help="With --verify: the most it may be (hex)")
    ap.add_argument("input", type=Path, help="Input .ihx/.bin file")
    ap.add_argument("output", type=Path, nargs="?", help="Output MS2130 .bin file")
    args = ap.parse_args()

    if args.verify or args.verify_ms2130s:
        data = args.input.read_bytes()
        return 0 if verify_image(data, ms2130s=args.verify_ms2130s) and verify_layout(data, args.pin, args.code_len, args.max_code_len) else 1

    if not args.output:
        ap.error("output path required unless --verify is set")

    raw = args.input.read_bytes()
    if args.input.suffix.lower() in (".ihx", ".hex"):
        code = parse_ihex(raw.decode("ascii"))
    else:
        code = raw

    if args.ms2130s_template:
        if args.ms2130s_template.resolve() == args.output.resolve():
            ap.error("Refusing to overwrite the template")
        img = pack_ms2130s(code, template_header(args.ms2130s_template.read_bytes()))
    elif args.ms2130s:
        img = pack_ms2130s(code)
    else:
        img = pack_image(code)
    args.output.parent.mkdir(parents=True, exist_ok=True)
    args.output.write_bytes(img)
    print(f"Wrote {args.output} ({len(img)} bytes)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
