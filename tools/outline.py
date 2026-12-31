#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Make the assembly SDCC wrote smaller: step from variable to variable, share repeated code between all
modules, shorten jumps.

Runs on the .asm files of the whole firmware, after all of SDCC's own optimization, and needs
the listing (.lst) of a first assembly of each (Makefile):

1. Addresses. SDCC loads DPTR with the full address of each variable or register (3 B), also when it is
   the one after the last. That is an `inc dptr` (1 B). The variables of a module are put in the order that
   gives the most of these.
2. Reloads. A value that A holds already, because it was just written to that register or variable or read from
   there, is not read again.
3. Sharing. A run of plain instructions and calls that occurs often enough moves into a
   helper that ends in `ret`, and each copy becomes an `lcall` to it, or an `ljmp` if the run
   ends with the function. The copies can be in different modules, so splitting a C file costs
   nothing. Three passes, so helpers can call earlier ones: up to 6 B of stack for a chain of
   helpers. A path can go through several chains, because helpers also call ordinary functions.
   tools/stack_depth.py counts them all.
4. Jumps. SDCC picks `ljmp` or a branch around one by its own estimate of the distance. With the
   real one most of them fit a short jump.

Before anything is written, the calls are expanded again and compared, and after the jumps every instruction has to
have the same successors. After the first step DPTR has to have the value SDCC gave it, but track() says so in both
cases: what it doesn't know about the code (a new kind of jump, another way to write DPTR) isn't found there, and
nothing checks the second step. So a change there needs a test in tests/test_outline.py.

(An SDCC --peep-file rule can't share code: SDCC's peephole liveness assumes a call reads no
r0-r7 and drops the register moves that feed the shared code.)

Each call costs an lcall + ret, so functions on the main loop's steady-state path while
streaming keep SDCC's inline code (--keep, from OUTLINE_KEEP in the Makefile): the
2560x1440 genlock treats an event seen after a main-loop pass longer than gl_dbg_late
(250 us) as late, and with those functions shortened, 2-4x as many events were late and
the output tore 3 frames in a row about once per 2,000 frames.

    tools/outline.py --out build/long --keep "func func ..." build/raw/a.asm build/raw/b.asm ...
