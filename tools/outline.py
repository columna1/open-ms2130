#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Make the assembly SDCC wrote smaller: share repeated code between all modules, shorten jumps.

Runs on the .asm files of the whole firmware, after all of SDCC's own optimization, and needs
the listing (.lst) of a first assembly of each (Makefile):

1. Sharing. A run of plain instructions and calls that occurs often enough moves into a
   helper that ends in `ret`, and each copy becomes an `lcall` to it, or an `ljmp` if the run
   ends with the function. The copies can be in different modules, so splitting a C file costs
   nothing. Three passes, so helpers can call earlier ones: up to 6 B of stack for a chain of
   helpers. A path can go through several chains, because helpers also call ordinary functions.
   tools/stack_depth.py counts them all.
2. Jumps. SDCC picks `ljmp` or a branch around one by its own estimate of the distance. With the
   real one most of them fit a short jump.

Both steps check their result against SDCC's output before anything is written: the calls are
expanded again and compared, and after the jumps every instruction has to have the same successors.

(An SDCC --peep-file rule can't share code: SDCC's peephole liveness assumes a call reads no
r0-r7 and drops the register moves that feed the shared code.)

Each call costs an lcall + ret, so functions on the main loop's steady-state path while
streaming keep SDCC's inline code (--keep, from OUTLINE_KEEP in the Makefile): the
2560x1440 genlock treats an event seen after a main-loop pass longer than gl_dbg_late
(250 us) as late, and with those functions shortened, 2-4x as many events were late and
the output tore 3 frames in a row about once per 2,000 frames.

LUCC's output (tools/lucc.mk) is one module whose code is in the LUCC area (--area LUCC); its
assembly functions stay in CSEG, untouched.

    tools/outline.py --out build --keep "func func ..." [--area AREA] build/raw/a.asm build/raw/b.asm ...
