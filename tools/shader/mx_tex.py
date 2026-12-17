"""Texture instructions.

A texture is named by a handle the shader builds from its driver block (constant buffer 2): the word at
0x168 + 8*t for separate texture slot t, OR-ed with the word at 0x568 + 8*s for separate sampler slot s.
Instructions without a handle operand name a word of that block by index instead.
"""
from mx_parse import Unsupported

TEXTURE_WORDS, SAMPLER_WORDS, WORDS_END = 0x168, 0x568, 0x968
SAMPLER_TYPES = {'1d': 'sampler2D', '2d': 'sampler2D', '3d': 'sampler3D', 'cube': 'samplerCube', '2darray': 'sampler2DArray',
                 'cubearray': 'samplerCubeArray', '2dshadow': 'sampler2DShadow', '2darrayshadow': 'sampler2DArrayShadow',
                 'cubeshadow': 'samplerCubeShadow', '2dms': 'sampler2DMS'}
COORDS = {'t1d': 1, 't2d': 2, 't3d': 3, 'tcube': 3}


def slots_of(offsets):
    """Texture and sampler slot of the driver block words a handle was built from."""
    texture, sampler = None, -1
    for off in offsets:
        if TEXTURE_WORDS <= off < SAMPLER_WORDS and (off - TEXTURE_WORDS) % 8 == 0 and texture is None:
            texture = (off - TEXTURE_WORDS) // 8
        elif SAMPLER_WORDS <= off < WORDS_END and (off - SAMPLER_WORDS) % 8 == 0 and sampler == -1:
            sampler = (off - SAMPLER_WORDS) // 8
        else:
            raise Unsupported('texture handle from driver block words %s' % ', '.join('0x%x' % o for o in sorted(offsets)))
    if texture is None:
        raise Unsupported('texture handle without a texture word')
    return texture, sampler


def sampler_name(e, texture, sampler, kind):
    key = (texture, sampler, kind)
    if key not in e.textures:
        name = '%s_t%d_%s' % (e.prefix, texture, 'n' if sampler < 0 else sampler)
        if any(k[:2] == key[:2] for k in e.textures):
            name += '_' + kind
        e.textures[key] = name
    return e.textures[key]


def handle_of(e, i, reg):
    offsets = e.handles_before.get(reg)
    if not offsets:
        raise Unsupported('texture handle in r%d is not built from the driver block right before: %s' % (reg, i.text))
    return slots_of(offsets)


def kind_of(i, shadow=False):
    types = [f for f in i.flags if f in COORDS]
    if len(types) != 1:
        raise Unsupported(i.text)
    kind = {'t1d': '1d', 't2d': '2d', 't3d': '3d', 'tcube': 'cube'}[types[0]]
    if i.has('array'):
        if kind not in ('2d', 'cube'):
            raise Unsupported(i.text)
        kind += 'array'
    if shadow:
        if kind not in ('2d', '2darray', 'cube'):
            raise Unsupported(i.text)
        kind += 'shadow'
    return kind, COORDS[types[0]]


def store_masked(e, d, mask, name, call):
    out = ['{ uvec4 t_ = TW_%s(%s);' % (name, call)]
    at = d.n if d.kind == 'r' else 255
    for c in range(4):
        if mask >> c & 1:
            out += e.set_reg_at(at, 't_.%s' % 'xyzw'[c])
            at += 1 if at < 255 else 0
    return out + ['}']


