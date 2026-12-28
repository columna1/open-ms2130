# SPDX-License-Identifier: MIT
"""tools/stack_depth.py: the stack frames of __reentrant functions count."""
import contextlib
import io
from pathlib import Path
import tempfile
import unittest
from unittest.mock import patch

from tools import stack_depth

# The stack instructions and calls SDCC 4.6.0 writes (--model-large --opt-code-size) for
#     void probe(void) { if (SP > sp_deep) sp_deep = SP; }
#     uint32_t three(uint32_t a, uint32_t b, uint32_t c) __reentrant {
#         uint32_t p = a + b, q = b + c, r = c + a;
#         probe(); p += q / (r | 1uL); probe();
#         return p + q + r;
#     }
#     void outer(uint32_t v) __reentrant {
#         uint32_t m = v * 3uL, n = v + 7uL;
#         probe(); out = three(m, n, v) + m + n; probe();
#     }
#     void main(void) { sp_main = SP; sp_deep = SP; outer(x); ... }
# In uCsim that program ends with sp_deep - sp_main = 40: in the second probe() of three(), below
# outer's return address (2), its frame (1 + 8), b and c (8), three's return address (2), its frame
# (1 + 12), four saved registers and probe's return address (2).
REENTRANT = (
    "_probe:; ret;"
    "_three:; push _bp; mov _bp,sp; mov a,sp; add a,#0x0c; mov sp,a;"
    " push acc; push acc; push acc; push acc; pop acc; pop acc; pop acc; pop acc; lcall _probe;"
    " lcall __divulong;"
    " push ar7; push ar6; push ar5; push ar4; lcall _probe; pop ar4; pop ar5; pop ar6; pop ar7;"
    " mov sp,_bp; pop _bp; ret;"
    "_outer:; push _bp; mov _bp,sp; mov a,sp; add a,#0x08; mov sp,a;"
    " push ar7; push ar6; push ar5; push ar4; lcall __mullong; pop ar4; pop ar5; pop ar6; pop ar7;"
    " push ar7; push ar6; push ar5; push ar4; lcall _probe; pop ar4; pop ar5; pop ar6; pop ar7;"
    " push ar4; push ar5; push ar6; push ar7; push acc; push acc; push acc; push acc; lcall _three;"
    " mov a,sp; add a,#0xf8; mov sp,a; lcall _probe;"
    " mov sp,_bp; pop _bp; ret;"
    "_main:; lcall _outer;")


def worst_case(asm, *options):
    """What the tool prints for a module with these lines (label:; instruction; ...)."""
    lines = [op.strip() for op in asm.split(';')]
    with tempfile.TemporaryDirectory() as tmp:
        Path(tmp, 'demo.asm').write_text(''.join(op + '\n' if op.endswith(':') else '\t' + op.replace(' ', '\t', 1) + '\n'
                                                 for op in lines if op))
        out = io.StringIO()
        with patch('sys.argv', ['stack_depth.py', tmp, *options]), contextlib.redirect_stdout(out):
            stack_depth.main()
    return out.getvalue()


class StackDepthTest(unittest.TestCase):
    def test_reentrant_frames(self):
        self.assertIn('worst-case stack: 40 bytes', worst_case(REENTRANT))

    def test_parameters_given_back(self):
        # After a call the pushed parameters are off the stack again: the second call is no deeper
        asm = "_leaf:; ret;_main:; push acc; push acc; lcall _leaf; dec sp; dec sp; push acc; lcall _leaf; dec sp;"
        self.assertIn('worst-case stack: 4 bytes', worst_case(asm))

    def test_unknown_stack_pointer_change(self):
        # Better no result than a wrong one
        with self.assertRaises(SystemExit):
            worst_case("_main:; mov sp,r7; ret;")


if __name__ == '__main__':
    unittest.main()
