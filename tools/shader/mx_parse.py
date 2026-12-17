"""Reads a compiled Maxwell (Tegra X1) shader: header facts, instructions as envydis prints them, basic blocks.

The game's .code files are: 0x30 bytes the console's API adds, then for graphics stages the 0x50-byte shader
program header and the instructions (64-bit words, every fourth one from the first a scheduling word). The
.control file says where the instructions end and the shader's constants (its constant buffer 1) begin.
"""
import os
import re
import struct
import subprocess

HERE = os.path.dirname(os.path.abspath(__file__))
ENVYDIS = os.path.join(HERE, '..', '..', 'third_party', 'envytools', 'envytools-master', 'build-dis', 'envydis')


class Unsupported(Exception):
    """The shader uses something the translator does not translate exactly."""


class Operand:
    """kind: r register, p predicate, i immediate, c constant buffer, a attribute, m memory (ldg/stg, shared)."""

    def __init__(self, kind, **fields):
        self.kind = kind
        self.mods = set()
        self.__dict__.update(fields)

    def __repr__(self):
        return '%s%r' % (self.kind, {k: v for k, v in self.__dict__.items() if k != 'kind'})


class Insn:
    def __init__(self, addr, text):
        self.addr = addr
        self.text = text
        self.pred = None  # (predicate number, negated) guarding the instruction
        self.name = ''
        self.flags = []
        self.ops = []

    def has(self, flag):
        return flag in self.flags


MODIFIERS = {'neg', 'abs', 'not', 'inv', 'h0', 'h1', 'b0', 'b1', 'b2', 'b3'}
_mem = re.compile(r'^(c(\d+)|a|ncg|g|s|l)\[(?:(\$r(\d+))?(?:\+?(-?0x[0-9a-f]+))?)\]$')


def _operand(token):
    if token.startswith('$r'):
        return Operand('r', n=int(token[2:]))
    if token.startswith('$p'):
        return Operand('p', n=int(token[2:]))
    if re.match(r'^-?0x[0-9a-f]+$', token):
        return Operand('i', value=int(token, 16) & 0xffffffff)
    m = _mem.match(token)
    if m:
        reg = int(m.group(4)) if m.group(4) is not None else None
        off = int(m.group(5), 16) if m.group(5) else 0
        if m.group(2) is not None:
            return Operand('c', buf=int(m.group(2)), off=off, reg=reg)
        if m.group(1) == 'a':
            return Operand('a', off=off, reg=reg)
        return Operand('m', space=m.group(1), off=off, reg=reg)
    return None


def parse_line(addr, text):
    insn = Insn(addr, text)
    tokens = text.split()
    while tokens and tokens[0] in ('B', 'C'):  # envydis marks branch and call targets
        tokens.pop(0)
    negated = False
    if tokens and tokens[0] == 'not' and len(tokens) > 1 and tokens[1].startswith('$p'):
        negated = True
        tokens.pop(0)
    if tokens and tokens[0].startswith('$p'):
        insn.pred = (int(tokens.pop(0)[2:]), negated)
    if not tokens:
        raise Unsupported('empty instruction: ' + text)
    insn.name = tokens.pop(0)
    mods = set()
    for token in tokens:
        if token in MODIFIERS:
            mods.add(token)
            continue
        op = _operand(token)
        if op is None:
            if mods:  # a modifier word that was a flag after all (e.g. "not" cannot be; be strict)
                raise Unsupported('modifier before a flag: ' + text)
            insn.flags.append(token)
        else:
            op.mods = mods
            mods = set()
            insn.ops.append(op)
    return insn


