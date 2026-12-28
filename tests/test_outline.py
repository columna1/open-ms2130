# SPDX-License-Identifier: MIT
"""tools/outline.py: calls of functions with parameters on the stack stay at their place."""
import contextlib
import io
from pathlib import Path
import re
import tempfile
import unittest
from unittest.mock import patch

from tools import outline

# What SDCC 4.6.0 writes (--model-large --opt-code-size) for
#     uint8_t two(uint8_t a, uint8_t b) __reentrant { return (uint8_t)(a + (b << 4)); }
#     void site4(void) { out3 = two(3, 4); }
#     void site5(void) { out3 = two(3, 4); out4 = out3; }
#     void site6(void) { out3 = two(3, 4); out4 = out3 + 1; }
# with the size of each instruction in front. b is pushed, and taken off again (dec sp) only after the result is stored.
TWO = """
1 push _bp
3 mov _bp,sp
2 mov r7, dpl
2 mov a,_bp
2 add a,#0xfd
1 mov r0,a
1 mov a,@r0
1 swap a
2 anl a,#0xf0
1 add a, r7
2 mov dpl,a
2 pop _bp
1 ret
"""
CALL = """
2 mov a,#0x04
2 push acc
3 mov dpl, #0x03
3 lcall _two
2 mov r7, dpl
2 dec sp
3 mov dptr,#_out3
1 mov a,r7
1 movx @dptr,a
"""
COPY = """
1 movx a,@dptr
3 mov dptr,#_out4
"""
FUNCTIONS = {'_two': TWO, '_site4': CALL + '1 ret', '_site5': CALL + COPY + '1 movx @dptr,a\n1 ret',
             '_site6': CALL + COPY + '1 inc a\n1 movx @dptr,a\n1 ret'}


def outlined(functions):
    """The module after outline.py, as {label: [instructions]}; the helpers are among them."""
    asm, lst = ['\t.area CSEG    (CODE)'], ['']
    for name, body in functions.items():
        asm.append(name + ':')
        lst.append('')
        for row in body.split('\n'):
            if row:
                size, _, op = row.partition(' ')
                asm.append('\t' + op.replace(' ', '\t', 1))
                lst.append(f"      000000 {' '.join(['00'] * int(size))} [12] {len(asm):4d} {asm[-1]}")
    with tempfile.TemporaryDirectory() as tmp:
        raw = Path(tmp, 'raw')
        raw.mkdir()
        (raw / 'demo.asm').write_text('\n'.join(asm) + '\n')
        (raw / 'demo.lst').write_text('\n'.join(lst) + '\n')
        with patch('sys.argv', ['outline.py', '--out', tmp, str(raw / 'demo.asm')]), \
                contextlib.redirect_stdout(io.StringIO()):
            outline.main()
        text = Path(tmp, 'demo.asm').read_text()
    out, label = {}, None
    for line in text.splitlines():
        if re.match(r'\w+:$', line):
            label = line[:-1]
            out[label] = []
        elif line.startswith('\t') and not line.startswith('\t.'):
            out[label].append(line.strip())
    return out


class OutlineTest(unittest.TestCase):
    def test_stack_parameter_call_stays_inline(self):
        out = outlined(FUNCTIONS)
        helpers = {label: ops for label, ops in out.items() if label.startswith(outline.PREFIX)}
        # The run after the call is still shared: the test is about the call alone
        self.assertTrue(helpers)
        for label, ops in helpers.items():
            self.assertNotIn('lcall\t_two', ops, label)
            self.assertNotIn('ljmp\t_two', ops, label)
        # In each caller: push, the call, and the parameter taken off again, with no call of a helper in between
        for site in ('_site4', '_site5', '_site6'):
            ops = out[site]
            between = ops[ops.index('push\tacc') + 1:ops.index('dec\tsp')]
            self.assertIn('lcall\t_two', between, site)
            self.assertFalse([op for op in between if outline.PREFIX in op], site)

    def test_plain_call_is_shared(self):
        # The same code with a callee that has no stack frame: the call may move into a helper
        plain = dict(FUNCTIONS, _two='2 mov a,dpl\n1 swap a\n2 mov dpl,a\n1 ret')
        out = outlined(plain)
        self.assertTrue([label for label, ops in out.items()
                         if label.startswith(outline.PREFIX) and 'lcall\t_two' in ops])


if __name__ == '__main__':
    unittest.main()