def op_tex(e, i):
    if not i.has('b'):
        raise Unsupported('texture by index: ' + i.text)
    d, coord, param = i.ops[:3]
    mask = i.ops[-1].value
    modes = [f for f in i.flags if f in ('lz', 'lb', 'll', 'lba', 'lla')]
    mode = modes[0] if modes else None
    if mode in ('lba', 'lla') or i.has('aoffi') or i.has('ndv'):
        raise Unsupported(i.text)
    shadow = i.has('dc')
    kind, count = kind_of(i, shadow)
    if kind == '1d':
        raise Unsupported('filtered 1D texture: ' + i.text)
    texture, sampler = handle_of(e, i, param.n)
    name = sampler_name(e, texture, sampler, kind)
    at = param.n + 1
    level = None
    if mode in ('lb', 'll'):
        level = 'F(%s)' % e.reg(at)
        at += 1
    reference = None
    if shadow:
        reference = 'F(%s)' % e.reg(at)
    first = coord.n + (1 if i.has('array') else 0)
    parts = ['F(%s)' % e.reg(first + c) for c in range(count)]
    if i.has('array'):
        parts.append('float(int(%s))' % e.reg(coord.n))
    if shadow:
        parts.append(reference)
    where = 'vec%d(%s)' % (len(parts), ', '.join(parts))
    if shadow:
        if mode == 'lz' and kind == '2dshadow':
            call = 'textureLod(%s, %s, 0.0)' % (name, where)
        elif mode == 'lz':
            zero = 'vec2(0.0)' if kind == '2darrayshadow' else 'vec3(0.0)'
            call = 'textureGrad(%s, %s, %s, %s)' % (name, where, zero, zero)
        elif mode == 'lb' and kind == '2dshadow':
            call = 'texture(%s, %s, %s)' % (name, where, level)
        elif mode is None:
            call = 'texture(%s, %s)' % (name, where)
        else:
            raise Unsupported(i.text)
        call = 'vec4(vec3(%s), 1.0)' % call
    elif mode is None:
        call = 'texture(%s, %s)' % (name, where)
    elif mode == 'lb':
        call = 'texture(%s, %s, %s)' % (name, where, level)
    else:
        call = 'textureLod(%s, %s, %s)' % (name, where, '0.0' if mode == 'lz' else level)
    return store_masked(e, d, mask, name, call)


def op_txd(e, i):
    if not i.has('b') or i.has('aoffi'):
        raise Unsupported(i.text)
    d, base, derivatives = i.ops[:3]
    mask = i.ops[-1].value
    kind, count = kind_of(i)
    if kind not in ('2d', '2darray'):
        raise Unsupported(i.text)
    texture, sampler = handle_of(e, i, base.n)
    name = sampler_name(e, texture, sampler, kind)
    parts = ['F(%s)' % e.reg(base.n + 1 + c) for c in range(count)]
    if i.has('array'):
        parts.append('float(int(%s & 0xffffu))' % e.reg(base.n + 1 + count))
    dx = ', '.join('F(%s)' % e.reg(derivatives.n + 2 * c) for c in range(count))
    dy = ', '.join('F(%s)' % e.reg(derivatives.n + 2 * c + 1) for c in range(count))
    call = 'textureGrad(%s, vec%d(%s), vec2(%s), vec2(%s))' % (name, len(parts), ', '.join(parts), dx, dy)
    return store_masked(e, d, mask, name, call)


