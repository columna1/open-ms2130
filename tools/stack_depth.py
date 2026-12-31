#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Worst-case 8051 stack use of the firmware, from the SDCC .asm files in build/.

The firmware has no function pointers, so the stack holds only return addresses (2 B per lcall or acall),
the push/pop pairs SDCC emits around calls, and the frames of __reentrant functions (their
variables, reserved by adding to SP, and the parameters pushed for them). For each function this
tracks the stack level at every call and takes the deepest path from _main. An interrupt can come
at that moment, so the handlers in the vector table (2 B return address + their own use) are added
on top.
A call to usb_hid_poll() from inside itself only costs the guard (in_usb_poll returns at
once); any other recursion is an error.

    tools/stack_depth.py [build] [--path] [--check] [--summary BOARD]

--check compares the result with the stack space in the linker's open_ms2130.mem.
"""
import argparse
import glob
import os
from pathlib import Path
import re
import sys

# SDCC 4.6.0 large-model library routines the firmware links (from lib/src, built with
# --model-large): their own push depth + calls. _divslong/_modslong call the unsigned ones.
LIB = {'__divuint': 0, '__moduint': 0, '__divsint': 3, '__modsint': 3, '__mulint': 0,
       '__divulong': 1, '__modulong': 1, '__divslong': 3, '__modslong': 3, '__mullong': 0,
       '__gptrget': 0, '__gptrput': 0}
UNKNOWN = 8          # anything else outside build/ (none today; reported below)
GUARDED = '_usb_hid_poll'  # returns at once when re-entered (in_usb_poll)
GUARD_RETURN = 4     # a guarded re-entry: call + the guard's own test, generous


def parse(build):
    calls, maxpush, handlers = {}, {}, set()
    for path in glob.glob(build + '/*.asm'):
        cur, lvl, frame, acc = None, 0, None, None
        vectors = False
        for line in Path(path).read_text(errors='replace').splitlines(keepends=True):
            if line[:1] not in ' \t\n;':
                vectors = line.startswith('__interrupt_vect:')
            elif vectors and line.lstrip().startswith('.area'):
                # SDCC 4.2 follows the vectors with an unlabelled jump in GSFINAL.
                vectors = False
            m = re.match(r'\s+ljmp\s+(_\w+)', line) if vectors else None
            if m and m.group(1) != '__sdcc_gsinit_startup':
                handlers.add(m.group(1))
            m = re.match(r'^(_\w+):\s*$', line)
            if m and not re.search(r'_sloc\d|_PARM_\d|_\d+_\d+$', m.group(1)):
                cur, lvl, frame, acc = m.group(1), 0, None, None
                calls.setdefault(cur, [])
                maxpush.setdefault(cur, 0)
                continue
            if cur is None:
                continue
            s = re.sub(r'\s+', ' ', line.split(';')[0].strip()).replace(', ', ',')
            if not s or s.endswith(':') or s.startswith('.'):
                continue
            if re.match(r'(lcall|acall)\s+@', s):
                sys.exit('indirect call in ' + cur + ': this analysis would be incomplete')
            # A __reentrant function moves SP through A: `mov a,sp`, `add a,#n`, `mov sp,a` reserves n bytes
            # for its variables, or with a negative n gives back the parameters pushed for a call.
            # was: A holds SP + was (None: something else), for the instruction after it
            was, acc = acc, None
            m = re.match(r'(lcall|acall|ljmp|ajmp) (_\w+)$', s)
            if m and m.group(2) != cur:
                calls[cur].append((2 if m.group(1) in ('lcall', 'acall') else 0, m.group(2), lvl))
            elif s.startswith('push '):
                lvl += 1
            elif s.startswith('pop '):
                lvl -= 1
            elif s in ('inc sp', 'dec sp'):
                lvl += 1 if s == 'inc sp' else -1
            elif s == 'mov a,sp':
                acc = 0
            elif was is not None and re.match(r'add a,#0x[0-9a-f]{2}$', s, re.I):
                acc = was + (int(s[-2:], 16) ^ 0x80) - 0x80
            elif s == 'mov sp,a' and was is not None:
                lvl += was
            elif s == 'mov _bp,sp' or s == 'mov _bp,a' and was == 0:
                frame, acc = lvl, was       # _bp: the level to which `mov sp,_bp` goes back at the end
            elif s == 'mov sp,_bp' and frame is not None:
                lvl = frame
            elif re.match(r'mov sp,#', s):
                lvl = 0                     # a new stack (restart.c): what was on the old one is gone
            elif re.match(r'\w+ sp\b', s) or re.match(r'(mov|inc|dec|xch) _bp\b', s):
                sys.exit('stack pointer change in ' + cur + ' that this analysis does not know: ' + s)
            maxpush[cur] = max(maxpush[cur], lvl)
    return calls, maxpush, handlers


def memory_summary(board, build, report, stack, available):
    image = Path(build) / 'open_ms2130.bin'
    size = f'{image.stat().st_size:,} bytes packed' if image.exists() else 'not packed'   # MS2130S in CI
    lines = [
        f'### {board} · {size}',
        '',
        '| Memory | Used (B) | Capacity (B) | Free (B) | Usage |',
        '|:--|--:|--:|--:|--:|',
    ]

    def row(name, used, limit):
        lines.append(f'| {name} | {used:,} | {limit:,} | {limit - used:,} | {used / limit:.1%} |')

    for label, name in [('ROM/EPROM/FLASH', 'Code flash'), ('EXTERNAL RAM', 'External RAM (XDATA)')]:
        match = re.search(rf'^ *{label} +0x[0-9a-f]+ +0x[0-9a-f]+ +(\d+) +(\d+)', report, re.M | re.I)
        if not match:
            sys.exit(f'cannot find {label} in the linker report')
        row(name, *map(int, match.groups()))
    row('Stack (worst-case estimate)', stack, available)

    # SDCC marks stack space with S and unallocated bytes with a space.
    cells = [cell for line in report.splitlines() if line.startswith('0x')
             for cell in line.split('|')[1:-1]]
    if len(cells) != 256 or cells.count('S') != available:
        sys.exit('cannot reconcile internal RAM layout with the linker report')
    allocated = len(cells) - available - cells.count(' ')
    row('Internal RAM including stack (estimate)', allocated + stack, len(cells))
    return '\n'.join(lines) + '\n\n'


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('build', nargs='?', default='build')
    parser.add_argument('--path', action='store_true')
    parser.add_argument('--check', action='store_true')
    parser.add_argument('--summary', metavar='BOARD', help='check and report memory usage in Markdown')
    args = parser.parse_args()
    build = args.build
    calls, maxpush, handlers = parse(build)
    memo, unknown = {}, set()

    def depth(fn, active):
        guarded = GUARDED in active
        if fn in active:
            if fn == GUARDED:
                return GUARD_RETURN
            sys.exit('recursion through ' + fn + ': not guarded, this analysis would be wrong')
        if (fn, guarded) in memo:
            return memo[(fn, guarded)]
        if fn not in calls:
            if fn not in LIB:
                unknown.add(fn)
            return LIB.get(fn, UNKNOWN)
        best, nxt = maxpush[fn], None
        for ret, callee, lvl in calls[fn]:
            d = lvl + ret + depth(callee, active | {fn})
            if d > best:
                best, nxt = d, callee
        memo[(fn, guarded)] = best
        return best

    total = depth('_main', frozenset())
    for fn in sorted(handlers):
        use = 2 + depth(fn, frozenset())
        total += use
        print(f'interrupt handler {fn}: {use} bytes')
    print(f'worst-case stack: {total} bytes')
    if unknown:
        print('unknown callees, counted as', UNKNOWN, 'B:', ' '.join(sorted(unknown)))
    if args.check or args.summary:
        if '_main' not in calls or unknown:
            sys.exit('incomplete call graph, cannot verify stack use')
        report = (Path(build) / 'open_ms2130.mem').read_text()
        match = re.search(r'Stack starts at:.*?with\s+(\d+) bytes available', report)
        if not match:
            sys.exit('cannot find available stack space in the linker report')
        available = int(match.group(1))
        print(f'available stack: {available} bytes')
        if args.summary:
            summary = memory_summary(args.summary, build, report, total, available)
            print(summary, end='')
            if 'GITHUB_STEP_SUMMARY' in os.environ:
                with open(os.environ['GITHUB_STEP_SUMMARY'], 'a', encoding='utf-8') as f:
                    f.write(summary)
        if total > available:
            sys.exit(f'stack exceeds available space by {total - available} bytes')
    if args.path:
        fn, active, used = '_main', frozenset(), 0
        while fn in calls and fn not in active:
            d = depth(fn, active)
            print(f'  {used:3d} + {d:3d}  {fn}')
            cands = [(lvl + ret + depth(c, active | {fn}), lvl + ret, c) for ret, c, lvl in calls[fn]]
            if not cands or max(cands)[0] <= maxpush[fn]:
                break
            _, step, nxt = max(cands)
            used += step
            active, fn = active | {fn}, nxt
        print(f'  {used:3d}        {fn}')


if __name__ == '__main__':
    main()
