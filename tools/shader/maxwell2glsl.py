#!/usr/bin/env python3
"""Translates the game's compiled shaders (Maxwell machine code) to GLSL ES 3.20 for runtime/gpu.c.

  maxwell2glsl.py IN.code [-o OUT.glsl]
  maxwell2glsl.py --dir RAW_DIR --out GLSL_DIR      every *.code; prints "<id>: <reason>" for those it cannot

See README.txt for what the output promises the runtime.
"""
import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import mx_compute
import mx_more
import mx_ops
import mx_tex
import mx_half
import mx_opt
import mx_short
from mx_parse import Shader, Unsupported, blocks_of

PREFIX = {'vertex': 'vs', 'fragment': 'fs', 'compute': 'cs', 'geometry': 'gs', 'tess_control': 'tc', 'tess_eval': 'te'}
STORAGE_FIRST, STORAGE_END = 0x110, 0x610  # of the driver's constant buffer 0: 16 bytes per storage buffer
STORAGE_BINDING = {'vertex': 0, 'fragment': 8, 'compute': 16}
CC = {'neu': '!cc_z', 'ne': '!cc_z', 'eq': 'cc_z', 'equ': 'cc_z'}

OPS = {
    'tld4': mx_tex.op_tld4, 'txq': mx_tex.op_txq,
    'shfl': mx_ops.op_shfl, 'fswzadd': mx_ops.op_fswzadd,
    'fadd': mx_ops.op_fadd, 'fadd32i': mx_ops.op_fadd, 'fmul': mx_ops.op_fmul, 'fmul32i': mx_ops.op_fmul, 'ffma': mx_ops.op_ffma,
    'fmnmx': mx_ops.op_fmnmx, 'imnmx': mx_ops.op_imnmx, 'fcmp': mx_ops.op_fcmp, 'icmp': mx_ops.op_icmp, 'fset': mx_ops.op_fset,
    'iset': mx_ops.op_iset, 'fsetp': mx_ops.op_fsetp, 'isetp': mx_ops.op_isetp, 'psetp': mx_ops.op_psetp, 'sel': mx_ops.op_sel,
    'mov': mx_ops.op_mov, 'mov32i': mx_ops.op_mov, 'iadd': mx_ops.op_iadd, 'iadd32i': mx_ops.op_iadd, 'iscadd': mx_ops.op_iscadd,
    'iadd3': mx_ops.op_iadd3, 'shl': mx_ops.op_shl, 'shr': mx_ops.op_shr, 'lop': mx_ops.op_lop, 'lop32i': mx_ops.op_lop32i,
    'lop3': mx_ops.op_lop3, 'bfe': mx_ops.op_bfe, 'bfi': mx_ops.op_bfi, 'popc': mx_ops.op_popc, 'flo': mx_ops.op_flo,
    'xmad': mx_ops.op_xmad, 'r2p': mx_ops.op_r2p, 'f2f': mx_more.op_f2f, 'f2i': mx_more.op_f2i, 'i2f': mx_more.op_i2f,
    'i2i': mx_more.op_i2i, 'mufu': mx_more.op_mufu, 'rro': mx_more.op_rro, 'lea': mx_more.op_lea, 'ipa': mx_more.op_ipa,
    'ld': mx_more.op_ld, 'st': mx_more.op_st, 'ldg': mx_more.op_ldg, 'stg': mx_more.op_stg, 'tex': mx_tex.op_tex,
    'txd': mx_tex.op_txd, 'tlds': mx_tex.op_tlds, 'hadd2': mx_half.op_hadd2, 'hsetp2': mx_half.op_hsetp2,
    'atoms': mx_compute.op_atoms, 'atom': mx_compute.op_atom, 'vote': mx_compute.op_vote, 'bar': mx_compute.op_bar,
    'sust': mx_compute.op_sust,
}
# Where an instruction's register results go: operand index and how many registers from it.
WRITES = {'lop': [(1, 1)], 'lop3': [(0, 1), (1, 1)], 'tex': [(0, 4)], 'txd': [(0, 4)], 'tlds': [(0, 2), (1, 2)], 'ld': [(0, 4)],
          'ldg': [(0, 4)], 'lea': [(1, 1)], 'shfl': [(1, 1)], 'tld4': [(0, 4)], 'txq': [(0, 4)], 'sust': [], 'bar': [],
          'st': [], 'stg': []}