def op_tlds(e, i):
    second, first, coord, extra, index = i.ops[:5]
    letters = [f for f in i.flags if f and set(f) <= set('rgba')]
    if len(letters) != 1 or not i.has('lz') or i.has('f16'):
        raise Unsupported(i.text)
    off = index.value * 4
    if not (TEXTURE_WORDS <= off < SAMPLER_WORDS) or (off - TEXTURE_WORDS) % 8:
        raise Unsupported('texture by index 0x%x: %s' % (index.value, i.text))
    kind, count = kind_of(i)
    name = sampler_name(e, (off - TEXTURE_WORDS) // 8, -1, kind)
    x = 'int(%s)' % e.reg(coord.n)
    if kind == '1d':
        if i.has('aoffi'):
            raise Unsupported(i.text)
        call = 'TF_%s(%s, 0)' % (name, x)
    elif kind == '2d' and i.has('aoffi'):
        o = e.reg(extra.n)
        call = 'texelFetch(%s, ivec2(%s, int(%s)) + ivec2(bitfieldExtract(int(%s), 0, 4), bitfieldExtract(int(%s), 4, 4)), 0)' % (
            name, x, e.reg(coord.n + 1), o, o)
    elif kind == '2d':
        call = 'texelFetch(%s, ivec2(%s, int(%s)), 0)' % (name, x, e.reg(extra.n))
    elif kind == '3d':
        call = 'texelFetch(%s, ivec3(%s, int(%s), int(%s)), 0)' % (name, x, e.reg(coord.n + 1), e.reg(extra.n))
    else:
        raise Unsupported(i.text)
    out = ['{ uvec4 t_ = TW_%s(%s);' % (name, call)]
    targets = []
    for dst in (first, second):
        if dst.kind == 'r':
            targets += [dst.n, dst.n + 1]
        else:
            targets += [255, 255]
    for n, letter in enumerate(letters[0]):
        out += e.set_reg_at(targets[n], 't_.%s' % 'xyzw'['rgba'.index(letter)])
    return out + ['}']


def op_tld4(e, i):
    """Four neighbouring texels' one component, in the order textureGather gives them."""
    letters = [f for f in i.flags if f in ('r', 'g', 'a')]
    if not i.has('b') or i.has('aoffi') or i.has('ptp') or i.has('dc') or i.has('array') or len(i.ops) < 5:
        raise Unsupported(i.text)
    # "b" is both the blue component and the bound-handle form; the form is always there, so two mean blue.
    component = 'rga'.index(letters[0]) if letters else 2
    if letters and component == 2:
        component = 3
    if not letters and i.flags.count('b') != 2:
        raise Unsupported(i.text)
    d, coord, param = i.ops[:3]
    kind, count = kind_of(i)
    if kind != '2d':
        raise Unsupported(i.text)
    texture, sampler = handle_of(e, i, param.n)
    name = sampler_name(e, texture, sampler, kind)
    call = 'textureGather(%s, vec2(F(%s), F(%s)), %d)' % (name, e.reg(coord.n), e.reg(coord.n + 1), component)
    return store_masked(e, d, i.ops[-1].value, name, call)


def op_txq(e, i):
    """Size of a texture named by its place in the driver block, one register per component the mask asks
    for: width, height, (depth: not done), level count. The shape is not in the instruction: the shader's
    other uses of the same texture say it, and a texture only ever measured is taken as 2D. GLES has no
    textureQueryLevels, so the level count is the uniform mipcount_<sampler> the runtime sets (see
    declarations); it is never worked out from the size."""
    if i.has('b') or not i.has('dimension') or len(i.ops) != 4 or i.ops[-1].value & ~0xb or not i.ops[-1].value:
        raise Unsupported(i.text)
    d, level, index, mask = i.ops
    off = index.value * 4
    if not (TEXTURE_WORDS <= off < SAMPLER_WORDS) or (off - TEXTURE_WORDS) % 8:
        raise Unsupported('texture by index 0x%x: %s' % (index.value, i.text))
    texture = (off - TEXTURE_WORDS) // 8
    values = []
    if mask.value & 3:
        name = sampler_name(e, texture, -1, '2d')
        values += ['uint(t_.%s)' % 'xy'[c] for c in range(2) if mask.value >> c & 1]
    if mask.value & 8:
        e.mipcounts.add(texture)
        values.append('uint(MIPCOUNT_T%d)' % texture)
    out = ['{ ivec2 t_ = textureSize(%s, int(%s));' % (name, e.reg(level.n))] if mask.value & 3 else ['{']
    at = d.n if d.kind == 'r' else 255
    for v in values:
        out += e.set_reg_at(at, v)
        at += 1 if at < 255 else 0
    return out + ['}']


def mipcount_names(e):
    """For each texture slot whose level count is read, the sampler whose mipcount_ uniform holds it: one the
    shader samples or fetches the slot through, so the runtime looks the texture up as that kind; a slot only
    measured has its 2D one, as op_txq takes it."""
    names = {}
    for texture in sorted(e.mipcounts):
        keys = sorted(k for k in e.textures if k[0] == texture)
        if not keys:
            keys = [(texture, -1, '2d')]
            sampler_name(e, texture, -1, '2d')
        used = [k for k in keys if k != (texture, -1, '2d')]
        names[texture] = e.textures[(used or keys)[0]]
    return names


def declarations(e):
    """Metadata lines and GLSL declarations of the samplers used.

    A sampler whose texture's level count a txq reads also has `uniform highp int mipcount_<sampler>;`: the
    runtime finds that exact text and sets it to the level count of the texture it binds to the sampler."""
    meta, text = [], []
    mipcounts = mipcount_names(e)
    for (texture, sampler, kind), name in sorted(e.textures.items()):
        meta.append('//! tex %s %s %d %d' % (name, kind, texture, sampler))
        text.append('#ifndef ST_%s' % name)
        text.append('#define ST_%s %s' % (name, SAMPLER_TYPES[kind]))
        text.append('#define TW_%s(v) floatBitsToUint(v)' % name)
        if kind == '1d':  # a row of a 2D texture unless the runtime says it is a buffer texture
            text.append('#define TF_%s(i, lod) texelFetch(%s, ivec2(i, 0), lod)' % (name, name))
        text.append('#endif')
        text.append('uniform highp ST_%s %s;' % (name, name))
        if mipcounts.get(texture) == name:
            text.append('uniform highp int mipcount_%s;' % name)
            text.append('#define MIPCOUNT_T%d mipcount_%s' % (texture, name))
    return meta, text