class Shader:
    def __init__(self, code_path):
        self.path = code_path
        self.id = os.path.basename(code_path)[:-5]
        self.code = open(code_path, 'rb').read()
        control = open(code_path[:-5] + '.control', 'rb').read()
        if struct.unpack_from('<I', control, 0)[0] != 0x98761234:
            raise Unsupported('control section magic')
        self.const_bytes, self.code_size, self.whole_size = struct.unpack_from('<3I', control, 0x6fc)
        self.consts = self.code[self.code_size:self.code_size + self.const_bytes]
        self.control = control
        sph = struct.unpack_from('<20I', self.code, 0x30)
        kind = sph[0] >> 10 & 15
        if (sph[0] & 31) in (1, 2) and kind in (1, 2, 3, 4, 5) and struct.unpack_from('<I', control, 0x708)[0] == 0x30:
            self.stage = {1: 'vertex', 2: 'tess_control', 3: 'tess_eval', 4: 'geometry', 5: 'fragment'}[kind]
            self.start = 0x80
            self.kills = bool(sph[0] >> 15 & 1)
            raw = self.code[0x30:0x80]
            self.imap = raw[0x18:0x38]  # fragment: per generic attribute, 2 bits per component
            self.omap_target = sph[18]
            self.omap_depth = bool(sph[19] & 2)
            self.omap_sample_mask = bool(sph[19] & 1)
        else:
            # A compute shader has neither header: the code starts the file.
            self.stage = 'compute'
            self.start = 0
            self.kills = False
            self.local = struct.unpack_from('<3I', control, 0x748)  # threads of a work group, by axis
            self.shared_bytes = struct.unpack_from('<I', control, 0x754)[0]
        self.insns = self._disassemble()

    def _disassemble(self):
        tmp = '/tmp/mx2glsl-%d.bin' % os.getpid()
        with open(tmp, 'wb') as f:
            f.write(self.code[self.start:self.code_size])
        try:
            out = subprocess.run([ENVYDIS, '-i', '-m', 'gm107', '-V', 'sm60', '-n', tmp], capture_output=True, text=True).stdout
            out = re.sub(r'\x1b\[[0-9;]*m', '', out)
        finally:
            os.unlink(tmp)
        insns = []
        for line in out.splitlines():
            m = re.match(r'^([0-9a-f]{8}): ([0-9a-f]{8}) ([0-9a-f]{8})\s+(.*)$', line)
            if not m:
                continue
            text = re.sub(r'^([BC]\s+)+', '', m.group(4).strip())
            if text.startswith('sched'):
                continue
            word = int(m.group(3), 16) << 32 | int(m.group(2), 16)
            name = text.split()
            name = [t for t in name if t != 'not' and not t.startswith('$p')]
            if name and name[0] in HALF_OPS:
                # Half-precision pairs: envydis prints their operand forms in an order parse_line cannot take
                # apart, so the instruction keeps its encoding and mx_half decodes the fields itself.
                insn = Insn(int(m.group(1), 16), text)
                insn.name = name[0]
                insn.word = word
                guard = word >> 16 & 15  # bits 16..19: the guard predicate, 8 set when negated; 7 is always
                if guard & 7 != 7:
                    insn.pred = (guard & 7, bool(guard & 8))
                elif guard & 8:
                    raise Unsupported('never-executed instruction: ' + text)
                insns.append(insn)
                continue
            insn = parse_line(int(m.group(1), 16), text)
            insn.word = word
            insns.append(insn)
        # What follows the last exit is padding: an endless branch and nops.
        last = max((i for i, x in enumerate(insns) if x.name in ('exit', 'ret')), default=None)
        if last is None:
            raise Unsupported('no exit')
        return insns[:last + 1]


HALF_OPS = {'hadd2', 'hmul2', 'hfma2', 'hsetp2', 'hset2', 'hadd2_32i', 'hmul2_32i', 'hfma2_32i'}

TERMINATORS = {'bra', 'brx', 'sync', 'brk', 'exit', 'ret', 'cont'}


class Block:
    def __init__(self, index, insns):
        self.index = index
        self.insns = insns
        self.addr = insns[0].addr


def jump_table(shader, at, addrs):
    """The addresses an indirect branch can go to. The compiler's switch is: load a word of the embedded
    constants indexed by a register, branch to it (the branch's own offset cancels the address after it)."""
    insns = shader.insns
    x = insns[at]
    if len(x.ops) != 2 or x.ops[0].kind != 'r' or x.ops[1].kind != 'i' or at + 1 >= len(insns):
        raise Unsupported('indirect branch: ' + x.text)
    if (x.ops[1].value + x.addr + 8) & 0xffffffff:
        raise Unsupported('indirect branch that is not to a table entry: ' + x.text)
    ordered = sorted(addrs)
    for back in range(at - 1, max(at - 96, -1), -1):
        y = insns[back]
        if y.ops and y.ops[0].kind == 'r' and y.ops[0].n == x.ops[0].n:
            if y.name != 'ld' or y.ops[1].kind != 'c' or y.ops[1].buf != 1 or y.ops[1].reg is None or y.pred is not None:
                break
            targets, off = [], y.ops[1].off
            while off + 4 <= len(shader.consts):
                raw = target = struct.unpack_from('<I', shader.consts, off)[0]
                if target % 8 or target > ordered[-1]:
                    break
                if target not in addrs:
                    target += 8  # a scheduling word, which is skipped
                if target not in addrs:
                    break
                targets.append((raw, target))
                off += 4
            if targets:
                return targets
            break
    raise Unsupported('indirect branch without a table: ' + x.text)


def blocks_of(shader):
    """Splits at branch targets and after everything that may leave the straight line."""
    insns = shader.insns
    addrs = {x.addr for x in insns}
    leaders = {insns[0].addr}
    for i, x in enumerate(insns):
        if x.name == 'brx':
            x.targets = jump_table(shader, i, addrs)
            leaders.update(t for _, t in x.targets)
        if x.name in ('bra', 'ssy', 'pbk', 'pcnt'):
            target = x.ops[-1].value
            if target not in addrs and target + 8 in addrs:  # a scheduling word: the instruction after it
                target += 8
                x.ops[-1].value = target
            if target not in addrs:
                raise Unsupported('%s to 0x%x, which is not an instruction' % (x.name, target))
            leaders.add(target)
        if x.name in TERMINATORS and i + 1 < len(insns):
            leaders.add(insns[i + 1].addr)
    blocks, current = [], []
    for x in insns:
        if x.addr in leaders and current:
            blocks.append(Block(len(blocks), current))
            current = []
        current.append(x)
    blocks.append(Block(len(blocks), current))
    return blocks, {b.addr: b.index for b in blocks}
