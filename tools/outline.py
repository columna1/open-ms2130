#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Share repeated straight-line 8051 code in one SDCC assembly module.

Runs on the .asm SDCC wrote, after all of SDCC's own optimization, and needs the listing
of a first assembly (Makefile): a run of plain instructions that occurs often enough moves
into a helper that ends in `ret`, and each copy becomes an `lcall` to it. Three passes, so
helpers can call earlier ones: up to 6 B of stack, counted by tools/stack_depth.py. Before
writing, it expands the calls again and checks the result against SDCC's output.

(An SDCC --peep-file rule can't do this: SDCC's peephole liveness assumes a call reads no
r0-r7 and drops the register moves that feed the shared code.)

Each call costs an lcall + ret, so functions on the main loop's steady-state path while
streaming keep SDCC's inline code (--keep, from OUTLINE_KEEP in the Makefile): the
2560x1440 genlock treats an event seen after a main-loop pass longer than gl_dbg_late
(250 us) as late, and with those functions shortened, 2-4x as many events were late and
the output tore 3 frames in a row about once per 2,000 frames.

LUCC's output (tools/lucc.mk) keeps its code and helpers in the LUCC area (--area LUCC); its
assembly functions stay in CSEG, untouched.

    tools/outline.py build/file.asm [--keep "func func ..."] [--area AREA]
"""
from collections import defaultdict
from pathlib import Path
import re
import sys

# Only instructions independent of PC and stack. LCALL/RET add two bytes
# of stack per pass. A helper can only call helpers from earlier passes.
SAFE = set("mov movx inc dec clr setb cpl add addc subb anl orl xrl swap "
           "rl rlc rr rrc mul div xch".split())


def instruction_sizes(listing):
    # Use the assembler's actual byte counts, including relocations.
    sizes = {}
    for row in listing:
        match = re.match(r"^\s+[0-9A-F]{6} (.*?)\s+\[\d+\]\s*(\d+)\s", row)
        if match:
            sizes[int(match[2]) - 1] = len(re.findall('[0-9A-F]{2}', match[1]))

    if not sizes:
        raise ValueError("Unrecognized sdas8051 listing")
    return sizes


KEEP = set()
AREA = 'CSEG'


def blocks(lines, sizes):
    code = False
    block = []
    func = None
    for i, line in enumerate(lines):
        m = re.match(r'^(_\w+):', line)
        if m:
            # LUCC names a static ___lucc_tuN_name and a copy for CODE pointers name__codeN
            func = re.sub(r'__code[\d_]+$', '', re.sub(r'^___lucc_tu\d+_', '_', m.group(1)))
        op = line.partition(';')[0].strip()
        if not op:
            continue
        if op.startswith('.area'):
            code = op.split()[1] == AREA
        if (code and i in sizes and func not in KEEP and (op.split()[0] in SAFE or op.startswith('lcall\t' + PREFIX))
                and not re.search(r'[.$]|\b_?sp\b|@r[01]', op, re.I)):
            block.append((i, op, sizes[i]))
        elif block:
            yield block
            block = []
    if block:
        yield block


PREFIX = '__outline_'


def share(lines, sizes, helpers):
    # Bound the search cost even for long unrolled sequences.
    copies = defaultdict(list)
    for block in blocks(lines, sizes):
        for start in range(len(block)):
            size = 0
            key = ()
            for i, op, length in block[start:start + 64]:
                size += length
                key += (op,)
                if size >= 5:
                    copies[key, size].append((block[start][0], i))

    def savings(item):
        (_, size), sites = item
        return len(sites) * (size - 3) - size - 1  # LCALL, body, RET

    used = set()
    for (ops, size), sites in sorted(copies.items(), key=savings, reverse=True):
        selected = []
        for start, end in sites:
            if selected and start <= selected[-1][1]:
                continue
            if used.isdisjoint(range(start, end + 1)):
                selected.append((start, end))
        if len(selected) * (size - 3) <= size + 1:
            continue
        label = f'{PREFIX}{len(helpers)}'
        helpers[label] = ops
        for start, end in selected:
            used.update(range(start, end + 1))
            sizes[start] = 3
            lines[start] = f'\tlcall\t{label}\n'
            for j in range(start + 1, end + 1):
                lines[j] = ''


def instructions(lines):
    for line in lines:
        op = line.partition(';')[0].strip()
        if op:
            yield op


def outline(lines, listing):
    sizes = instruction_sizes(listing)
    original = list(instructions(lines))
    helpers = {}
    for _ in range(3):
        share(lines, sizes, helpers)

    # Expand all replacements and check every instruction, label and directive
    # against SDCC's output before emitting the new assembly.
    def expand(ops):
        for op in ops:
            if op.startswith('lcall\t' + PREFIX):
                yield from expand(helpers[op.split()[1]])
            else:
                yield op

    if list(expand(instructions(lines))) != original:
        raise ValueError("Outlining changed the instruction stream")

    lines.append(f'\t.area {AREA} (CODE)\n')
    for label, ops in helpers.items():
        lines.append(f'{label}:\n')
        # A final helper can return directly to our caller.
        if ops[-1].startswith('lcall\t__outline_'):
            ops = (*ops[:-1], 'ljmp\t' + ops[-1].split()[1])
        else:
            ops = (*ops, 'ret')
        lines.extend(f'\t{op}\n' for op in ops)
    return ''.join(lines)


if __name__ == '__main__':
    if '--keep' in sys.argv:
        KEEP.update('_' + f for f in sys.argv[sys.argv.index('--keep') + 1].split())
    if '--area' in sys.argv:
        AREA = sys.argv[sys.argv.index('--area') + 1]
    asm = Path(sys.argv[1])
    PREFIX = f'__outline_{asm.stem}_'      # unique across modules for tools/stack_depth.py
    asm.write_text(outline(asm.read_text().splitlines(True),
                           asm.with_suffix('.lst').read_text().splitlines()))
