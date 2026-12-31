#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Shorter calls and jumps: put the shared runs of tools/outline.py near their callers, then use acall and ajmp.

lcall and ljmp take 3 B and reach everything. acall and ajmp take 2 B and only reach the 2 KB page of code memory that
the next instruction is in. SDCC never uses them, because the addresses are only known after the link. So this runs after
a first link with the long ones, on the same .asm files, their listings and the linker's map:

1. A run that tools/outline.py shares can be anywhere. Each one moves in front of a function in the middle of the page
   that most of its calls come from. Moving them moves everything else, so this is tried some times, and the best counts.
2. Every call and jump whose target is in the same page becomes the short one. That makes the code shorter and moves
   everything again, so the ones that no longer reach their target get the long one back, until all of them fit.

Nothing else changes: compare() makes sure that every function still has the same instructions. The linker checks the
pages, except for a call in the last 2 B of one (see near()). So after the final link this runs once more, to compare
where every short call and jump really goes with the address of its target. A mistake here stops the build.

    tools/short_calls.py --map build/long/open_ms2130.map --out build build/long/a.asm build/long/b.asm ...
    tools/short_calls.py --check build/a.rst build/b.rst ...

The .asm files have to be in the order of the link.
"""
import argparse
from collections import Counter, defaultdict
from pathlib import Path
import re

from outline import CODE_AREAS, NO_WAY_ON, PREFIX, Module, functions, op_of, table_lines

PAGE = 11                                   # bits of an address within a page
ROUNDS = 30
SHORT = {'lcall': 'acall', 'ljmp': 'ajmp'}
LONG = re.compile(r'(lcall|ljmp)\t(_\w+|\d+\$)$')


class Unit:
    """A function, or a run that is shared"""

    def __init__(self, name, module, area, lines, private):
        self.name, self.module, self.area = name, module, area
        self.lines = lines                  # [line number, instruction, size]
        # What ends in a call or a jump that can be short: (line number, offset behind it, target, how many are before it).
        # Labels of the function, nnnnn$: (offset, how many are before it)
        self.jumps, self.labels, self.size = [], {}, 0
        frozen = table_lines([(i, op) for i, op, _ in lines])
        for i, op, size in lines:
            self.size += size
            jump = LONG.match(op)
            if op.endswith('$:'):
                self.labels[op[:-1]] = self.size, len(self.jumps)
            elif jump and i not in frozen:
                self.jumps.append((i, self.size, jump[2], len(self.jumps)))
        # Not one that uses a name which is private to any module: in another one it would be another variable, or none
        self.movable = name.startswith(PREFIX) and private.isdisjoint(
            name for _, op, _ in lines for name in re.findall(r'\b_\w+', op))
        self.falls_through = not NO_WAY_ON.match(lines[-1][1]) if lines else True


def units_of(module, private):
    names = {i: match[1] for i, (line, _) in enumerate(module.lines) if (match := re.match(r'(_\w+)::?$', op_of(line)))}
    areas = {i: op_of(line).split()[1] for i, (line, _) in enumerate(module.lines) if op_of(line).startswith('.area')}
    for function in functions(module):
        if not function:
            continue
        first = function[0][0]
        name = names[max(i for i in names if i < first)]
        area = areas[max(i for i in areas if i < first)]
        # .db: an entry of a jump table, 1 B each
        yield Unit(name, module, area, [(i, op, 1 if op.startswith('.db') else module.lines[i][1]) for i, op in function],
                   private)


class Layout:
    """All units, which are also the keys here: two modules can each have a static function of the same name"""

    def __init__(self, modules, base):
        private = set().union(*(module.local for module in modules))
        self.units, self.base = [unit for module in modules for unit in units_of(module, private)], base
        self.fixed = [u for u in self.units if not u.movable]
        self.known = {(u.module.name if u.name in u.module.local else '', u.name): u for u in self.units}
        if len(self.known) < len(self.units):
            raise ValueError('Two functions with the same name in one module, or two global ones')
        self.short = {u: set() for u in self.units}     # line numbers of the calls and jumps that are short
        # Where a shared run may go: in front of one of these, by number. Not between two that belong together
        self.slots = [n for n, u in enumerate(self.fixed)
                      if u.area == 'CSEG' and n and not self.fixed[n - 1].falls_through]
        self.slot = {u: self.slots[-1] for u in self.units if u.movable}

    def find(self, u, target):
        """The unit that u calls with this name, or None: a library function, which is behind everything else"""
        return self.known.get((u.module.name, target)) or self.known.get(('', target))

    def order(self):
        waiting = defaultdict(list)
        for u in self.units:
            if u.movable:
                waiting[self.slot[u]].append(u)
        for n, u in enumerate(self.fixed):
            yield from waiting[n]
            yield u

    def place(self):
        """The address of each unit, and how many of its jumps are short up to the n-th"""
        self.at, self.before, end = {}, {}, dict(self.base)
        for u in self.order():
            count = [0]
            for i, *_ in u.jumps:
                count.append(count[-1] + (i in self.short[u]))
            self.at[u], self.before[u] = end[u.area], count
            end[u.area] += u.size - count[-1]

    def near(self, u):
        """The calls and jumps of u that reach their target when they are short"""
        found = set()
        for i, offset, target, n in u.jumps:
            here = self.at[u] + offset - self.before[u][n] - (i in self.short[u])
            if target in u.labels:
                offset, n = u.labels[target]
                there = self.at[u] + offset - self.before[u][n]
            elif self.find(u, target):
                there = self.at[self.find(u, target)]
            else:
                continue
            # The chip takes the page of the next instruction, the linker that of the call itself. Where they differ,
            # the linker would let a wrong one through, so both have to be right
            if here >> PAGE == there >> PAGE == here - 2 >> PAGE:
                found.add(i)
        return found

    def gather(self):
        """Move each shared run into the page that most of its calls come from"""
        pages, calls = defaultdict(list), defaultdict(Counter)
        for n in self.slots:
            pages[self.at[self.fixed[n]] >> PAGE].append(n)
        for u in self.units:
            for _, offset, target, n in u.jumps:
                called = self.find(u, target)
                if called in self.slot:
                    calls[called][(self.at[u] + offset - self.before[u][n]) >> PAGE] += 1
        for u in self.slot:
            for page, _ in sorted(calls[u].items(), key=lambda item: (-item[1], item[0])):
                if page in pages:
                    self.slot[u] = pages[page][len(pages[page]) // 2]
                    break

    def solve(self):
        best = -1
        for _ in range(ROUNDS):
            self.place()
            self.short = {u: self.near(u) for u in self.units}
            count = sum(map(len, self.short.values()))
            if count > best:
                best, keep = count, (dict(self.slot), self.short)
            self.gather()
        self.slot, self.short = keep
        while True:                         # only ever takes some away, so it ends
            self.place()
            fits = {u: self.short[u] & self.near(u) for u in self.units}
            if fits == self.short:
                return sum(map(len, fits.values()))
            self.short = fits


def instructions(lines):
    """What the lines do, with the short calls and jumps written as the long ones"""
    long = {short: name for name, short in SHORT.items()}
    out = []
    for line in lines:
        name, tab, args = op_of(line).partition('\t')
        if name and not name.startswith('.globl'):
            out.append(long.get(name, name) + tab + args)
    return out


def write(layout, modules):
    """[(module, its new lines)]"""
    moved = defaultdict(list)               # line number a unit goes in front of -> its text
    gone = defaultdict(set)
    for u in layout.units:
        text = u.module.lines
        for i in layout.short[u]:
            name, _, target = op_of(text[i][0]).partition('\t')
            text[i][0] = f'\t{SHORT[name]}\t{target}'
    for u in layout.units:
        if not u.movable:
            continue
        # .globl name, name:, the instructions (as tools/outline.py wrote it)
        lines = range(u.lines[0][0] - 2, u.lines[-1][0] + 1)
        front = layout.fixed[layout.slot[u]]
        moved[front.module.name, front.name] += [u.module.lines[i][0] for i in lines]
        gone[u.module.name].update(lines)
    for module in modules:
        out = []
        for i, (line, _) in enumerate(module.lines):
            label = re.match(r'(_\w+)::?$', line)
            if label:
                out += moved.pop((module.name, label[1]), [])
            if i not in gone[module.name]:
                out.append(line)
        yield module, out
    if moved:
        raise ValueError('Shared runs without a place: ' + ' '.join(name for _, name in moved))


def compare(before, after):
    """The same functions with the same instructions, wherever they are"""
    def functions_in(texts):
        found = {}
        for n, lines in enumerate(texts):
            name = None
            for op in instructions(lines):
                label = re.match(r'(_\w+)::?$', op)
                if label:
                    name = label[1] if label[1].startswith(PREFIX) else (n, label[1])
                    if name in found:
                        raise ValueError(f'Twice: {name}')
                    found[name] = []
                elif op.startswith('.area'):
                    name = None
                elif name:
                    found[name].append(op)
        return found
    if functions_in(before) != functions_in(after):
        raise ValueError('Shorter calls changed the code')


def check_link(listings):
    """The linked code, from the .rst files: does every short call and jump go where it should? Returns how many there are"""
    label = re.compile(r'\s+([0-9A-F]{6})\s+\d+ (_\w+|\d+\$)::?(?:\s|$)')
    short = re.compile(r'\s+([0-9A-F]{6}) ([0-9A-F]{2}) ([0-9A-F]{2})\s+\[ *\d+\]\s*\d+\s+(acall|ajmp)\s+(_\w+|\d+\$)')
    names, own, found = {}, [], []          # global names; those of each module; (module, function, address, target, label)
    for path in listings:
        text, function = path.read_text(errors='replace'), ''
        public = set(re.findall(r'\.globl\s+(_\w+)', text))
        own.append({})
        for line in text.splitlines():
            if match := label.match(line):
                address, name = int(match[1], 16), match[2]
                if name[0] == '_':
                    function = name
                    (names if name in public else own[-1])[name] = address
                else:
                    own[-1][function, name] = address
            elif match := short.match(line):
                address, first, second = (int(part, 16) for part in match.groups()[:3])
                goes_to = (address + 2 & -1 << PAGE) | first >> 5 << 8 | second     # from the page of the next instruction
                found.append((own[-1], function, address, goes_to, match[5]))
    for module, function, address, goes_to, target in found:
        wanted = module.get((function, target) if target[0] != '_' else target, names.get(target))
        if goes_to != wanted:
            raise ValueError(f'The short call or jump at 0x{address:04X} in {function} goes to 0x{goes_to:04X}, '
                             f'but {target} is at {wanted if wanted is None else f"0x{wanted:04X}"}')
    return len(found)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('files', nargs='+', type=Path, help='.asm files, or .rst files for --check')
    parser.add_argument('--map', type=Path, help='of the link with the long calls')
    parser.add_argument('--out', type=Path)
    parser.add_argument('--check', action='store_true', help='only check the final link')
    args = parser.parse_args()
    if args.check:
        print(f'short_calls.py: {check_link(args.files):,} short calls and jumps go to their targets')
        return
    if not args.map or not args.out:
        parser.error('--map and --out, or --check')
    modules = [Module(path) for path in args.files]
    before = [[line for line, _ in module.lines] for module in modules]
    areas = re.findall(r'^(\w+) +([0-9A-F]{8}) +[0-9A-F]{8} =', args.map.read_text(), re.M)
    base = {name: int(address, 16) for name, address in areas if name in CODE_AREAS}
    layout = Layout(modules, base)
    count = layout.solve()
    texts = list(write(layout, modules))
    compare(before, [lines for _, lines in texts])
    for module, lines in texts:
        (args.out / f'{module.name}.asm').write_text('\n'.join(lines) + '\n')
    print(f'short_calls.py: {count:,} calls and jumps are short')


if __name__ == '__main__':
    main()
