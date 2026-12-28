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
            image = pack_fw.pack_ms2130s(code, pack_fw.template_header(template))
            self.assertTrue(pack_fw.verify_image(image, ms2130s=True))
            self.assertEqual(len(image), 0x18034)
            self.assertEqual(image[:48], header)
            self.assertEqual(image[48:0x10030], code.ljust(65536, b"\xff"))
            self.assertEqual(image[0x8030:0x10030], image[0x10030:-4])
            with self.assertRaises(ValueError):
                pack_fw.template_header(template + b"\x01")
            with self.assertRaises(ValueError):
                pack_fw.template_header(template[:-1] + b"\x01")
            with self.assertRaises(ValueError):
                pack_fw.pack_ms2130s(bytes(0xfc01))

    def test_own_header(self):
        # Two stock images: apart from the build date, and the length on the other boards, all headers are the same
        for date in "1419080d", "14190b05":
            stock = bytes.fromhex("3cc38000ffffffff80000000" + date) + b"\xff" * 32
            own = pack_fw.pack_ms2130s(b"\x02\x00\x30")
            self.assertEqual(own[:12] + stock[12:16] + own[16:48], stock)
            self.assertEqual(own[12:16], b"\xff" * 4)
            self.assertEqual(own[48:], pack_fw.pack_ms2130s(b"\x02\x00\x30", stock)[48:])
            with contextlib.redirect_stdout(io.StringIO()):
                self.assertTrue(pack_fw.verify_image(own, ms2130s=True))
        self.assertEqual(pack_fw.pack_image(bytes(0xd1fc))[:48], bytes.fromhex("3cc3d1fcffffffff80000000") + b"\xff" * 36)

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
