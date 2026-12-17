"""Conversions, functions, attributes and memory."""
import mx_compute
from mx_parse import Unsupported, Operand
from mx_ops import saturated, flags_from

ROUND = {'floor': 'floor(%s)', 'ceil': 'ceil(%s)', 'trunc': 'trunc(%s)', 'round': 'roundEven(%s)'}
INT_TYPES = ('s32', 'u32', 's16', 'u16', 's8', 'u8')


def rounded(i, expr, default):
    modes = [f for f in i.flags if f in ROUND]
    return (ROUND[modes[0]] if modes else default) % expr


def op_f2f(e, i):
    d, a = i.ops[:2]
    if i.flags.count('f32') != 2:
        raise Unsupported(i.text)
    return e.set_reg(d, 'U(%s)' % saturated(i, rounded(i, e.f(a), '%s')))


def op_f2i(e, i):
    d, a = i.ops[:2]
    kinds = [f for f in i.flags if f in INT_TYPES]
    if len(kinds) != 1 or 'f32' not in i.flags:
        raise Unsupported(i.text)
    value = rounded(i, e.f(a), 'roundEven(%s)')
    # Out of range saturates, as the processor does; int() and uint() of such a float are undefined in GLSL.
    limits = {'s32': ('-2147483648.0', '2147483520.0'), 'u32': ('0.0', '4294967040.0'), 's16': ('-32768.0', '32767.0'),
              'u16': ('0.0', '65535.0'), 's8': ('-128.0', '127.0'), 'u8': ('0.0', '255.0')}[kinds[0]]
    clamped = 'clamp(%s, %s, %s)' % (value, limits[0], limits[1])
    return e.set_reg(d, 'uint(int(%s))' % clamped if kinds[0][0] == 's' else 'uint(%s)' % clamped)


def op_i2f(e, i):
    d, a = i.ops[:2]
    kinds = [f for f in i.flags if f in INT_TYPES]
    if len(kinds) != 1:
        raise Unsupported(i.text)
    sign_mods = a.mods & {'abs', 'neg'}
    a.mods = a.mods - sign_mods
    raw = e.u(a)
    bits = int(kinds[0][1:])
    if kinds[0][0] == 's':
        value = 'int(%s)' % raw if bits == 32 else 'bitfieldExtract(int(%s), 0, %d)' % (raw, bits)
    else:
        value = raw if bits == 32 else '(%s & 0x%xu)' % (raw, (1 << bits) - 1)
    if 'abs' in sign_mods:
        value = 'abs(int(%s))' % value
    value = 'float(%s)' % value
    if 'neg' in sign_mods:
        value = '(-%s)' % value
    return e.set_reg(d, 'U(%s)' % value)


def op_i2i(e, i):
    d, a = i.ops[:2]
    kinds = [f for f in i.flags if f in INT_TYPES]
    if kinds not in (['s32', 's32'], ['u32', 'u32']) or i.has('sat'):
        raise Unsupported(i.text)
    value = e.u(a)
    if i.has('cc'):
        return ['{ uint v_ = %s;' % value] + e.set_reg(d, 'v_') + flags_from(e, i, 'v_') + ['}']
    return e.set_reg(d, value)


MUFU = {'cos': 'cos(%s)', 'sin': 'sin(%s)', 'ex2': 'exp2(%s)', 'lg2': 'log2(%s)', 'rcp': '(1.0 / %s)',
        'rsq': 'inversesqrt(%s)', 'sqrt': 'sqrt(%s)'}


def op_mufu(e, i):
    d, a = i.ops[:2]
    kinds = [f for f in i.flags if f in MUFU]
    if len(kinds) != 1:
        raise Unsupported(i.text)
    return e.set_reg(d, 'U(%s)' % saturated(i, MUFU[kinds[0]] % e.f(a)))


def op_rro(e, i):
    # Range reduction ahead of sin, cos and exp2; those functions take the value as it is.
    return e.set_reg(i.ops[0], 'U(%s)' % e.f(i.ops[1]))


def op_lea(e, i):
    if not i.has('hi') or i.has('x') or i.has('cc'):
        raise Unsupported(i.text)
    _, d, a, b, c, shift = i.ops[:6]
    n = shift.value
    if not 0 < n < 32:
        raise Unsupported(i.text)
    high = '(%s >> %d)' % (e.u(a), 32 - n)
    if not (c.kind == 'i' and c.value == 0):
        high = '((%s << %d) | %s)' % (e.u(c), n, high)
    return e.set_reg(d, '%s + %s' % (high, e.u(b)))


# --- attributes ---

GENERIC_FIRST, GENERIC_END = 0x80, 0x280


def generic(off):
    return (off - GENERIC_FIRST) >> 4, 'xyzw'[off >> 2 & 3]


def fragment_inputs(shader):
    """Which generic attributes a fragment shader reads, and whether each is flat (every read is constant)."""
    flat = {}
    for x in shader.insns:
        if x.name != 'ipa':
            continue
        a = x.ops[1]
        if a.reg is not None or 'idx' in x.flags:
            raise Unsupported('indexed attribute: ' + x.text)
        if GENERIC_FIRST <= a.off < GENERIC_END:
            n = generic(a.off)[0]
            flat.setdefault(n, set()).add('constant' in x.flags)
    return {n: kinds == {True} for n, kinds in flat.items()}, [n for n, kinds in flat.items() if len(kinds) == 2]


