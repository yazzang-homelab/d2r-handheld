"""What each arithmetic and logic instruction computes, as GLSL statements over `uint` registers r0.. and
`bool` predicates p0..p6. F(x) and U(x) are uintBitsToFloat and floatBitsToUint."""
import struct
from mx_parse import Unsupported


class Emit:
    """Operand expressions; the rest of the translator's state is added by the modules that need it."""

    def __init__(self, shader, prefix):
        self.shader = shader
        self.prefix = prefix
        self.regs = set()
        self.preds = set()
        self.ubos = {}  # buffer -> highest byte read, exclusive
        self.uses_cc = False
        self.const_table = False  # the embedded constants are read by a computed index
        self.notes = []

    # --- operands ---
    def reg(self, n):
        self.regs.add(n)
        return 'r%d' % n

    def cbuf(self, op):
        if op.buf == 1:
            if op.reg is not None:
                self.const_table = True
                at = '(%s+%du)' % (self.reg(op.reg), op.off) if op.off else self.reg(op.reg)
                return 'k1[min(%s>>2, %du)]' % (at, max(len(self.shader.consts) // 4 - 1, 0))
            if op.off + 4 > len(self.shader.consts):
                return '0u'
            return '0x%08xu' % struct.unpack_from('<I', self.shader.consts, op.off)[0]
        name = '%s_c%d' % (self.prefix, op.buf)
        if op.reg is None:
            self.ubos[op.buf] = max(self.ubos.get(op.buf, 0), op.off + 4)
            return '%s[%d].%s' % (name, op.off >> 4, 'xyzw'[op.off >> 2 & 3])
        self.ubos[op.buf] = 65536
        at = '(%s+%du)' % (self.reg(op.reg), op.off) if op.off else self.reg(op.reg)
        return '%s[(%s>>4)&4095u][(%s>>2)&3u]' % (name, at, at)

    def u(self, op):
        """The operand's 32 bits, integer modifiers applied."""
        if op.kind == 'r':
            e = self.reg(op.n)
        elif op.kind == 'i':
            e = '0x%xu' % op.value if op.value > 9 else '%du' % op.value
        elif op.kind == 'c':
            e = self.cbuf(op)
        else:
            raise Unsupported('operand ' + repr(op))
        if 'h1' in op.mods:
            e = '(%s>>16)' % e
        elif 'h0' in op.mods:
            e = '(%s&0xffffu)' % e
        for i in range(4):
            if 'b%d' % i in op.mods:
                e = '((%s>>%d)&0xffu)' % (e, 8 * i)
        if 'abs' in op.mods:
            e = 'uint(abs(int(%s)))' % e
        if 'neg' in op.mods:
            e = '(-%s)' % e
        if 'inv' in op.mods or 'not' in op.mods:
            e = '(~%s)' % e
        return e

    def f(self, op):
        """The operand as a float, float modifiers applied."""
        mods = op.mods
        op.mods = set()
        e = 'F(%s)' % self.u(op)
        op.mods = mods
        if op.kind == 'i' and op.value == 0:
            e = '0.0'
        if 'abs' in mods:
            e = 'abs(%s)' % e
        if 'neg' in mods:
            e = '(-%s)' % e
        if mods - {'abs', 'neg'}:
            raise Unsupported('float operand modifiers %s' % sorted(mods))
        return e

    def s(self, op):
        return 'int(%s)' % self.u(op)

    def pred(self, op):
        """A predicate operand; envydis prints the always-true predicate 7 as 0x1."""
        if op.kind == 'i' and op.value == 1:
            e = 'true'
        elif op.kind == 'p' and op.n == 7:
            e = 'true'
        elif op.kind == 'p':
            self.preds.add(op.n)
            e = 'p%d' % op.n
        else:
            raise Unsupported('predicate operand ' + repr(op))
        if 'not' in op.mods:
            e = 'false' if e == 'true' else '!' + e
        return e

    def set_reg(self, op, expr):
        if op.kind == 'i' and op.value == 0:
            return []  # the zero register: the result is dropped
        if op.kind != 'r':
            raise Unsupported('destination ' + repr(op))
        return ['%s = %s;' % (self.reg(op.n), expr)]

    def set_reg_at(self, n, expr):
        return ['%s = %s;' % (self.reg(n), expr)] if n < 255 else []

    def set_pred(self, op, expr):
        if op.kind == 'i':
            return []  # predicate 7 cannot be written
        if op.kind != 'p':
            raise Unsupported('predicate destination ' + repr(op))
        if op.n == 7:
            return []
        self.preds.add(op.n)
        return ['p%d = %s;' % (op.n, expr)]


FLOAT_COMPARE = {
    'f': 'false', 't': 'true', 'lt': '({a} < {b})', 'eq': '({a} == {b})', 'le': '({a} <= {b})', 'gt': '({a} > {b})',
    'ne': '({a} < {b} || {a} > {b})', 'ge': '({a} >= {b})', 'ltu': '!({a} >= {b})', 'leu': '!({a} > {b})',
    'gtu': '!({a} <= {b})', 'geu': '!({a} < {b})', 'neu': '({a} != {b})', 'equ': '!({a} < {b} || {a} > {b})',
    'num': '({a} == {a} && {b} == {b})', 'nan': '({a} != {a} || {b} != {b})',
}
INT_COMPARE = {'f': 'false', 't': 'true', 'lt': '<', 'eq': '==', 'le': '<=', 'gt': '>', 'ne': '!=', 'ge': '>='}
COMBINE = {'and': '&&', 'or': '||', 'xor': '!='}


def find(insn, table, what):
    hits = [f for f in insn.flags if f in table]
    if len(hits) != 1:
        raise Unsupported('%s of "%s"' % (what, insn.text))
    return hits[0]


def float_compare(e, insn, a, b):
    return FLOAT_COMPARE[find(insn, FLOAT_COMPARE, 'comparison')].format(a=a, b=b)


def int_compare(e, insn, a, b):
    op = INT_COMPARE[find(insn, INT_COMPARE, 'comparison')]
    if op in ('false', 'true'):
        return op
    if insn.has('x'):
        # The high half of a 64-bit comparison; the subtraction of the low halves left its flags. Only equality
        # is taken: it needs the zero flag alone.
        if op not in ('==', '!='):
            raise Unsupported('comparison with carry: ' + insn.text)
        e.uses_cc = True
        return '(%s == %s && cc_z)' % (e.u(a), e.u(b)) if op == '==' else '(%s != %s || !cc_z)' % (e.u(a), e.u(b))
    return '(%s %s %s)' % (e.u(a), op, e.u(b)) if insn.has('u32') else '(%s %s %s)' % (e.s(a), op, e.s(b))


def combined(insn, condition, pred, first=True):
    """`condition` joined with a predicate by the instruction's and/or/xor."""
    ops = [f for f in insn.flags if f in COMBINE]
    if not ops:
        raise Unsupported('no combining operation: ' + insn.text)
    op = ops[0 if first else -1]
    if pred == 'true':
        return condition if op == 'and' else 'true' if op == 'or' else '!%s' % condition
    if pred == 'false':
        return 'false' if op == 'and' else condition
    return '(%s %s %s)' % (condition, COMBINE[op], pred)


def saturated(insn, expr):
    return 'clamp(%s, 0.0, 1.0)' % expr if insn.has('sat') else expr


def flags_from(e, insn, value):
    """Statements that set the zero and sign flags from a result, when the instruction asks for it."""
    if not insn.has('cc'):
        return []
    e.uses_cc = True
    return ['cc_z = %s == 0u; cc_s = int(%s) < 0;' % (value, value)]


def op_fadd(e, i):
    d, a, b = i.ops[:3]
    return e.set_reg(d, 'U(%s)' % saturated(i, '%s + %s' % (e.f(a), e.f(b))))


def op_shfl(e, i):
    """The value the neighbouring pixel of the 2x2 quad has. The game only uses it to take derivatives itself
    (with fswzadd below), so the neighbour is rebuilt from the derivative, which is what the driver has."""
    if e.shader.stage == 'compute':
        import mx_compute
        return mx_compute.op_shfl(e, i)
    if e.shader.stage != 'fragment' or not i.has('bfly') or len(i.ops) < 4:
        raise Unsupported(i.text)
    d, a, lane, mask = i.ops[-4:]
    if lane.kind != 'i' or mask.kind != 'i' or mask.value != 0x1c03 or lane.value not in (1, 2) or a.kind != 'r':
        raise Unsupported(i.text)
    axis = 'xy'[lane.value - 1]
    value = e.f(a)
    return e.set_reg(d, 'U(%s + dFd%s(%s) * ((int(gl_FragCoord.%s) & 1) == 0 ? 1.0 : -1.0))' % (value, axis, value, axis))


def op_fswzadd(e, i):
    """Adds with a sign per pixel of the 2x2 quad: two bits each, pixel = x parity + 2 * y parity."""
    if e.shader.stage != 'fragment' or len(i.ops) < 4 or i.ops[3].kind != 'i' or i.flags:
        raise Unsupported(i.text)
    d, a, b, swizzle = i.ops[:4]
    signs = [('', ' + '), ('', ' - '), ('-', ' + '), ('-', ' - ')]
    lanes = ['%s%s%s%s' % (signs[swizzle.value >> 2 * n & 3][0], e.f(a), signs[swizzle.value >> 2 * n & 3][1], e.f(b)) for n in range(4)]
    px, py = '(int(gl_FragCoord.x) & 1) == 0', '(int(gl_FragCoord.y) & 1) == 0'
    return e.set_reg(d, 'U(%s ? (%s ? %s : %s) : (%s ? %s : %s))' % (py, px, lanes[0], lanes[1], px, lanes[2], lanes[3]))


def op_fmul(e, i):
    d, a, b = i.ops[:3]
    scale = {'d2': ' * 0.5', 'd4': ' * 0.25', 'd8': ' * 0.125', 'm2': ' * 2.0', 'm4': ' * 4.0', 'm8': ' * 8.0'}
    extra = ''.join(v for k, v in scale.items() if i.has(k))
    return e.set_reg(d, 'U(%s)' % saturated(i, '%s * %s%s' % (e.f(a), e.f(b), extra)))


def op_ffma(e, i):
    d, a, b, c = i.ops[:4]
    return e.set_reg(d, 'U(%s)' % saturated(i, '%s * %s + %s' % (e.f(a), e.f(b), e.f(c))))


def op_fmnmx(e, i):
    d, a, b, p = i.ops[:4]
    choose = e.pred(p)
    lo, hi = 'min(%s, %s)' % (e.f(a), e.f(b)), 'max(%s, %s)' % (e.f(a), e.f(b))
    value = lo if choose == 'true' else hi if choose == 'false' else '(%s ? %s : %s)' % (choose, lo, hi)
    return e.set_reg(d, 'U(%s)' % value)


def op_imnmx(e, i):
    d, a, b, p = i.ops[:4]
    choose = e.pred(p)
    get = e.u if i.has('u32') else e.s
    lo, hi = 'min(%s, %s)' % (get(a), get(b)), 'max(%s, %s)' % (get(a), get(b))
    value = lo if choose == 'true' else hi if choose == 'false' else '(%s ? %s : %s)' % (choose, lo, hi)
    return e.set_reg(d, 'uint(%s)' % value)


def op_fcmp(e, i):
    d, a, b, c = i.ops[:4]
    return e.set_reg(d, '%s ? %s : %s' % (float_compare(e, i, e.f(c), '0.0'), e.u(a), e.u(b)))


def op_icmp(e, i):
    d, a, b, c = i.ops[:4]
    zero = type(c)('i', value=0)
    return e.set_reg(d, '%s ? %s : %s' % (int_compare(e, i, c, zero), e.u(a), e.u(b)))


def op_fset(e, i):
    d, a, b, p = i.ops[:4]
    cond = combined(i, float_compare(e, i, e.f(a), e.f(b)), e.pred(p))
    value = '(%s ? %s : 0u)' % (cond, '0x3f800000u' if i.has('bf') else '0xffffffffu')
    return e.set_reg(d, value) + (flags_from(e, i, e.reg(d.n)) if d.kind == 'r' else flags_from(e, i, value))


def op_iset(e, i):
    d, a, b, p = i.ops[:4]
    cond = combined(i, int_compare(e, i, a, b), e.pred(p))
    value = '(%s ? %s : 0u)' % (cond, '0x3f800000u' if i.has('bf') else '0xffffffffu')
    return e.set_reg(d, value) + flags_from(e, i, value)


def setp(e, i, cond):
    d, second, p = i.ops[0], i.ops[1], i.ops[-1]
    pred = e.pred(p)
    out = ['{ bool c_ = %s;' % cond]
    out += e.set_pred(d, combined(i, 'c_', pred, first=False))
    out += e.set_pred(second, combined(i, '!c_', pred, first=False))
    return out + ['}']


def op_fsetp(e, i):
    return setp(e, i, float_compare(e, i, e.f(i.ops[2]), e.f(i.ops[3])))


def op_isetp(e, i):
    return setp(e, i, int_compare(e, i, i.ops[2], i.ops[3]))


def op_psetp(e, i):
    d, second, a, b, c = i.ops[:5]
    ops = [f for f in i.flags if f in COMBINE]
    if len(ops) != 2:
        raise Unsupported(i.text)
    first = '(%s %s %s)' % (e.pred(a), COMBINE[ops[0]], e.pred(b))
    out = ['{ bool c_ = %s;' % first]
    out += e.set_pred(d, '(c_ %s %s)' % (COMBINE[ops[1]], e.pred(c)))
    out += e.set_pred(second, '(!c_ %s %s)' % (COMBINE[ops[1]], e.pred(c)))
    return out + ['}']


def op_sel(e, i):
    d, a, b, p = i.ops[:4]
    return e.set_reg(d, '%s ? %s : %s' % (e.pred(p), e.u(a), e.u(b)))


def op_mov(e, i):
    if len(i.ops) == 1:
        import mx_compute
        got = mx_compute.special(e, i)
        if got is not None:
            return got
        # A register of the rasteriser. The renderer draws with the game's own orientation (lower-left origin,
        # as the game's device uses), where the direction of y is +1.
        if i.flags != ['$y_direction']:
            raise Unsupported(i.text)
        return e.set_reg(i.ops[0], 'U(1.0)')
    return e.set_reg(i.ops[0], e.u(i.ops[1]))


# --- integers ---

def op_iadd(e, i):
    d, a, b = i.ops[:3]
    x, y = e.u(a), e.u(b)
    if i.has('x'):  # with the carry of the addition before it: the high half of a 64-bit sum
        e.uses_cc = True
        if i.has('cc'):
            raise Unsupported('carry in and out: ' + i.text)
        return e.set_reg(d, '%s + %s + uint(cc_c)' % (x, y))
    if i.has('cc'):
        e.uses_cc = True
        return ['{ uint a_ = %s; uint s_ = a_ + %s; cc_c = s_ < a_; cc_z = s_ == 0u; cc_s = int(s_) < 0;' % (x, y)] + \
            e.set_reg(d, 's_') + ['}']
    return e.set_reg(d, '%s + %s' % (x, y))


def op_iscadd(e, i):
    d, a, b, shift = i.ops[:4]
    x = '(%s << %d)' % (e.u(a), shift.value)
    if i.has('cc'):
        e.uses_cc = True
        return ['{ uint a_ = %s; uint s_ = a_ + %s; cc_c = s_ < a_; cc_z = s_ == 0u; cc_s = int(s_) < 0;' % (x, e.u(b))] + \
            e.set_reg(d, 's_') + ['}']
    return e.set_reg(d, '%s + %s' % (x, e.u(b)))


def op_iadd3(e, i):
    d, a, b, c = i.ops[:4]
    total = '(%s + %s)' % (e.u(a), e.u(b))
    if i.has('ls'):
        total = '(%s << 16)' % total
    elif i.has('rs'):
        total = '(%s >> 16)' % total
    return e.set_reg(d, '%s + %s' % (total, e.u(c)))


def shift_count(e, i, op):
    """The count and whether it is known to be below 32."""
    if op.kind == 'i':
        return (str(op.value & 31), True) if i.has('w') else (str(op.value), op.value < 32)
    return ('(%s & 31u)' % e.u(op), True) if i.has('w') else (e.u(op), False)


def op_shl(e, i):
    d, a, b = i.ops[:3]
    count, small = shift_count(e, i, b)
    if small:
        return e.set_reg(d, '%s << %s' % (e.u(a), count))
    return e.set_reg(d, '%s < 32u ? %s << %s : 0u' % (count, e.u(a), count))


def op_shr(e, i):
    d, a, b = i.ops[:3]
    count, small = shift_count(e, i, b)
    if i.has('u32'):
        if small:
            return e.set_reg(d, '%s >> %s' % (e.u(a), count))
        return e.set_reg(d, '%s < 32u ? %s >> %s : 0u' % (count, e.u(a), count))
    if small:
        return e.set_reg(d, 'uint(%s >> %s)' % (e.s(a), count))
    return e.set_reg(d, 'uint(%s >> min(%s, 31u))' % (e.s(a), count))


LOGIC = {'and': '({a} & {b})', 'or': '({a} | {b})', 'xor': '({a} ^ {b})', 'pass_b': '{b}'}
PRED_MODE = {'nz': '!= 0u', 'z': '== 0u'}


def logic(e, i, pred_dst, d, value):
    modes = [f for f in i.flags if f in PRED_MODE]
    out = []
    if modes or i.has('cc'):
        out.append('{ uint v_ = %s;' % value)
        out += e.set_reg(d, 'v_')
        if modes:
            out += e.set_pred(pred_dst, 'v_ %s' % PRED_MODE[modes[0]])
        out += flags_from(e, i, 'v_')
        return out + ['}']
    return e.set_reg(d, value)


def op_lop(e, i):
    pred_dst, d, a, b = i.ops[:4]
    return logic(e, i, pred_dst, d, LOGIC[find(i, LOGIC, 'operation')].format(a=e.u(a), b=e.u(b)))


def op_lop32i(e, i):
    d, a, b = i.ops[:3]
    return e.set_reg(d, LOGIC[find(i, LOGIC, 'operation')].format(a=e.u(a), b=e.u(b)))


def op_lop3(e, i):
    d, a, b, c, lut = i.ops[-5:]
    pred_dst = i.ops[-6] if len(i.ops) > 5 else None
    if lut.kind != 'i':
        raise Unsupported(i.text)
    x, y, z = e.u(a), e.u(b), e.u(c)
    terms = []
    for n in range(8):  # bit n of the table is the result for the input bits a = n>>2, b = n>>1, c = n
        if lut.value >> n & 1:
            terms.append('(%s%s & %s%s & %s%s)' % ('' if n & 4 else '~', x, '' if n & 2 else '~', y, '' if n & 1 else '~', z))
    simple = {0x00: '0u', 0xff: '0xffffffffu', 0xf0: x, 0xcc: y, 0xaa: z, 0x80: '(%s & %s & %s)' % (x, y, z),
              0xfe: '(%s | %s | %s)' % (x, y, z), 0xf8: '(%s | (%s & %s))' % (x, y, z), 0xe0: '(%s & (%s | %s))' % (x, y, z),
              0x96: '(%s ^ %s ^ %s)' % (x, y, z), 0xc0: '(%s & %s)' % (x, y), 0xa0: '(%s & %s)' % (x, z), 0x88: '(%s & %s)' % (y, z),
              0xfc: '(%s | %s)' % (x, y), 0xfa: '(%s | %s)' % (x, z), 0xee: '(%s | %s)' % (y, z)}
    value = simple.get(lut.value, '(' + ' | '.join(terms) + ')')
    return logic(e, i, pred_dst, d, value)


def bit_field(e, op):
    """Position and length of a bit field operand: bytes 0 and 1."""
    if op.kind == 'i':
        return str(op.value & 255), str(op.value >> 8 & 255), (op.value & 255, op.value >> 8 & 255)
    v = e.u(op)
    return 'int(%s & 255u)' % v, 'int((%s >> 8) & 255u)' % v, None


def op_bfe(e, i):
    d, a, b = i.ops[:3]
    pos, length, known = bit_field(e, b)
    src = 'bitfieldReverse(%s)' % e.u(a) if i.has('brev') else e.u(a)
    if known and (known[1] == 0 or known[0] + known[1] > 32):
        raise Unsupported('bit field out of range: ' + i.text)
    if not known:
        length = 'min(%s, 32 - min(%s, 32))' % (length, pos)
        pos = 'min(%s, 31)' % pos
    if i.has('u32'):
        return e.set_reg(d, 'bitfieldExtract(%s, %s, %s)' % (src, pos, length))
    return e.set_reg(d, 'uint(bitfieldExtract(int(%s), %s, %s))' % (src, pos, length))


def op_bfi(e, i):
    d, insert, field, base = i.ops[:4]
    pos, length, known = bit_field(e, field)
    if known and known[0] > 31:
        raise Unsupported('bit field out of range: ' + i.text)
    if known and known[0] + known[1] > 32:
        length = str(32 - known[0])  # the field ends where the register does
    if not known:
        length = 'min(%s, 32 - min(%s, 32))' % (length, pos)
        pos = 'min(%s, 31)' % pos
    return e.set_reg(d, 'bitfieldInsert(%s, %s, %s, %s)' % (e.u(base), e.u(insert), pos, length))


def op_popc(e, i):
    return e.set_reg(i.ops[0], 'uint(bitCount(%s))' % e.u(i.ops[1]))


def op_flo(e, i):
    d, a = i.ops[:2]
    msb = 'findMSB(%s)' % (e.u(a) if i.has('u32') else e.s(a))
    if i.has('sh'):
        return ['{ int m_ = %s;' % msb] + e.set_reg(d, 'm_ < 0 ? 0xffffffffu : uint(31 - m_)') + ['}']
    return e.set_reg(d, 'uint(%s)' % msb)


def op_xmad(e, i):
    d, a, b, c = i.ops[:4]
    if any(f in ('s16', 'csfu') for f in i.flags):
        raise Unsupported(i.text)
    high_b = 'h1' in b.mods
    b.mods = b.mods - {'h1', 'h0'}
    whole_b = e.u(b)
    half_a = e.u(a) if 'h1' in a.mods else '(%s & 0xffffu)' % e.u(a)
    half_b = '(%s >> 16)' % whole_b if high_b else '(%s & 0xffffu)' % whole_b
    product = '%s * %s' % (half_a, half_b)
    if i.has('psl'):
        product = '((%s) << 16)' % product
    whole_c = e.u(c)
    addend = whole_c
    if i.has('clo'):
        addend = '(%s & 0xffffu)' % whole_c
    elif i.has('chi'):
        addend = '(%s >> 16)' % whole_c
    elif i.has('cbcc'):
        addend = '(%s + (%s << 16))' % (whole_c, whole_b)
    total = '%s + %s' % (product, addend)
    if i.has('mrg'):
        total = '((%s) & 0xffffu) | (%s << 16)' % (total, whole_b)
    return e.set_reg(d, total)


def op_r2p(e, i):
    src, mask = i.ops[:2]
    if not i.has('pr'):
        raise Unsupported(i.text)
    out = []
    for n in range(7):
        if mask.value >> n & 1:
            e.preds.add(n)
            out.append('p%d = (%s >> %d & 1u) != 0u;' % (n, e.u(src), n))
    return out
