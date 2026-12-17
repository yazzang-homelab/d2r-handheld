"""Half-precision pair instructions (sm_53, which the Tegra X1 is): HADD2, HMUL2, HFMA2 and HSETP2, decoded from
their encodings (envydis gm107 tables, variant sm60) since envydis prints their operands in an order the text
parser cannot take apart.

A register holds two halves: h0 in the low 16 bits, h1 in the high. An operand is read as a pair:
  swizzle 0 (h1_h0): the two halves as they are; 1 (f32): the register as one float, in both lanes;
  2 (h0_h0): h0 in both lanes; 3 (h1_h1): h1 in both lanes.
A result is written as: 0 both halves; 1 (f32) lane 0 as one 32-bit float; 2 (mrg_h0) lane 0 into h0, h1 kept;
3 (mrg_h1) lane 1 into h1, h0 kept.
"""
from mx_parse import Unsupported
import mx_ops


def bits(word, at, count):
    return word >> at & ((1 << count) - 1)


def reg_expr(e, n):
    return '0u' if n == 255 else e.reg(n)


def pair(e, value, swizzle, neg, absolute):
    """A vec2 expression of the operand's two lanes."""
    if swizzle == 0:
        v = 'unpackHalf2x16(%s)' % value
    elif swizzle == 1:
        v = 'vec2(F(%s))' % value
    elif swizzle == 2:
        v = 'unpackHalf2x16(%s).xx' % value
    else:
        v = 'unpackHalf2x16(%s).yy' % value
    if absolute:
        v = 'abs(%s)' % v
    if neg:
        v = '(-%s)' % v
    return v


def immediate_pair(word):
    """The two 9-bit immediates of the immediate forms: the top bits of each half, with their own signs."""
    low = bits(word, 20, 9) << 6 | bits(word, 29, 1) << 15
    high = bits(word, 30, 9) << 6 | bits(word, 56, 1) << 15
    return 'unpackHalf2x16(0x%08xu)' % (high << 16 | low)


def write(e, d, mode, value, sat):
    """Statements that store the vec2 `value` to register d by the write mode."""
    if sat:
        value = 'clamp(%s, 0.0, 1.0)' % value
    if d == 255:
        return []
    r = e.reg(d)
    if mode == 0:
        return ['%s = packHalf2x16(%s);' % (r, value)]
    if mode == 1:
        return ['%s = U((%s).x);' % (r, value)]
    if mode == 2:
        return ['%s = (%s & 0xffff0000u) | (packHalf2x16(%s) & 0xffffu);' % (r, r, value)]
    return ['%s = (%s & 0xffffu) | (packHalf2x16(%s) & 0xffff0000u);' % (r, r, value)]


def op_hadd2(e, i):
    w = i.word
    top = w >> 48
    d, a = bits(w, 0, 8), bits(w, 8, 8)
    first = pair(e, reg_expr(e, a), bits(w, 47, 2), bits(w, 43, 1), bits(w, 44, 1))
    if top & 0xfe80 == 0x7a00:  # immediate pair
        second = immediate_pair(w)
        mode, sat = bits(w, 49, 2), bits(w, 52, 1)
    elif top & 0xfff8 == 0x5d10:  # register
        second = pair(e, reg_expr(e, bits(w, 20, 8)), bits(w, 28, 2), bits(w, 31, 1), bits(w, 30, 1))
        mode, sat = bits(w, 49, 2), bits(w, 32, 1)
    else:
        raise Unsupported('hadd2 form: ' + i.text)
    return write(e, d, mode, '(%s + %s)' % (first, second), sat)


def op_hsetp2(e, i):
    w = i.word
    top = w >> 48
    if top & 0xfff8 == 0x5d20:  # register
        cmp, h_and = bits(w, 35, 4), bits(w, 49, 1)
        second = pair(e, reg_expr(e, bits(w, 20, 8)), bits(w, 28, 2), bits(w, 31, 1), bits(w, 30, 1))
    elif top & 0xfe80 == 0x7e00:  # immediate pair
        cmp, h_and = bits(w, 49, 4), bits(w, 53, 1)
        second = immediate_pair(w)
    else:
        raise Unsupported('hsetp2 form: ' + i.text)
    first = pair(e, reg_expr(e, bits(w, 8, 8)), bits(w, 47, 2), bits(w, 43, 1), bits(w, 44, 1))
    names = ['f', 'lt', 'eq', 'le', 'gt', 'ne', 'ge', 'num', 'nan', 'ltu', 'equ', 'leu', 'gtu', 'neu', 'geu', 't']
    test = mx_ops.FLOAT_COMPARE[names[cmp]]
    combine = mx_ops.COMBINE[['and', 'or', 'xor'][bits(w, 45, 2)]] if bits(w, 45, 2) < 3 else None
    if combine is None:
        raise Unsupported('hsetp2 combining operation: ' + i.text)
    pc = bits(w, 39, 3)
    pred = 'true' if pc == 7 else 'p%d' % pc
    if pc != 7:
        e.preds.add(pc)
    if bits(w, 42, 1):
        pred = 'false' if pred == 'true' else '!' + pred
    out = ['{ vec2 ha_ = %s, hb_ = %s;' % (first, second),
           'bool c0_ = %s, c1_ = %s;' % (test.format(a='ha_.x', b='hb_.x'), test.format(a='ha_.y', b='hb_.y'))]
    dest, other = bits(w, 3, 3), bits(w, 0, 3)
    if h_and:
        out.append('bool c_ = c0_ && c1_;')
        if dest != 7:
            e.preds.add(dest)
            out.append('p%d = (c_ %s %s);' % (dest, combine, pred))
        if other != 7:
            e.preds.add(other)
            out.append('p%d = (!c_ %s %s);' % (other, combine, pred))
    else:
        # Without h_and the first predicate takes lane 0 and the second lane 1.
        if dest != 7:
            e.preds.add(dest)
            out.append('p%d = (c0_ %s %s);' % (dest, combine, pred))
        if other != 7:
            e.preds.add(other)
            out.append('p%d = (c1_ %s %s);' % (other, combine, pred))
    return out + ['}']