"""
import argparse
from collections import defaultdict
import heapq
from pathlib import Path
import re

# Only instructions independent of PC and stack, and calls of functions by name (CALL): they return
# into the helper, and no function here looks at its return address. LCALL/RET add two bytes
# of stack each. A helper can only call helpers from earlier passes directly, but a function it calls
# can use helpers again.
# Not the calls of functions with a stack frame (__reentrant, framed()): such a function finds its second
# and later parameters on the stack below its return address, and SDCC only takes them off the stack after
# it has stored the result. With the helper's return address in between it would read the wrong bytes, and
# the comparison at the end can't see that. Those calls stay where they are.
SAFE = set("mov movx inc dec clr setb cpl add addc subb anl orl xrl swap "
           "rl rlc rr rrc mul div xch".split())
CALL = re.compile(r'lcall\t_\w+$')          # a function by name; it returns into the helper
END = re.compile(r'(ret|ljmp\t_\w+)$')      # the end of a function; a run can only end with it
PREFIX = '__outline_'
PASSES = 3
MIN_RUN, MAX_RUN = 4, 64                    # bytes, instructions (bounds the search)
AREA = 'CSEG'                               # the code area to work on (--area)


def function_name(label):
    # LUCC names a static ___lucc_tuN_name and a copy for CODE pointers name__codeN
    return re.sub(r'__code[\d_]+$', '', re.sub(r'^___lucc_tu\d+_', '_', label))


class Module:
    def __init__(self, path):
        self.name = path.stem
        text = path.read_text()
        sizes = instruction_sizes(path.with_suffix('.lst').read_text().splitlines())
        # [text, size in bytes (0 = no instruction)]
        self.lines = [normalize(line, sizes.get(i, 0)) for i, line in enumerate(text.splitlines())]
        # Symbols only this module knows: code that uses them can't be shared with another one
        self.local = (set(re.findall(r'^(\w+)(?:::?|\s*=)', text, re.M))
                      - set(re.findall(r'\.globl\s+(\w+)', text)))

    def owner(self, op):
        return self.name if any(s in self.local for s in re.findall(r'\b_\w+', op)) else ''


def instruction_sizes(listing):
    # Use the assembler's actual byte counts, including relocations.
    sizes = {}
    for row in listing:
        match = re.match(r'^\s+[0-9A-F]{6} (.*?)\s+\[\d+\]\s*(\d+)\s', row)
        if match:
            sizes[int(match[2]) - 1] = len(re.findall('[0-9A-F]{2}', match[1]))
    if not sizes:
        raise ValueError('Unrecognized sdas8051 listing')
    return sizes


def normalize(line, size):
    """One spelling for each instruction. acc as a direct address (orl acc,#n) takes a byte more
    than a, and does the same."""
    if size:
        op = re.sub(r'^(\w+)\s+', r'\1\t', re.sub(r',\s+', ',', op_of(line)))
        short = re.sub(r'^(orl|anl|xrl)\tacc,#', r'\1\ta,#', op)
        size -= short != op
        line = '\t' + short
    return [line, size]


def op_of(line):
    return line.partition(';')[0].strip()


def framed(modules):
    """The functions that use the frame pointer _bp: the only way to parameters on the stack."""
    found = set()
    for module in modules:
        func = None
        for line, size in module.lines:
            label = re.match(r'^(_\w+):', line)
            if label:
                func = label[1]
            elif size and re.search(r'\b_bp\b', op_of(line)):
                found.add(func)
    return found


def blocks(module, keep, no_call=()):
    """Runs of (line number, (instruction, owner), size) that can move into a helper."""
    code, func, block = False, None, []
    for i, (line, size) in enumerate(module.lines):
        label = re.match(r'^(_\w+):', line)
        if label:
            func = function_name(label[1])
        op = op_of(line)
        if not op:
            continue
        if op.startswith('.area'):
            code = op.split()[1] == AREA
        shareable = code and size and func not in keep
        end = shareable and END.match(op)
        if end or (shareable and (op.split()[0] in SAFE or CALL.match(op) and op.split()[1] not in no_call)
                   and not re.search(r'[.$]|\b_?sp\b|@r[01]', op, re.I)):
            block.append((i, (op, module.owner(op)), size))
            if not end:
                continue
        if block:
            yield block
            block = []
    if block:
        yield block


def share(modules, helpers, keep):
    """One pass. Returns the size of the new helpers."""
    total = 0
    copies = defaultdict(list)
    no_call = framed(modules)
    for m, module in enumerate(modules):
        for block in blocks(module, keep, no_call):
            for start in range(len(block)):
                size, key = 0, ()
                for i, op, length in block[start:start + MAX_RUN]:
                    size += length
                    key += (op,)
                    if size >= MIN_RUN:
                        copies[key, size].append((m, block[start][0], i))

    def saved(count, ops, size):            # each copy becomes 3 B; the helper needs a ret
        return count * (size - 3) - size - (not END.match(ops[-1][0]))

    def free(sites):
        """The copies that don't overlap each other or a run that has already moved."""
        selected = []
        for m, start, end in sites:
            if selected and selected[-1][0] == m and start <= selected[-1][2]:
                continue
            if used[m].isdisjoint(range(start, end + 1)):
                selected.append((m, start, end))
        return selected

    used = [set() for _ in modules]
    # The run that saves most first. A run loses copies to the ones before it, so count again when it is
    # its turn, and put it back if it isn't the best any more
    heap = [(-saved(len(sites), *run), n, run, sites) for n, (run, sites) in enumerate(copies.items())
            if saved(len(sites), *run) > 0]
    heapq.heapify(heap)
    while heap:
        _, n, (ops, size), sites = heapq.heappop(heap)
        selected = free(sites)
        gain = saved(len(selected), ops, size)
        if gain <= 0:
            continue
        if heap and gain < -heap[0][0]:
            heapq.heappush(heap, (-gain, n, (ops, size), sites))
            continue
        label = f'{PREFIX}{len(helpers)}'
        # Where the module's own symbols are visible, or in the first module that uses it
        helpers[label] = (next((o for _, o in ops if o), modules[selected[0][0]].name),
                          [op for op, _ in ops])
        total += size + (not END.match(ops[-1][0]) and not CALL.match(ops[-1][0]))
        jump = 'ljmp' if END.match(ops[-1][0]) else 'lcall'
        for m, start, end in selected:
            used[m].update(range(start, end + 1))
            for j in range(start, end + 1):
                if modules[m].lines[j][1]:
                    modules[m].lines[j] = ['', 0]
            modules[m].lines[start] = [f'\t{jump}\t{label}', 3]
    return total


def instructions(lines):
    return [op for op in (op_of(line) for line, _ in lines) if op]


def expand(ops, helpers):
    for op in ops:
        target = op.split()[-1]
        if op.split()[0] in ('lcall', 'ljmp') and target in helpers:
            yield from expand(helpers[target][1], helpers)
        else:
            yield op


# --- Jumps -------------------------------------------------------------------------------

INVERSE = {'jz': 'jnz', 'jnz': 'jz', 'jc': 'jnc', 'jnc': 'jc', 'jb': 'jnb', 'jnb': 'jb'}
JUMP = re.compile(r'(ljmp|sjmp|jz|jnz|jc|jnc|jb|jnb|jbc|cjne|djnz)\t(.*,)?(\d+\$)$')
LABEL = re.compile(r'(\d+\$):$')


class Jumps:
    """One function: its labels (nnnnn$) are only visible between two ordinary labels."""

    def __init__(self, lines):
        self.lines = lines                  # [instruction or label, size, identity, comments before it]
        # A jump table follows `jmp @a+dptr`: a label and `.db` or `ljmp` lines (indexed by 3), up to
        # the next label. It has to stay as it is
        self.tables = {}                    # identity of the jmp -> labels in its table
        self.frozen = set()
        for i, line in enumerate(lines):
            if line[0].startswith('jmp\t'):
                table = []
                for entry in lines[i + 2:]:
                    if LABEL.match(entry[0]):
                        break
                    self.frozen.add(entry[2])
                    table += re.findall(r'\d+\$', entry[0])
                if not LABEL.match(lines[i + 1][0]) or not table:
                    raise ValueError('unknown kind of jump table')
                self.tables[line[2]] = table

    def jump(self, i):
        m = JUMP.match(self.lines[i][0]) if self.lines[i][2] not in self.frozen else None
        return m and (m[1], m[2] or '', m[3])

    def layout(self):
        self.addr, self.at, address = [], {}, 0
        for i, (op, size, *_) in enumerate(self.lines):
            self.addr.append(address)
            address += size
            label = LABEL.match(op)
            if label:
                self.at[label[1]] = i
        self.targets = {label for line in self.lines if not LABEL.match(line[0])
                        for label in re.findall(r'\d+\$', line[0])}

    def next(self, i):
        """The next instruction from line i on, None at the end."""
        while i < len(self.lines) and LABEL.match(self.lines[i][0]):
            i += 1
        return i if i < len(self.lines) else None

    def near(self, i, label, size):
        return -128 <= self.addr[self.at[label]] - self.addr[i] - size <= 127 if label in self.at else False

    def put(self, i, op, size):
        self.lines[i][:2] = [op, size]

    def step(self):
        """One change, then the caller computes the layout again. Code only gets shorter, so
        a jump that is in range stays in range."""
        self.layout()
        for i in range(len(self.lines)):
            jump = self.jump(i)
            if not jump:
                continue
            kind, args, label = jump
            if label not in self.at:
                raise ValueError('no label ' + label)
            to = self.next(self.at[label])
            always = kind in ('ljmp', 'sjmp')
            if always:
                # Nothing gets here, or it goes to the next instruction
                before = i - 1
                while before >= 0 and LABEL.match(self.lines[before][0]) \
                        and LABEL.match(self.lines[before][0])[1] not in self.targets:
                    before -= 1
                if before >= 0 and re.match(r'(ljmp|sjmp|ret)\b', self.lines[before][0]) \
                        or to is not None and self.next(i + 1) == to:
                    del self.lines[i]
                    return True
                if to is not None and self.lines[to][0] == 'ret':
                    self.put(i, 'ret', 1)
                    return True
                if kind == 'ljmp' and self.near(i, label, 2):
                    self.put(i, f'sjmp\t{label}', 2)
                    return True
            elif kind in INVERSE and i + 1 < len(self.lines):
                # A branch around a jump
                over = self.jump(i + 1)
                if over and over[0] in ('ljmp', 'sjmp') and self.next(i + 2) == to is not None \
                        and self.near(i, over[2], self.lines[i][1]):
                    self.put(i, f'{INVERSE[kind]}\t{args}{over[2]}', self.lines[i][1])
                    del self.lines[i + 1]
                    return True
            # A jump to a jump
            on = self.jump(to) if to is not None and to != i else None
            if on and on[0] in ('ljmp', 'sjmp') and on[2] != label and to != self.next(self.at.get(on[2], 0)) \
                    and (kind == 'ljmp' or self.near(i, on[2], self.lines[i][1])):
                self.put(i, f'{kind}\t{args}{on[2]}', self.lines[i][1])
                return True
        return False

    def flow(self):
        """identity of each reachable instruction -> (instruction, successors), without jumps."""
        self.layout()

        def resolve(i):
            seen = set()
            while True:
                i = self.next(i)
                if i is None:
                    return 'end'
                if i in seen:
                    return 'loop'
                seen.add(i)
                jump = self.jump(i)
                if self.lines[i][0] == 'ret':
                    return 'ret'
                if not jump or jump[0] not in ('ljmp', 'sjmp'):
                    return self.lines[i][2]
                i = self.at[jump[2]]

        index = {line[2]: i for i, line in enumerate(self.lines)}
        graph, todo = {'start': resolve(0)}, [resolve(0)]
        while todo:
            node = todo.pop()
            if node in graph or node in ('end', 'loop', 'ret'):
                continue
            i, op = index[node], self.lines[index[node]][0]
            jump = self.jump(i)
            if jump:
                taken, not_taken = resolve(self.at[jump[2]]), resolve(i + 1)
                kind = jump[0]
                if kind in ('jnz', 'jnc', 'jnb'):
                    kind, taken, not_taken = INVERSE[kind], not_taken, taken
                graph[node] = (kind, jump[1], taken, not_taken)
                todo += [taken, not_taken]
            elif node in self.tables:
                graph[node] = (op, *(resolve(self.at[label]) for label in self.tables[node]))
                todo += graph[node][1:]
            elif re.match(r'(ljmp|reti)\b', op):
                graph[node] = (op,)
            else:
                graph[node] = (op, resolve(i + 1))
                todo.append(graph[node][1])
        return graph


def shorten_jumps(module):
    # comment: also symbol definitions, everything that goes through unchanged
    out, function, comment, code = [], [], [], False

    def flush():
        f = Jumps([list(line) for line in function])
        if any(f.jump(i) for i in range(len(f.lines))):
            before = f.flow()
            while f.step():
                pass
            if f.flow() != before:
                raise ValueError('Shorter jumps changed the control flow in ' + module.name)
        for op, size, _, comments in f.lines:
            out.extend([c, 0] for c in comments)
            out.append([op if op.endswith(':') else '\t' + op, size])
        out.extend([c, 0] for c in comment)
        function.clear()
        comment.clear()

    for i, (line, size) in enumerate(module.lines):
        op = op_of(line)
        # .globl: LUCC exports each function just before it
        if op.startswith(('.area', '.globl')) or re.match(r'\w+::?$', op) and not LABEL.match(op):
            flush()
            code = op.split()[1] == AREA if op.startswith('.area') else code
            out.append([line, size])
        elif code:
            data = op.startswith('.db')     # one byte each in a jump table
            if op and (size or data or LABEL.match(op)):
                function.append([op.replace(' ', '') if data else op, 1 if data else size, i, list(comment)])
                comment.clear()
            elif op and not re.match(r'\w+\s*=', op):     # ar7 = 0x07
                raise ValueError(f'{module.name}: {op} inside a function')
            elif line:
                comment.append(line)
        else:
            out.append([line, size])
    flush()
    module.lines = out


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('asm', nargs='+', type=Path)
    parser.add_argument('--out', required=True, type=Path)
    parser.add_argument('--keep', default='', help='functions that keep their inline code')
    parser.add_argument('--area', default='CSEG', help='the code area to make smaller')
    args = parser.parse_args()
    global AREA
    AREA = args.area
    modules = [Module(path) for path in args.asm]
    keep = {'_' + f for f in args.keep.split()}

    def code_size():
        return sum(size for module in modules for _, size in module.lines)

    before = code_size()
    original = [instructions(module.lines) for module in modules]
    helpers = {}
    shared = sum(share(modules, helpers, keep) for _ in range(PASSES))
    for module, ops in zip(modules, original):
        if list(expand(instructions(module.lines), helpers)) != ops:
            raise ValueError('Outlining changed the instruction stream of ' + module.name)

    for module in modules:
        shorten_jumps(module)
        lines = [line for line, _ in module.lines] + [f'\t.area {AREA} (CODE)']
        for label, (home, ops) in helpers.items():
            if home != module.name:
                continue
            # A final helper can return directly to our caller.
            if CALL.match(ops[-1]):
                ops = [*ops[:-1], 'ljmp\t' + ops[-1].split()[1]]
            elif not END.match(ops[-1]):
                ops = [*ops, 'ret']
            lines += [f'\t.globl {label}', f'{label}:', *('\t' + op for op in ops)]
        (args.out / f'{module.name}.asm').write_text('\n'.join(lines) + '\n')
    print(f'outline.py: {before:,} -> {code_size() + shared:,} B of code, {len(helpers)} shared runs')


if __name__ == '__main__':
    main()