"""
import argparse
from collections import Counter, defaultdict
from functools import lru_cache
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
FUNCTION = re.compile(r'(_\w+):')
FIXED = re.compile(r'[.$]|\b_?sp\b|@r[01]', re.I)     # depends on the place, or on the stack
PREFIX = '__outline_'
PASSES = 3
MIN_RUN, MAX_RUN = 4, 64                    # bytes, instructions (bounds the search)
CALL_SIZE = 2.7                             # B: 3, and 2 for the third or so that tools/short_calls.py makes shorter
# Segments with ordinary code. The others hold code that has to stay exactly as it is (src/reload.h, src/restart_rom.c)
CODE_AREAS = {'CSEG', 'RLDGAP', 'RLDEND'}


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
        return self.name if '_' in op and any(s in self.local for s in re.findall(r'\b_\w+', op)) else ''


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


@lru_cache(maxsize=None)                    # the same lines come up again and again
def op_of(line):
    return line.partition(';')[0].strip()


def framed(modules):
    """The functions that use the frame pointer _bp: the only way to parameters on the stack."""
    found = set()
    for module in modules:
        func = None
        for line, size in module.lines:
            label = FUNCTION.match(line)
            if label:
                func = label[1]
            elif size and re.search(r'\b_bp\b', op_of(line)):
                found.add(func)
    return found


def blocks(module, keep, no_call=()):
    """Runs of (line number, (instruction, owner), size) that can move into a helper."""
    code, func, block = False, None, []
    for i, (line, size) in enumerate(module.lines):
        label = FUNCTION.match(line)
        if label:
            func = label[1]
        op = op_of(line)
        if not op:
            continue
        if op.startswith('.area'):
            code = op.split()[1] in CODE_AREAS
        shareable = code and size and func not in keep
        end = shareable and END.match(op)
        if end or (shareable and (op.split()[0] in SAFE or CALL.match(op) and op.split()[1] not in no_call)
                   and not FIXED.search(op)):
            block.append((i, (op, module.owner(op)), size))
            if not end:
                continue
        if block:
            yield block
            block = []
    if block:
        yield block


# --- Addresses ---------------------------------------------------------------------------

LOAD = re.compile(r'mov\tdptr,#\(?(?:(_\w+)(?: \+ (0x[0-9a-f]+|\d+))?|(0x[0-9a-f]+|\d+))\)?$', re.I)
NEXT = 'inc\tdptr'
# Everything else that changes DPTR: a write to one half, an address LOAD doesn't know, a function that is called
CLOBBER = re.compile(r'(?!push)\w+\t_?dp[lh]\b|xch\ta,_?dp[lh]\b|mov\tdptr\b|lcall\b', re.I)
BRANCH = re.compile(r'(?:ljmp|sjmp|jz|jnz|jc|jnc|jb|jnb|jbc|cjne|djnz)\t(?:.*,)?(\d+\$)$')
NO_WAY_ON = re.compile(r'(?:ljmp|sjmp|jmp|ret|reti)\b')
UNKNOWN = None


def functions(module):
    """The code of a module, function by function: [(line number, instruction or label nnnnn$)]"""
    code, function = False, []
    for i, (line, size) in enumerate(module.lines):
        op = op_of(line)
        if op.startswith('.area') or re.match(r'\w+::?$', op) and not LABEL.match(op):
            yield function
            function = []
            code = op.split()[1] in CODE_AREAS if op.startswith('.area') else code
        elif code and op and (size or LABEL.match(op) or op.startswith('.db')):
            function.append((i, op))
    yield function


def table_lines(function):
    """The lines of the jump tables: a label and .db, ljmp or sjmp lines after `jmp @a+dptr`, up to the next label. They
    have to stay as they are, because the index is computed from their size"""
    found, labels = set(), 0
    for i, op in function:
        if op.startswith('jmp\t'):
            labels = 2
        elif LABEL.match(op):
            labels = max(labels - 1, 0)
        elif labels:
            found.add(i)
    return found


def track(function, place):
    """line number -> (DPTR before the instruction, DPTR after it), where the code can get to. place(name, offset) says
    where a variable is, as (segment, number). At a label DPTR is known if it is the same on every way there."""
    at_label = {}

    def arrive(label, dptr):
        old = at_label.get(label, dptr)
        at_label[label] = dptr if old == dptr else UNKNOWN

    # The code gets to each target of a jump table with DPTR somewhere in the table
    tables = table_lines(function)
    for i, op in function:
        if i in tables or not (LABEL.match(op) or BRANCH.match(op)):
            at_label.update(dict.fromkeys(re.findall(r'\d+\$', op), UNKNOWN))
    before = None
    while at_label != before:                   # until nothing new comes in from a jump back
        before, found, dptr, reached = dict(at_label), {}, UNKNOWN, True
        for i, op in function:
            label, load, branch = LABEL.match(op), LOAD.match(op), BRANCH.match(op)
            if label:
                if reached:
                    arrive(label[1], dptr)
                reached = label[1] in at_label
                dptr = at_label.get(label[1], UNKNOWN)
                continue
            if not reached:
                continue
            old = dptr
            if load:
                dptr = place(load[1], int(load[2] or '0', 0)) if load[1] else ('', int(load[3], 0))
            elif op == NEXT:
                dptr = dptr and (dptr[0], dptr[1] + 1)
            elif CLOBBER.match(op):
                dptr = UNKNOWN
            found[i] = old, dptr
            if branch:
                arrive(branch[1], dptr)
            reached = not NO_WAY_ON.match(op)
    return found


def places(module):
    """name -> (segment, offset in it) of the module's XDATA variables. Registers have their address in the source."""
    at = {}
    for segment in ('XSEG', 'XISEG'):
        offset = 0
        for names, size, *_ in variables(module, segment):
            at.update(dict.fromkeys(names, (segment, offset)))
            offset += size

    def place(name, offset):
        segment, start = at.get(name, (name, 0))
        return segment, start + offset
    return place


