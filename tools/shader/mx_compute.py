"""What only compute shaders do: thread numbers, memory shared by a work group, atomics, barriers, image stores.

The machine runs a work group's threads 32 at a time ("lanes") and has instructions that look across them:
vote gives the lanes for which a predicate holds, $laneid a thread's own lane, $ltmask the lanes below it. The
game's shaders use these for one thing, giving each thread that has something to store a place in a list in
shared memory: the first such lane adds their count to the list's length and every lane takes the old length
plus the number of lanes below it. Translated with every thread a lane group of its own (lane 0, nothing
below, the vote its own predicate) the same code gives every thread a place of its own through the atomic
addition alone; only the order of the list differs, and that order was never fixed.
"""
from mx_parse import Unsupported

IMAGE_WORDS, IMAGE_END = 0x120, 0x168  # of the driver's constant buffer 2: 8 bytes per image slot (the game binds 4 to 7)
SPECIAL = {'$tidx': 'gl_LocalInvocationID.x', '$tidy': 'gl_LocalInvocationID.y', '$tidz': 'gl_LocalInvocationID.z',
           '$ctaidx': 'gl_WorkGroupID.x', '$ctaidy': 'gl_WorkGroupID.y', '$ctaidz': 'gl_WorkGroupID.z',
           '$laneid': '0u', '$ltmask': '0u'}
ATOMIC = {'add': 'atomicAdd', 'min': 'atomicMin', 'max': 'atomicMax', 'and': 'atomicAnd', 'or': 'atomicOr',
          'xor': 'atomicXor', 'exch': 'atomicExchange'}
COORDS = {'t2d': 2, 't3d': 3}


def special(e, i):
    """mov from a special register; None when it is not one of a compute shader's."""
    if e.shader.stage != 'compute' or len(i.flags) != 1 or i.flags[0] not in SPECIAL:
        return None
    return e.set_reg(i.ops[0], SPECIAL[i.flags[0]])


def shared_word(e, op, word=0):
    """The element of the shared array an s[...] operand names."""
    if op.kind != 'm' or op.space != 's':
        raise Unsupported('shared memory operand ' + repr(op))
    words = max(e.shader.shared_bytes // 4, 1)
    e.uses_shared = True
    off = op.off + 4 * word
    if op.reg is None:
        if off // 4 >= words:
            raise Unsupported('shared memory word %d of %d' % (off // 4, words))
        return 'sh_[%d]' % (off // 4)
    return 'sh_[min((%s + %du) >> 2, %du)]' % (e.reg(op.reg), off & 0xffffffff, words - 1)


def atomic_of(i):
    names = [f for f in i.flags if f in ATOMIC]
    if len(names) != 1 or not i.has('u32'):
        raise Unsupported(i.text)
    return ATOMIC[names[0]]


def op_atoms(e, i):
    d, mem, src = i.ops[:3]
    return e.set_reg(d, '%s(%s, %s)' % (atomic_of(i), shared_word(e, mem), e.u(src)))


def op_atom(e, i):
    """An atomic on a storage buffer. The function is one switch over the shader's buffers, like ldg and stg."""
    d, mem, src = i.ops[:3]
    if mem.kind != 'm' or mem.space != 'g' or mem.reg is None:
        raise Unsupported(i.text)
    name = atomic_of(i)
    e.atomics.add(name)
    e.uses_ldg = e.uses_stg = True
    return e.set_reg(d, 'g_%s(%s + %du, %s)' % (name, e.reg(mem.reg), mem.off & 0xffffffff, e.u(src)))


def op_vote(e, i):
    d, pred_dst, pred = i.ops[:3]
    if not i.has('all') and not i.has('any'):
        raise Unsupported(i.text)
    value = e.pred(pred)
    return e.set_reg(d, '%s ? 1u : 0u' % value) + e.set_pred(pred_dst, value)


def op_bar(e, i):
    if not i.has('sync'):
        raise Unsupported(i.text)
    return ['memoryBarrierShared();', 'barrier();']


def op_shfl(e, i):
    """A register of another lane, by lane number (idx) or of the lane paired with this one (bfly, which the
    game uses to reduce a value over the lanes before lane 0 puts the result in shared memory with an atomic
    minimum or maximum): with a lane group of one, the thread's own."""
    if not (i.has('idx') or i.has('bfly')) or len(i.ops) < 4:
        raise Unsupported(i.text)
    d, a = i.ops[-4:-2]
    return e.set_reg(d, e.u(a))


def op_sust(e, i):
    """Stores a texel: coordinates from the address register on, the four components from the second operand's
    register on, the image named by the handle in the third. The runtime says what the image holds (IF_, IW_)."""
    kinds = [f for f in i.flags if f in COORDS]
    if len(kinds) != 1 or not i.has('p') or not i.has('rgba') or not i.has('ign') or len(i.ops) != 3:
        raise Unsupported(i.text)
    where, value, handle = i.ops
    offsets = e.handles_before.get(handle.n) if handle.kind == 'r' else None
    if where.kind != 'm' or where.reg is None or where.off or not offsets or len(offsets) != 1:
        raise Unsupported('image handle: ' + i.text)
    off = next(iter(offsets))
    if not (IMAGE_WORDS <= off < IMAGE_END) or (off - IMAGE_WORDS) % 8:
        raise Unsupported('image handle from driver block word 0x%x' % off)
    count = COORDS[kinds[0]]
    slot = (off - IMAGE_WORDS) // 8
    name = '%s_i%d' % (e.prefix, slot)
    kind = '%dd' % count
    if e.images.setdefault(slot, (name, kind)) != (name, kind):
        raise Unsupported('image %d used with two shapes' % slot)
    at = ', '.join('int(%s)' % e.reg(where.reg + c) for c in range(count))
    color = ', '.join(e.reg(value.n + c) for c in range(4))
    return ['imageStore(%s, ivec%d(%s), IW_%s(uvec4(%s)));' % (name, count, at, name, color)]


def declarations(e):
    """Metadata lines and GLSL declarations of a compute shader's own things."""
    shader = e.shader
    meta = ['//! local %d %d %d' % shader.local]
    text = ['layout(local_size_x = %d, local_size_y = %d, local_size_z = %d) in;' % shader.local]
    if e.uses_shared:
        text.append('shared uint sh_[%d];' % max(shader.shared_bytes // 4, 1))
    for unit, (slot, (name, kind)) in enumerate(sorted(e.images.items())):
        meta.append('//! image %s %s %d' % (name, kind, slot))
        # The runtime defines IF_<name> (the format) and IW_<name> (bits to the image's texel type) to suit
        # the image bound; these are for one of 16-bit floats.
        text += ['#ifndef IF_%s' % name, '#define IF_%s rgba16f' % name, '#define IT_%s image%s' % (name, kind.upper()),
                 '#define IW_%s(u) uintBitsToFloat(u)' % name, '#endif',
                 # OpenGL ES fixes an image's unit here: the runtime binds the images in this order.
                 'layout(IF_%s, binding = %d) writeonly uniform highp IT_%s %s;' % (name, unit, name, name)]
    return meta, text
