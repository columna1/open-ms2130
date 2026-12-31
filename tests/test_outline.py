# SPDX-License-Identifier: MIT
"""tools/outline.py: calls of functions with parameters on the stack stay at their place, and shorter addresses keep DPTR."""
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


def module(code, xseg=(), xiseg=()):
    """A module with these variables (name, size) and this code, one instruction or label per line."""
    m = outline.Module.__new__(outline.Module)
    m.name, m.lines = 'demo', []
    for area, names in (('XSEG', xseg), ('XISEG', xiseg)):
        m.lines.append([f'\t.area {area}    (XDATA)', 0])
        for name, size in names:
            m.lines += [[name + ':', 0], [f'\t.ds {size}', 0]]
    m.lines += [['\t.area CSEG    (CODE)', 0], ['_f:', 0]]
    for op in code.strip().splitlines():
        op = op.strip()
        size = 0 if op.endswith(':') else 3 if op.startswith(('mov dptr', 'lcall', 'ljmp')) else 1
        m.lines.append([op if not size else '\t' + op.replace(' ', '\t', 1), size])
    return m


def code_of(m):
    ops = [outline.op_of(line).replace('\t', ' ') for line, _ in m.lines]
    return [op for op in ops[ops.index('_f:') + 1:] if op]


class AddressTest(unittest.TestCase):
    def shorter(self, code, xseg=(('_a', 1), ('_b', 2), ('_c', 1)), xiseg=()):
        m = module(code, xseg, xiseg)
        outline.step_addresses(m)
        return code_of(m)

    def test_next_variable(self):
        self.assertEqual(self.shorter("""
            mov dptr,#_a
            movx a,@dptr
            mov dptr,#_b
            movx a,@dptr
            mov dptr,#(_b + 0x0001)
            movx a,@dptr
            mov dptr,#_c
            movx a,@dptr
            mov dptr,#_c
            movx @dptr,a
            mov dptr,#_a
            ret"""), ['mov dptr,#_a', 'movx a,@dptr', 'inc dptr', 'movx a,@dptr', 'inc dptr', 'movx a,@dptr',
                      'inc dptr', 'movx a,@dptr', 'movx @dptr,a', 'mov dptr,#_a', 'ret'])

    def test_registers_and_the_other_segment(self):
        self.assertEqual(self.shorter("""
            mov dptr,#0xf084
            mov dptr,#0xf085
            mov dptr,#_c
            mov dptr,#_d
            mov dptr,#_e
            ret""", xiseg=(('_d', 1), ('_e', 1))),
            ['mov dptr,#0xf084', 'inc dptr', 'mov dptr,#_c', 'mov dptr,#_d', 'inc dptr', 'ret'])

    def test_unknown_after(self):
        for op in ('lcall _g', 'mov dpl,a', 'mov dph,r7', 'pop dpl', 'dec dpl', 'xch a,dph', 'mov dptr,#(0x1FC0 + 2)',
                   'mov _DPL,a'):
            code = ['mov dptr,#_a', op, 'mov dptr,#_b', 'ret']
            self.assertEqual(self.shorter('\n'.join(code)), code, op)
        for op in ('mov a,dpl', 'push dpl', 'movc a,@a+dptr', 'mov _x,dph'):
            self.assertEqual(self.shorter(f'mov dptr,#_a\n{op}\nmov dptr,#_b\nret')[2], 'inc dptr', op)

    def test_label(self):
        # From both ways with the same address, and with another one
        code = 'mov dptr,#_a\njz 00101$\n{}\n00101$:\nmov dptr,#_b\nret'
        self.assertIn('inc dptr', self.shorter(code.format('movx a,@dptr')))
        self.assertNotIn('inc dptr', self.shorter(code.format('mov dptr,#_c')))
        # A jump from below, seen only after the label
        loop = 'mov dptr,#_a\n00101$:\nmov dptr,#_b\n{}\ndjnz r7,00101$\nret'
        self.assertNotIn('inc dptr', self.shorter(loop.format('movx a,@dptr')))
        self.assertIn('inc dptr', self.shorter(loop.format('mov dptr,#_a')))
        # Only the jump gets there, not the line above
        self.assertIn('inc dptr', self.shorter(
            'mov dptr,#_a\njz 00101$\nmov dptr,#_c\nret\n00101$:\nmov dptr,#_b\nret'))

    def test_jump_table(self):
        # switch (v) { case 0: a = ..; /* fall through */ case 1: a = ..; } as SDCC writes it. The way through the second
        # entry comes with the address of the table, so the load at its target has to stay
        for table in ('sjmp 00101$\nsjmp 00102$', 'ljmp 00101$\nljmp 00102$', '.db 00101$\n.db 00102$'):
            for second in ('mov dptr,#_a', 'mov dptr,#_b'):
                code = ['mov dptr,#00117$', 'jmp @a+dptr', '00117$:', *table.split('\n'), '00101$:', 'mov dptr,#_a',
                        'movx @dptr,a', '00102$:', second, 'movx a,@dptr', 'ret']
                self.assertEqual(self.shorter('\n'.join(code)), code)
        # Behind the table everything is as usual
        self.assertIn('inc dptr', self.shorter('mov dptr,#00117$\njmp @a+dptr\n00117$:\nsjmp 00101$\nsjmp 00102$\n'
                                               '00101$:\nmov dptr,#_a\nsjmp 00103$\n00102$:\nmov dptr,#_a\n00103$:\n'
                                               'mov dptr,#_b\nret'))

    def test_check(self):
        # The result has to give every instruction the DPTR it had. Here the check gets to see another one
        m = module('mov dptr,#_a\nmov dptr,#_b\nret', (('_a', 1), ('_b', 1)))
        real = outline.track

        def track(function, place):
            stepped = any(op == outline.NEXT for _, op in function)
            return real(function, (lambda name, offset: ('elsewhere', offset)) if stepped else place)
        with patch.object(outline, 'track', track), self.assertRaises(ValueError):
            outline.step_addresses(m)

    def test_reloads(self):
        def left(code):
            m = module(code, (('_a', 1), ('_b', 2)))
            outline.drop_reloads(m)
            return code_of(m)

        def gone(code):                         # its last instruction but one is not needed
            ops = [op.strip() for op in code.split(';')]
            self.assertEqual(left('\n'.join(ops + ['ret'])), ops[:-1] + ['ret'], code)

        def stays(code):
            ops = [op.strip() for op in code.split(';')]
            self.assertEqual(left('\n'.join(ops + ['ret'])), ops + ['ret'], code)

        gone('mov dptr,#_a; movx @dptr,a; movx a,@dptr')
        gone('mov dptr,#_a; movx a,@dptr; movx a,@dptr')
        gone('mov r7,a; mov dptr,#_a; mov a,r7')
        gone('mov a,r7; mov r7,a')
        gone('clr a; mov dptr,#_a; movx @dptr,a; clr a')
        gone('mov a,#0x01; jnz 00101$; mov a,#0x01')
        # The chip's registers, also those with a name, can change or do something when read
        stays('mov dptr,#0xf600; movx @dptr,a; movx a,@dptr')
        stays('mov dptr,#_REG_X; movx @dptr,a; movx a,@dptr')
        stays('lcall _g; movx @dptr,a; movx a,@dptr')
        # Something else is there now
        stays('mov dptr,#_a; movx @dptr,a; mov dptr,#_b; movx a,@dptr')
        stays('mov r7,a; mov ar7,r6; mov a,r7')
        stays('mov ar7,a; mov r7,#0x05; mov ar7,a')
        gone('mov ar7,a; mov r6,#0x05; mov a,r7')
        for op in ('inc r7', 'pop ar7', 'mov r7,#0x01', 'anl ar7,#0x01', 'lcall _g', 'inc a', 'mov @r0,a', '00101$:',
                   'xch a,r7', 'add a,r7', 'movx a,@dptr'):
            stays(f'mov r7,a; {op}; mov a,r7')

    def test_order_of_variables(self):
        use = 'mov dptr,#_c\nmov dptr,#_a\nmov dptr,#(_b + 1)\nmov dptr,#_c\nmov dptr,#_a\nret'
        m = module(use, (('_a', 1), ('_b', 2), ('_c', 1), ('_d', 5)), (('_e', 1), ('_f1', 1)))
        before = sorted(line for line, _ in m.lines)
        outline.sort_variables(m)
        self.assertEqual([names for names, *_ in outline.variables(m, 'XSEG')], [['_b'], ['_c'], ['_a'], ['_d']])
        self.assertEqual([size for _, size, *_ in outline.variables(m, 'XSEG')], [2, 1, 1, 5])
        self.assertEqual([names for names, *_ in outline.variables(m, 'XISEG')], [['_e'], ['_f1']])
        self.assertEqual(sorted(line for line, _ in m.lines), before)
        outline.step_addresses(m)
        self.assertEqual(code_of(m), ['mov dptr,#_c', 'inc dptr', 'mov dptr,#(_b + 1)', 'inc dptr', 'inc dptr', 'ret'])


if __name__ == '__main__':
    unittest.main()