def variables(module, segment):
    """[(names, size, first line, line after it)] of the XDATA variables in XSEG or XISEG"""
    found, names, area = [], [], None
    for i, (line, _) in enumerate(module.lines):
        op = op_of(line)
        if op.startswith('.area'):
            area = op.split()[1]
        elif op and area == segment:
            label, space = re.match(r'(_\w+)::?$', op), re.match(r'\.ds\s+(\d+)$', op)
            if label:
                first = first if names else i
                names.append(label[1])
            elif space and names:
                found.append((names, int(space[1]), first, i + 1))
                names = []
            elif names or not re.match(r'\w+\s*=', op):        # _REG_CLK_USB0 = 0xf005
                raise ValueError(f'{module.name}: {op} between the variables')
    return found


def sort_variables(module):
    """Put variables that are used one after the other next to each other, the most frequent pair first. C doesn't
    promise an order. Only the ones without an initial value (XSEG): the others have to match their values in the flash."""
    entries = variables(module, 'XSEG')
    of = {name: (n, size) for n, (names, size, *_) in enumerate(entries) for name in names}
    pairs = Counter()
    for function in functions(module):
        for old, new in track(function, lambda name, offset: (name, offset)).values():
            if old and new and old[0] in of and new[0] in of and new[1] == 0 and old[1] == of[old[0]][1] - 1:
                pairs[of[old[0]][0], of[new[0]][0]] += 1
    chains = {n: [n] for n in range(len(entries))}      # variable -> the chain it is in
    for (a, b), _ in sorted(pairs.items(), key=lambda pair: (-pair[1], pair[0])):
        left, right = chains[a], chains[b]
        if left is not right and left[-1] == a and right[0] == b:
            left += right
            chains.update(dict.fromkeys(right, left))
    order = [n for i, chain in chains.items() if chain[0] == i for n in chain]
    moved = [[module.lines[i] for i in range(*entries[n][2:])] for n in order]
    for _, _, first, end in entries:                    # line numbers stay as they are
        module.lines[first:end] = [['', 0]] * (end - first)
    if entries:
        first, end = entries[0][2], entries[-1][3]
        between = [line for line in module.lines[first:end] if line[0]]
        lines = between + [line for lines in moved for line in lines]
        module.lines[first:end] = lines + [['', 0]] * (end - first - len(lines))


def step_addresses(module):
    """An address that is the one after the last becomes `inc dptr`, one that is already there goes away."""
    place = places(module)
    for function in functions(module):
        before = track(function, place)
        for i, (old, new) in before.items():
            if old and LOAD.match(op_of(module.lines[i][0])):
                if new == old:
                    module.lines[i] = ['', 0]
                elif new == (old[0], old[1] + 1):
                    module.lines[i] = ['\t' + NEXT, 1]
        after = track([(i, op_of(module.lines[i][0])) for i, _ in function if module.lines[i][0]], place)
        if any(after[i] != before[i] for i in after) or any(module.lines[i][0] for i in before.keys() - after.keys()):
            raise ValueError('Shorter addresses changed DPTR in ' + module.name)


def drop_reloads(module):
    """Remove instructions that load A, r0..r7 or a variable with what is there already. In straight code only."""
    place = places(module)
    for function in functions(module):
        dptr = track(function, place)
        same = set()                            # what has the same value as A: r0..r7, #n, (segment, offset)
        for i, op in function:
            name, _, args = op.partition('\t')
            to, _, value = args.partition(',')
            to = re.sub(r'^ar(?=[0-7]$)', 'r', to)      # the same register
            at = dptr.get(i, (UNKNOWN,))[0]
            variable = at if at and at[0] in ('XSEG', 'XISEG') else None        # not a register of the chip
            source = {'movx\ta,@dptr': variable, 'clr\ta': '#0x00'}.get(
                op, value if re.match(r'mov\ta,(r[0-7]|#\S+)$', op) else None)
            written = re.match(r'(?:mov|inc|dec)\ta?(r[0-7])\b', op)
            if source and source in same or name == 'mov' and value == 'a' and to in same:
                module.lines[i] = ['', 0]
            elif source:
                same = {source}
            elif name == 'mov' and value == 'a' and written:
                same.add(to)
            elif op == 'movx\t@dptr,a':
                same = {s for s in same if isinstance(s, str)} | ({variable} if variable else set())
            elif written:
                same.discard(written[1])
            elif not (LOAD.match(op) or op in (NEXT, 'clr\tc', 'setb\tc', 'cpl\tc')
                      or name in ('jz', 'jnz', 'jc', 'jnc', 'jb', 'jnb')):
                same = set()                    # also a label, a call and everything else