def op_ipa(e, i):
    d, a = i.ops[:2]
    if set(i.flags) - {'pass', 'constant', 'sat', 'sc'}:
        raise Unsupported('interpolation mode: ' + i.text)
    off = a.off
    if 0x70 <= off < 0x80:
        value = 'U(gl_FragCoord.%s)' % 'xyzw'[off >> 2 & 3]
    elif GENERIC_FIRST <= off < GENERIC_END:
        n, c = generic(off)
        value = 'v_attr%d.%s' % (n, c) if e.inputs[n] else 'U(v_attr%d.%s)' % (n, c)
    elif off == 0x3fc:
        value = '(gl_FrontFacing ? 0xffffffffu : 0u)'
    elif off in (0x2e0, 0x2e4):
        value = 'U(gl_PointCoord.%s)' % 'xy'[off >> 2 & 1]
    else:
        raise Unsupported('fragment input a[0x%x]' % off)
    if i.has('sat'):
        value = 'U(clamp(F(%s), 0.0, 1.0))' % value
    return e.set_reg(d, value)


def words_of(i):
    sizes = [f for f in i.flags if f in ('b32', 'b64', 'b128')]
    if len(sizes) != 1:
        raise Unsupported(i.text)
    return int(sizes[0][1:]) // 32


def load_order(d, src, count):
    # All lanes read the original address. Write the lane aliasing that address last.
    base = getattr(src, 'reg', None)
    for w in range(count):
        if d.n + w != base:
            yield w
    if base is not None and d.n <= base < d.n + count:
        yield base - d.n


def op_ld(e, i):
    d, src = i.ops[:2]
    out = []
    for w in load_order(d, src, words_of(i)):
        if src.kind == 'c':
            at = Operand('c', buf=src.buf, off=src.off + 4 * w, reg=src.reg)
            out += e.set_reg_at(d.n + w, e.cbuf(at))
        elif src.kind == 'm' and src.space == 's':
            out += e.set_reg_at(d.n + w, mx_compute.shared_word(e, src, w))
        elif src.kind == 'a' and e.shader.stage == 'vertex' and src.reg is None:
            off = src.off + 4 * w
            if GENERIC_FIRST <= off < GENERIC_END:
                n, c = generic(off)
                e.attrs.add(n)
                out += e.set_reg_at(d.n + w, 'AU%d(in_attr%d.%s)' % (n, n, c))
            elif off == 0x2fc:
                out += e.set_reg_at(d.n + w, 'uint(gl_VertexID)')
            elif off == 0x2f8:
                out += e.set_reg_at(d.n + w, 'uint(gl_InstanceID)')
            else:
                raise Unsupported('vertex input a[0x%x]' % off)
        else:
            raise Unsupported(i.text)
    return out


def op_st(e, i):
    dst, src = i.ops[:2]
    if dst.kind == 'm' and dst.space == 's':
        return ['%s = %s;' % (mx_compute.shared_word(e, dst, w), '0u' if src.kind == 'i' and not src.value else e.reg(src.n + w) if src.kind == 'r' else e.u(src))
                for w in range(words_of(i))]
    if dst.kind != 'a' or dst.reg is not None or e.shader.stage != 'vertex' or words_of(i) != 1:
        raise Unsupported(i.text)
    off = dst.off
    if 0x70 <= off < 0x80:
        return ['gl_Position.%s = F(%s);' % ('xyzw'[off >> 2 & 3], e.u(src))]
    if GENERIC_FIRST <= off < GENERIC_END:
        n, c = generic(off)
        e.outputs.add(n)
        return ['v_attr%d.%s = VW%d(%s);' % (n, c, n, e.u(src))]
    if off == 0x6c:
        return ['gl_PointSize = F(%s);' % e.u(src)]
    raise Unsupported('vertex output a[0x%x]' % off)


# --- storage buffers ---
# The shader holds 64-bit addresses and adds to them itself. The runtime gives buffer i the address (i+1)<<27,
# so the buffer is the address's top bits and the word in it the rest.

def op_ldg(e, i):
    d, src = i.ops[:2]
    if src.kind != 'm' or src.space != 'ncg' or src.reg is None:
        raise Unsupported(i.text)
    e.uses_ldg = True
    base = e.reg(src.reg)
    out = []
    for w in load_order(d, src, words_of(i)):
        out += e.set_reg_at(d.n + w, 'ldg(%s + %du)' % (base, src.off + 4 * w))
    return out


def op_stg(e, i):
    dst, src = i.ops[:2]
    if dst.kind != 'm' or dst.space != 'ncg' or dst.reg is None:
        raise Unsupported(i.text)
    e.uses_stg = True
    out = []
    for w in range(words_of(i)):
        value = '0u' if src.kind == 'i' else e.reg(src.n + w)
        out.append('stg(%s + %du, %s);' % (e.reg(dst.reg), dst.off + 4 * w, value))
    return out
