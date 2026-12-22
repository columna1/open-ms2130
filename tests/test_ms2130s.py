# SPDX-License-Identifier: MIT
import contextlib
import io
import struct
import sys
import unittest
from unittest.mock import patch

from tools import pack_fw

if sys.platform.startswith("linux"):
    from tools import ms2130s_probe as probe


class FirmwareTest(unittest.TestCase):
    def test_flat_link_in_both_banks(self):
        header = bytes.fromhex("3cc38000") + bytes(8) + b"test" + bytes(32)
        template = header + bytes(0x18000) + struct.pack(">HH", 0x80, 0)
        code = b"\x02\x00\x30".ljust(0x8000, b"\x00") + b"upper"
        with contextlib.redirect_stdout(io.StringIO()):
            image = pack_fw.pack_ms2130s(code, template)
            self.assertTrue(pack_fw.verify_image(image, ms2130s=True))
            self.assertEqual(len(image), 0x18034)
            self.assertEqual(image[:48], header)
            self.assertEqual(image[48:0x10030], code.ljust(65536, b"\xff"))
            self.assertEqual(image[0x8030:0x10030], image[0x10030:-4])
            with self.assertRaises(ValueError):
                pack_fw.pack_ms2130s(code, template + b"\x01")
            with self.assertRaises(ValueError):
                pack_fw.pack_ms2130s(code, template[:-1] + b"\x01")
            with self.assertRaises(ValueError):
                pack_fw.pack_ms2130s(bytes(0xfc01), template)

    def test_banked_image(self):
        header = bytes.fromhex("3cc38000") + bytes(44)
        code = bytes(0x17fff) + b"\x37"
        image = header + code + struct.pack(">HH", 0x80, 0x37)
        with contextlib.redirect_stdout(io.StringIO()), contextlib.redirect_stderr(io.StringIO()):
            self.assertTrue(pack_fw.verify_image(image, ms2130s=True))
            self.assertTrue(pack_fw.verify_image(image + b"\xff" * 256, ms2130s=True))
            self.assertFalse(pack_fw.verify_image(image[:-1], ms2130s=True))
            self.assertFalse(pack_fw.verify_image(image[:-5] + b"\x38" + image[-4:], ms2130s=True))
            self.assertFalse(pack_fw.verify_image(image))
            self.assertTrue(pack_fw.verify_image(pack_fw.pack_image(bytes(0x8000))))


@unittest.skipUnless(sys.platform.startswith("linux"), "Linux hidraw")
class ProbeTest(unittest.TestCase):
    def test_read(self):
        def exchange(fd, op, buf):
            if op == probe.SET_FEATURE:
                self.assertEqual(buf, bytes.fromhex(request))
            else:
                self.assertEqual(op, probe.GET_FEATURE)
                buf[:] = bytes.fromhex("01 b5 e1 60 70 1a 06 00 00")
            return 9

        request = "01 b5 e1 60 00 00 00 00 00"
        with patch.object(probe.fcntl, "ioctl", side_effect=exchange):
            self.assertEqual(probe.read32(3, 0xe160), 399984)
            request = "01 b5 e1 68 00 00 00 00 00"
            with self.assertRaises(OSError):
                probe.read32(3, 0xe168)

    def test_short_report(self):
        with patch.object(probe.fcntl, "ioctl", return_value=8):
            with self.assertRaises(OSError):
                probe.read32(3, 0xe160)
