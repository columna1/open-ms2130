#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Worst-case 8051 stack use of the firmware, from the SDCC .asm files in build/.

The firmware has no function pointers, so the stack holds only return addresses (2 B per lcall)
and the push/pop pairs SDCC emits around calls. For each function this tracks the push level at
every call and takes the deepest path from _main. An interrupt can come at that moment, so the
handlers in the vector table (2 B return address + their own use) are added on top.
A call to usb_hid_poll() from inside itself only costs the guard (in_usb_poll returns at
once); any other recursion is an error.

    tools/stack_depth.py [build] [--path]

Compare the result with "Stack starts at ... bytes available" in build/open_ms2130.mem.
"""
import glob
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
        cur, lvl = None, 0
        vectors = False
        for line in open(path, errors='replace'):
            if line[:1] not in ' \t\n;':
                vectors = line.startswith('__interrupt_vect:')
            m = re.match(r'\s+ljmp\s+(_\w+)', line) if vectors else None
            if m and m.group(1) != '__sdcc_gsinit_startup':
                handlers.add(m.group(1))
            m = re.match(r'^(_\w+):\s*$', line)
            if m and not re.search(r'_sloc\d|_PARM_\d|_\d+_\d+$', m.group(1)):
                cur, lvl = m.group(1), 0
                calls.setdefault(cur, [])
                maxpush.setdefault(cur, 0)
                continue
            if cur is None:
                continue
            s = line.split(';')[0].strip()
            if re.match(r'(lcall|acall)\s+@', s):
                sys.exit('indirect call in ' + cur + ': this analysis would be incomplete')
            m = re.match(r'(lcall|acall|ljmp|ajmp)\s+(_\w+)$', s)
            if m and m.group(2) != cur:
                calls[cur].append((2 if m.group(1) in ('lcall', 'acall') else 0, m.group(2), lvl))
            elif s.startswith('push'):
                lvl += 1
                maxpush[cur] = max(maxpush[cur], lvl)
            elif s.startswith('pop'):
                lvl -= 1
    return calls, maxpush, handlers


def main():
    args = [a for a in sys.argv[1:] if not a.startswith('--')]
    build = args[0] if args else 'build'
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
    if '--path' in sys.argv:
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