def condition(e, insn):
    """When a guarded instruction runs; None for always."""
    parts = []
    if insn.pred is not None:
        n, negated = insn.pred
        e.preds.add(n)
        parts.append(('!p%d' if negated else 'p%d') % n)
    if insn.name in ('bra', 'exit', 'sync', 'brk', 'kil'):
        for flag in insn.flags:
            if flag in CC:
                e.uses_cc = True
                parts.append(CC[flag])
            else:
                raise Unsupported('condition of "%s"' % insn.text)
    return ' && '.join(parts) if parts else None


def storage_word(e, op):
    """A read of the driver's table of storage buffers: the address the translation gives the buffer."""
    slot = e.storage.index(op.off & ~15)
    word = op.off & 15
    if word == 0:
        return '0x%xu' % ((slot + 1) << 27)
    if word == 8:
        return '(uint(%s_sb%d.length()) << 2)' % (e.prefix, slot)
    return '0u'


def handle_step(e, insn):
    """Follows texture handles through mov and or. True when the instruction only moves handle words."""
    def source(op):
        if op.kind == 'c' and op.buf == 2 and op.reg is None and mx_compute.IMAGE_WORDS <= op.off < mx_tex.WORDS_END:
            return {op.off}
        if op.kind == 'r' and op.n in e.handles:
            return e.handles[op.n]
        return None
    # Under a predicate too: the instruction that uses the handle is under the same one.
    if insn.name == 'mov' and len(insn.ops) > 1 and source(insn.ops[1]) and insn.ops[1].kind == 'c':
        e.handles[insn.ops[0].n] = source(insn.ops[1])
        return True
    if insn.name == 'lop' and insn.has('or') and len(insn.ops) == 4:
        a, b = source(insn.ops[2]), source(insn.ops[3])
        if a and b and not insn.ops[2].mods and not insn.ops[3].mods:
            e.handles[insn.ops[1].n] = a | b
            return True
    for index, count in WRITES.get(insn.name, [(0, 1)]):
        if insn.name in ('tex', 'txd'):
            count = bin(insn.ops[-1].value).count('1')
        elif insn.name in ('ld', 'ldg'):
            count = next((int(f[1:]) // 32 for f in insn.flags if f in ('b32', 'b64', 'b96', 'b128')), 4)
        if index < len(insn.ops) and insn.ops[index].kind == 'r':
            for n in range(insn.ops[index].n, insn.ops[index].n + count):
                e.handles.pop(n, None)
    # A copy of a handle is a handle (and is still copied: the register may be read as a number too).
    if insn.name == 'mov' and len(insn.ops) == 3 and insn.ops[1].kind == 'r' and not insn.ops[1].mods and insn.ops[2].value == 0xf:
        if insn.ops[1].n in e.handles and insn.ops[0].kind == 'r':
            e.handles[insn.ops[0].n] = e.handles[insn.ops[1].n]
    return False


def statements(e, insn):
    if insn.name in ('nop', 'depbar'):
        return []
    e.handles_before = dict(e.handles)  # a texture instruction may write over its own handle register
    if handle_step(e, insn):
        return []
    if insn.name == 'kil':
        return ['discard;']
    if insn.name == 'csetp':
        flags = [f for f in insn.flags if f in CC]
        if len(flags) != 1:
            raise Unsupported(insn.text)
        e.uses_cc = True
        return e.set_pred(insn.ops[0], mx_ops.combined(insn, CC[flags[0]], e.pred(insn.ops[-1])))
    handler = OPS.get(insn.name)
    if handler is None:
        raise Unsupported('instruction "%s"' % ' '.join([insn.name] + insn.flags[:2]))
    # Reads of the driver's blocks that have a meaning here are replaced before the handler sees them.
    for op in insn.ops:
        if op.kind == 'c' and op.buf == 0:
            if op.reg is None and STORAGE_FIRST <= op.off < STORAGE_END:
                op.kind, op.value = 'i', None
                op.literal = storage_word(e, op)
            else:
                e.driver_reads.add(('c0', op.off))
        elif op.kind == 'c' and op.buf == 2:
            e.driver_reads.add(('c2', op.off))
    return handler(e, insn)


class Translation(mx_ops.Emit):
    def __init__(self, shader):
        super().__init__(shader, PREFIX[shader.stage])
        self.textures = {}
        self.mipcounts = set()  # texture slots whose level count a txq reads, through a mipcount_<sampler> uniform
        self.handles = {}
        self.attrs, self.outputs = set(), set()
        self.inputs = {}
        self.uses_ldg = self.uses_stg = self.uses_brx = self.uses_shared = False
        self.images = {}  # image slot -> (name, kind)
        self.atomics = set()
        self.driver_reads = set()
        self.storage = sorted({op.off & ~15 for x in shader.insns for op in x.ops
                               if op.kind == 'c' and op.buf == 0 and op.reg is None and STORAGE_FIRST <= op.off < STORAGE_END})

    def u(self, op):
        if op.kind == 'i' and getattr(op, 'literal', None):
            return op.literal
        return super().u(op)


def flow(shader, blocks, index):
    """For each block the (ssy, pbk) stacks on entry, or None when a block is entered with different stacks:
    then the stacks are kept at run time. Also whether any block can be reached again."""
    states, loops, work = {0: ((), ())}, False, [0]
    while work:
        b = work.pop()
        ssy, pbk = states[b]
        block = blocks[b]
        successors = []
        for x in block.insns:
            if x.name == 'ssy':
                ssy = ssy + (index[x.ops[-1].value],)
            elif x.name == 'pbk':
                pbk = pbk + (index[x.ops[-1].value],)
        last = block.insns[-1]
        guarded = last.pred is not None or (last.name in ('bra', 'exit', 'sync', 'brk') and bool(last.flags))
        following = (b + 1, (ssy, pbk)) if b + 1 < len(blocks) else None
        if last.name == 'bra':
            successors.append((index[last.ops[-1].value], (ssy, pbk)))
        elif last.name == 'sync':
            if not ssy:
                return None, True
            successors.append((ssy[-1], (ssy[:-1], pbk)))
        elif last.name == 'brk':
            if not pbk:
                return None, True
            successors.append((pbk[-1], (ssy, pbk[:-1])))
        elif last.name == 'brx':
            successors += [(index[t], (ssy, pbk)) for _, t in last.targets]
        elif last.name in ('ret', 'cont'):
            raise Unsupported('instruction "%s"' % last.name)
        elif last.name != 'exit':
            guarded = True  # falls through
        if guarded and following:
            successors.append(following)
        for target, state in successors:
            if target <= b:
                loops = True
            if target not in states:
                states[target] = state
                work.append(target)
            elif states[target] != state:
                return None, True
    return states, loops


def body(e, shader):
    blocks, index = blocks_of(shader)
    states, loops = flow(shader, blocks, index)
    end = len(blocks)
    single = len(blocks) == 1
    lines = []
    for b, block in enumerate(blocks):
        if states is not None and b not in states:
            continue  # nothing leads here
        ssy, pbk = (list(s) for s in states[b]) if states is not None else ([], [])
        inner = []
        jump = None
        for x in block.insns:
            when = condition(e, x)
            if x.name in ('ssy', 'pbk'):
                target = index[x.ops[-1].value]
                if states is None:
                    inner.append('%s_[%s_n++] = %d;' % (x.name, x.name, target))
                else:
                    (ssy if x.name == 'ssy' else pbk).append(target)
                continue
            if x.name == 'brx':
                # The table's addresses become block numbers; an address not in the table ends the shader.
                chain = ''.join('t_ == 0x%xu ? %d : ' % (raw, index[t]) for raw, t in sorted(set(x.targets)))
                inner.append('{ uint t_ = %s; brx_ = %s%d; }' % (e.reg(x.ops[0].n), chain, end))
                e.uses_brx = True
                jump = (when, 'brx_')
                continue
            if x.name in ('bra', 'sync', 'brk', 'exit'):
                if x.name == 'bra':
                    target = str(index[x.ops[-1].value])
                elif x.name == 'exit':
                    target = str(end)
                elif states is None:
                    stack = 'ssy' if x.name == 'sync' else 'pbk'
                    target = '%s_[--%s_n]' % (stack, stack)
                else:
                    target = str((ssy if x.name == 'sync' else pbk)[-1])
                jump = (when, target)
                continue
            got = statements(e, x)
            if when is not None and got:
                got = ['if (%s) {' % when] + ['\t' + s for s in got] + ['}']
            inner += got
        if not single:
            following = str(b + 1) if b + 1 < end else str(end)
            if jump is None:
                inner.append('pc = %s;' % following)
            elif jump[0] is None:
                inner.append('pc = %s;' % jump[1])
            elif jump[1].endswith('_n]'):  # a pop must not happen when the jump is not taken
                inner.append('if (%s) pc = %s; else pc = %s;' % (jump[0], jump[1], following))
            else:
                inner.append('pc = %s ? %s : %s;' % (jump[0], jump[1], following))
            lines.append('if (pc == %d) {' % b)
            lines += ['\t' + s for s in inner]
            lines.append('}')
        else:
            lines += inner
    head = []
    if not single:
        head.append('int pc = 0;')
        if e.uses_brx:
            head.append('int brx_ = 0;')
        if states is None:
            head.append('int ssy_[16]; int ssy_n = 0; int pbk_[16]; int pbk_n = 0;')
            e.notes.append('run-time flow stacks')
        if loops:
            e.notes.append('dispatch-loop')
            lines = ['for (int n_ = 0; n_ < 65536 && pc != %d; n_++) {' % end] + ['\t' + s for s in lines] + ['}']
    return head + lines


def outputs(e, shader):
    """A fragment shader leaves its colors in registers from r0, one per component its header enables."""
    meta, decl, code, reg = [], [], [], 0
    for k in range(8):
        mask = shader.omap_target >> 4 * k & 15
        if not mask:
            continue
        meta.append('//! target %d %d' % (k, mask))
        decl += ['#ifndef OT%d' % k, '#define OT%d vec4' % k, '#define OW%d(u) uintBitsToFloat(u)' % k, '#endif',
                 'layout(location=%d) out OT%d o_color%d;' % (k, k, k)]
        parts = []
        for c in range(4):
            parts.append(e.reg(reg) if mask >> c & 1 else '0u')
            reg += mask >> c & 1
        code.append('o_color%d = OW%d(uvec4(%s));' % (k, k, ', '.join(parts)))
    if shader.omap_sample_mask:
        raise Unsupported('sample mask output')
    if shader.omap_depth:
        meta.append('//! depth')
        code.append('gl_FragDepth = F(%s);' % e.reg(reg + 1))
    return meta, decl, code


def translate(code_path, optimize=True):
    shader = Shader(code_path)
    if shader.stage not in ('vertex', 'fragment', 'compute'):
        raise Unsupported('%s stage' % shader.stage)
    e = Translation(shader)
    p = e.prefix
    mixed = []
    if shader.stage == 'fragment':
        e.inputs, mixed = mx_more.fragment_inputs(shader)
    main = body(e, shader)
    meta = ['//! stage %s' % shader.stage]
    decl = ['precision highp float;', 'precision highp int;', '#define F(x) uintBitsToFloat(x)', '#define U(x) floatBitsToUint(x)']
    for buf, size in sorted(e.ubos.items()):
        size = (size + 15) & ~15
        meta.append('//! ubo %d %d' % (buf, size))
        decl.append('layout(std140) uniform %s_cb%d { uvec4 %s_c%d[%d]; };' % (p, buf, p, buf, size // 16))
    if e.const_table:
        import struct
        words = struct.unpack_from('<%dI' % (len(shader.consts) // 4), shader.consts, 0)
        decl.append('const uint k1[%d] = uint[%d](%s);' % (len(words), len(words), ', '.join('0x%xu' % w for w in words)))
    tex_meta, tex_decl = mx_tex.declarations(e)
    meta += tex_meta
    decl += tex_decl
    if e.uses_ldg or e.uses_stg:
        if shader.stage not in STORAGE_BINDING or not e.storage:
            raise Unsupported('global memory without a storage buffer table entry')
        for slot, off in enumerate(e.storage):
            binding = STORAGE_BINDING[shader.stage] + slot
            meta.append('//! ssbo %s_sb%d 0x%x 0x%x %d%s' % (p, slot, off, (slot + 1) << 27, binding, ' written' if e.uses_stg else ''))
            decl.append('layout(std430, binding = %d) %sbuffer %s_sbb%d { uint %s_sb%d[]; };' % (
                binding, '' if e.uses_stg else 'readonly ', p, slot, p, slot))
        cases = ''.join(' case %du: return %s_sb%d[w];' % (s + 1, p, s) for s in range(len(e.storage)))
        decl.append('uint ldg(uint a) { uint w = (a & 0x7ffffffu) >> 2; switch (a >> 27) {%s } return 0u; }' % cases)
        if e.uses_stg:
            cases = ''.join(' case %du: %s_sb%d[w] = v; break;' % (s + 1, p, s) for s in range(len(e.storage)))
            decl.append('void stg(uint a, uint v) { uint w = (a & 0x7ffffffu) >> 2; switch (a >> 27) {%s } }' % cases)
        for name in sorted(e.atomics):
            cases = ''.join(' case %du: return %s(%s_sb%d[w], v);' % (s + 1, name, p, s) for s in range(len(e.storage)))
            decl.append('uint g_%s(uint a, uint v) { uint w = (a & 0x7ffffffu) >> 2; switch (a >> 27) {%s } return 0u; }' % (name, cases))
    start, finish = [], []
    if shader.stage == 'compute':
        compute_meta, compute_decl = mx_compute.declarations(e)
        meta += compute_meta
        decl = decl[:2] + compute_decl + decl[2:]
    elif shader.stage == 'vertex':
        for n in sorted(e.attrs):
            meta.append('//! attr %d' % n)
            decl += ['#ifndef AT%d' % n, '#define AT%d vec4' % n, '#define AU%d(v) floatBitsToUint(v)' % n, '#endif',
                     'layout(location=%d) in AT%d in_attr%d;' % (n, n, n)]
        for n in sorted(e.outputs):
            meta.append('//! out %d' % n)
            decl += ['#ifndef VT%d' % n, '#define VQ%d' % n, '#define VT%d vec4' % n, '#define VW%d(u) uintBitsToFloat(u)' % n, '#endif',
                     'layout(location=%d) VQ%d out VT%d v_attr%d;' % (n, n, n, n)]
            start.append('v_attr%d = VW%d(uvec4(0u, 0u, 0u, 0x3f800000u));' % (n, n))
        decl += ['#ifndef VS_EXTRA_DECL', '#define VS_EXTRA_DECL', '#define VS_EXTRA_INIT', '#endif', 'VS_EXTRA_DECL']
        start = ['VS_EXTRA_INIT', 'gl_Position = vec4(0.0, 0.0, 0.0, 1.0);'] + start
    else:
        for n, flat in sorted(e.inputs.items()):
            meta.append('//! in %d %s' % (n, 'flat' if flat else 'smooth'))
            decl.append('layout(location=%d) %s v_attr%d;' % (n, 'flat in uvec4' if flat else 'in vec4', n))
        for n in mixed:
            e.notes.append('attribute %d is read both flat and interpolated; it is interpolated' % n)
        out_meta, out_decl, finish = outputs(e, shader)
        meta += out_meta
        decl += out_decl
        if shader.kills or any(x.name == 'kil' for x in shader.insns):
            meta.append('//! discard')
    for space in ('c0', 'c2'):
        offs = sorted(off for s, off in e.driver_reads if s == space)
        if offs:
            meta.append('//! %s %s' % (space, ' '.join('0x%x' % o for o in offs)))
    meta += ['//! note %s' % n for n in e.notes]
    local = []
    if e.regs:
        names = sorted(e.regs)
        local += ['uint %s;' % ', '.join('r%d = 0u' % n for n in names[at:at + 16]) for at in range(0, len(names), 16)]
    if e.preds:
        local.append('bool %s;' % ', '.join('p%d = false' % n for n in sorted(e.preds)))
    if e.uses_cc:
        local.append('bool cc_z = false, cc_s = false, cc_c = false;')
    text = meta + ['#version 320 es'] + decl + ['void main() {'] + ['\t' + s for s in start + local + main + finish] + ['}', '']
    out = '\n'.join(text)
    return mx_short.shorten(code_path, mx_opt.optimize_glsl(out)) if optimize else out


def main(argv):
    optimize = True
    args = [argv[0]]
    for a in argv[1:]:
        if a == '--no-opt':
            optimize = False
        else:
            args.append(a)
    argv = args
    if len(argv) == 5 and argv[1] == '--dir' and argv[3] == '--out':
        os.makedirs(argv[4], exist_ok=True)
        failed = 0
        for name in sorted(os.listdir(argv[2])):
            if not name.endswith('.code'):
                continue
            target = os.path.join(argv[4], name[:-5] + '.glsl')
            try:
                text = translate(os.path.join(argv[2], name), optimize=optimize)
            except Unsupported as why:
                print('%s: %s' % (name[:-5], why))
                failed += 1
            except (AttributeError, IndexError, KeyError, TypeError, ValueError) as why:
                # An instruction shape the translator does not know: reported like the others, not guessed at.
                print('%s: unexpected shape (%s: %s)' % (name[:-5], type(why).__name__, why))
                failed += 1
            else:
                with open(target, 'w') as f:
                    f.write(text)
                continue
            if os.path.exists(target):
                os.unlink(target)
        return 1 if failed else 0
    if len(argv) in (2, 4) and (len(argv) == 2 or argv[2] == '-o'):
        try:
            text = translate(argv[1], optimize=optimize)
        except Unsupported as why:
            print('%s: %s' % (os.path.basename(argv[1])[:-5], why))
            return 1
        if len(argv) == 4:
            with open(argv[3], 'w') as f:
                f.write(text)
        else:
            sys.stdout.write(text)
        return 0
    sys.stderr.write(__doc__)
    return 2


if __name__ == '__main__':
    sys.exit(main(sys.argv))