def share(modules, helpers, keep):
    """One pass. Returns the size of the new helpers."""
    total = 0
    no_call = framed(modules)
    code = []                               # (module, line number, instruction, size, instructions left in the block)
    for m, module in enumerate(modules):
        for block in blocks(module, keep, no_call):
            code += [(m, i, op, size, len(block) - n) for n, (i, op, size) in enumerate(block)]

    def saved(count, ops, size):            # each copy becomes a call; the helper needs a ret
        return count * (size - CALL_SIZE) - size - (not END.match(ops[-1][0]))

    def free(sites):
        """The copies that don't overlap each other or a run that has already moved."""
        selected = []
        for m, start, end in sites:
            if selected and selected[-1][0] == m and start <= selected[-1][2]:
                continue
            if used[m].isdisjoint(range(start, end + 1)):
                selected.append((m, start, end))
        return selected

    # All runs that occur more than once, one instruction longer each time: only what follows a repeated run can be one
    runs, found = {(): range(len(code))}, []
    for length in range(1, MAX_RUN + 1):
        longer = defaultdict(list)
        for run, starts in runs.items():
            for n in starts:
                if code[n][4] >= length:
                    longer[run, code[n + length - 1][2]].append(n)
        runs = {}
        for number, starts in enumerate(starts for starts in longer.values() if len(starts) > 1):
            runs[number] = starts
            first = starts[0]
            size = sum(part[3] for part in code[first:first + length])
            ops = tuple(part[2] for part in code[first:first + length])
            if size >= MIN_RUN and saved(len(starts), ops, size) > 0:
                found.append((first, length, ops, size, [(code[n][0], code[n][1], code[n + length - 1][1]) for n in starts]))
    used = [set() for _ in modules]
    # The run that saves most first, of equal ones the one that comes first. A run loses copies to the ones before it, so
    # count again when it is its turn, and put it back if it isn't the best any more
    heap = [(-saved(len(sites), ops, size), first, length, (ops, size), sites) for first, length, ops, size, sites in found]
    heapq.heapify(heap)
    while heap:
        _, first, length, (ops, size), sites = heapq.heappop(heap)
        selected = free(sites)
        gain = saved(len(selected), ops, size)
        if gain <= 0:
            continue
        if heap and gain < -heap[0][0]:
            heapq.heappush(heap, (-gain, first, length, (ops, size), sites))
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
        if op.startswith('.area') or re.match(r'\w+::?$', op) and not LABEL.match(op):
            flush()
            code = op.split()[1] in CODE_AREAS if op.startswith('.area') else code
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
    args = parser.parse_args()
    modules = [Module(path) for path in args.asm]
    keep = {'_' + f for f in args.keep.split()}

    def code_size():
        return sum(size for module in modules for _, size in module.lines)

    before = code_size()
    for module in modules:
        drop_reloads(module)
        sort_variables(module)
        step_addresses(module)
    original = [instructions(module.lines) for module in modules]
    helpers = {}
    shared = sum(share(modules, helpers, keep) for _ in range(PASSES))
    for module, ops in zip(modules, original):
        if list(expand(instructions(module.lines), helpers)) != ops:
            raise ValueError('Outlining changed the instruction stream of ' + module.name)

    for module in modules:
        shorten_jumps(module)
        lines = [line for line, _ in module.lines] + ['\t.area CSEG (CODE)']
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
