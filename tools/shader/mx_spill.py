#!/usr/bin/env python3
"""Spill sampler bindings of fragment shaders that sample more than 16 textures.

    mx_spill.py INPUT_DIR OUTPUT_DIR

Every *.glsl file of INPUT_DIR is written to OUTPUT_DIR. A fragment shader with more than 16 '//! tex' entries has
just enough of them moved off sampler units, taken in this order:

    fs_t8_n   buffer texture  -> std430 readonly vec4[] SSBO at binding 16, indexed where TF_ was fetched
    fs_t45_1  3d              -> rgba16f image3D
    fs_t47_1  3d              -> rgba16f image3D
    fs_t46_4  3d              -> rgba16f image3D
    fs_t48_4  3d              -> rgba16f image3D
    fs_t16_1  2d              -> rgba8 image2D

Images take bindings 0, 1, ... in that order. Each of their reads must be 'textureLod(name, vecN(...), 0.0)'; it becomes
a highp helper that filters linearly at level 0 from 8 (3D) or 4 (2D) imageLoad taps, clamping to the edge, except a
sampler 4 texture whose taps outside the image read zero (its border). A '//! spill <name> <binding>' line follows the
original '//! tex' lines for each spilled entry (binding 16 for the SSBO). Any read of a spilled texture in another
shape, or a shader still over budget after every candidate is spilled, is an error: nothing is written then.
"""
import os
import re
import sys

BUDGET = 16
SSBO_BINDING = 16
IMAGE_BINDINGS = 5
# name, '//! tex' kind, what it becomes
ORDER = [('fs_t8_n', '1d', 'buffer'), ('fs_t45_1', '3d', 'image3D'), ('fs_t47_1', '3d', 'image3D'),
         ('fs_t46_4', '3d', 'image3D'), ('fs_t48_4', '3d', 'image3D'), ('fs_t16_1', '2d', 'image2D')]
SAMPLER_TYPES = {'1d': 'sampler2D', '2d': 'sampler2D', '3d': 'sampler3D'}


class SpillError(Exception):
    pass


def declaration(name, kind):
    """The lines the translator declares a float sampler with."""
    lines = ['#ifndef ST_%s' % name, '#define ST_%s %s' % (name, SAMPLER_TYPES[kind]),
             '#define TW_%s(v) floatBitsToUint(v)' % name]
    if kind == '1d':
        lines.append('#define TF_%s(i, lod) texelFetch(%s, ivec2(i, 0), lod)' % (name, name))
    lines += ['#endif', 'uniform highp ST_%s %s;' % (name, name)]
    return lines


def closing(text, open_at):
    """Index of the ')' matching the '(' at open_at."""
    depth = 0
    for i in range(open_at, len(text)):
        if text[i] == '(':
            depth += 1
        elif text[i] == ')':
            depth -= 1
            if depth == 0:
                return i
    raise SpillError('unbalanced parentheses at offset %d' % open_at)


def split_args(text):
    """Top-level comma-separated arguments of a call's argument text."""
    args, depth, start = [], 0, 0
    for i, c in enumerate(text):
        if c == '(':
            depth += 1
        elif c == ')':
            depth -= 1
        elif c == ',' and depth == 0:
            args.append(text[start:i].strip())
            start = i + 1
    args.append(text[start:].strip())
    return args


def image_helper(name, dims, binding, border):
    fmt, itype, vtype, ivtype = ('rgba16f', 'image3D', 'vec3', 'ivec3') if dims == 3 else ('rgba8', 'image2D', 'vec2', 'ivec2')
    img = '%s_img' % name
    out = ['layout(binding = %d, %s) readonly uniform highp %s %s;' % (binding, fmt, itype, img),
           '#define TW_%s(v) floatBitsToUint(v)' % name]
    if border:
        out.append('highp vec4 %s_tap(%s c, %s size) { return any(lessThan(c, %s(0))) || any(greaterThanEqual(c, size)) '
                   '? vec4(0.0) : imageLoad(%s, c); }' % (name, ivtype, ivtype, ivtype, img))
    else:
        out.append('highp vec4 %s_tap(%s c, %s size) { return imageLoad(%s, clamp(c, %s(0), size - 1)); }'
                   % (name, ivtype, ivtype, img, ivtype))
    body = ['highp vec4 %s_lod0(highp %s uv) {' % (name, vtype),
            '\t%s size = imageSize(%s);' % (ivtype, img),
            '\thighp %s p = uv * %s(size) - 0.5;' % (vtype, vtype),
            '\thighp %s b = floor(p);' % vtype,
            '\thighp %s f = p - b;' % vtype,
            '\t%s c = %s(b);' % (ivtype, ivtype)]

    def tap(dx, dy, dz=None):
        off = '%s(%d, %d)' % (ivtype, dx, dy) if dims == 2 else '%s(%d, %d, %d)' % (ivtype, dx, dy, dz)
        return '%s_tap(c + %s, size)' % (name, off)

    if dims == 2:
        body += ['\thighp vec4 y0 = mix(%s, %s, f.x);' % (tap(0, 0), tap(1, 0)),
                 '\thighp vec4 y1 = mix(%s, %s, f.x);' % (tap(0, 1), tap(1, 1)),
                 '\treturn mix(y0, y1, f.y);']
    else:
        body += ['\thighp vec4 y00 = mix(%s, %s, f.x);' % (tap(0, 0, 0), tap(1, 0, 0)),
                 '\thighp vec4 y10 = mix(%s, %s, f.x);' % (tap(0, 1, 0), tap(1, 1, 0)),
                 '\thighp vec4 y01 = mix(%s, %s, f.x);' % (tap(0, 0, 1), tap(1, 0, 1)),
                 '\thighp vec4 y11 = mix(%s, %s, f.x);' % (tap(0, 1, 1), tap(1, 1, 1)),
                 '\treturn mix(mix(y00, y10, f.y), mix(y01, y11, f.y), f.z);']
    body.append('}')
    return out + body


def rewrite_reads(body, name, mode, dims):
    """Replace every read of name in body; any other mention of it is an error."""
    token = re.compile(r'\b(?:T[WF]_|ST_)?%s\b' % re.escape(name))
    head = 'TW_%s(' % name
    out, pos, reads = [], 0, 0
    while True:
        m = token.search(body, pos)
        if not m:
            break
        start = m.start()
        if not body.startswith(head, start):
            raise SpillError('%s: read of an unexpected shape near %r' % (name, body[max(0, start - 40):start + 60]))
        open_at = start + len(head) - 1
        close = closing(body, open_at)
        inner = body[open_at + 1:close]
        if mode == 'buffer':
            prefix = 'TF_%s(' % name
            if not inner.startswith(prefix) or closing(inner, len(prefix) - 1) != len(inner) - 1:
                raise SpillError('%s: unmatched buffer read %r' % (name, body[start:close + 1]))
            args = split_args(inner[len(prefix):-1])
            if len(args) != 2 or args[1] != '0' or not args[0]:
                raise SpillError('%s: buffer read needs (index, 0): %r' % (name, body[start:close + 1]))
            new = '%s%s_d[%s])' % (head, name, args[0])
        else:
            prefix = 'textureLod('
            if not inner.startswith(prefix) or closing(inner, len(prefix) - 1) != len(inner) - 1:
                raise SpillError('%s: unmatched image read %r' % (name, body[start:close + 1]))
            args = split_args(inner[len(prefix):-1])
            ctor = 'vec%d(' % dims
            if len(args) != 3 or args[0] != name or args[2] != '0.0':
                raise SpillError('%s: image read needs textureLod(%s, coord, 0.0): %r' % (name, name, body[start:close + 1]))
            coord = args[1]
            if not coord.startswith(ctor) or closing(coord, len(ctor) - 1) != len(coord) - 1 \
                    or len(split_args(coord[len(ctor):-1])) != dims:
                raise SpillError('%s: coordinate is not a %s: %r' % (name, ctor[:-1], body[start:close + 1]))
            new = '%s%s_lod0(%s))' % (head, name, coord)
        out.append(body[pos:start])
        out.append(new)
        pos = close + 1
        reads += 1
    out.append(body[pos:])
    if reads == 0:
        raise SpillError('%s: declared but never read' % name)
    return ''.join(out)


def spill(path, text):
    """The transformed text of one shader file (unchanged when it is not over budget)."""
    lines = text.split('\n')
    try:
        version = next(i for i, l in enumerate(lines) if l.startswith('#version'))
    except StopIteration:
        raise SpillError('no #version line')
    meta = lines[:version]
    if '//! stage fragment' not in meta:
        return text
    tex = {}
    last_tex = -1
    for i, l in enumerate(meta):
        if l.startswith('//! tex '):
            f = l.split()
            if len(f) != 6:
                raise SpillError('malformed %r' % l)
            tex[f[2]] = (f[3], int(f[4]), int(f[5]))
            last_tex = i
        elif l.startswith('//! spill '):
            raise SpillError('already has spill entries')
    if len(tex) <= BUDGET:
        return text
    need = len(tex) - BUDGET
    chosen = [entry for entry in ORDER if entry[0] in tex][:need]
    if len(chosen) < need:
        raise SpillError('%d textures, only %d spillable: over budget' % (len(tex), len(chosen)))
    body = '\n'.join(lines[version:])
    if re.search(r'binding\s*=\s*%d\b' % SSBO_BINDING, body) or re.search(r'\bimage[23]D\b|\bimageLoad\b', body) \
            or any(l.startswith('//! image ') for l in meta):
        raise SpillError('binding 16 or images already in use')
    spill_meta, binding = [], 0
    for name, kind, mode in chosen:
        have_kind, _, sampler = tex[name]
        if have_kind != kind:
            raise SpillError('%s: kind %s, expected %s' % (name, have_kind, kind))
        if mode == 'buffer' and sampler != -1:
            raise SpillError('%s: a buffer texture with a sampler' % name)
        decl = '\n'.join(declaration(name, kind)) + '\n'
        if body.count(decl) != 1:
            raise SpillError('%s: declaration not found in the expected form' % name)
        if mode == 'buffer':
            new_decl = ['layout(std430, binding = %d) readonly buffer %s_sb { vec4 %s_d[]; };' % (SSBO_BINDING, name, name),
                        '#define TW_%s(v) floatBitsToUint(v)' % name]
            slot, dims = SSBO_BINDING, 1
        else:
            if binding == IMAGE_BINDINGS:
                raise SpillError('more than %d images' % IMAGE_BINDINGS)
            dims = 3 if mode == 'image3D' else 2
            new_decl = image_helper(name, dims, binding, sampler == 4)
            slot = binding
            binding += 1
        before, after = body.split(decl)
        after = rewrite_reads(after, name, mode, dims)
        if re.search(r'\b(?:T[WF]_|ST_)?%s\b' % re.escape(name), before):
            raise SpillError('%s: mentioned before its declaration' % name)
        body = before + '\n'.join(new_decl) + '\n' + after
        spill_meta.append('//! spill %s %d' % (name, slot))
    meta = meta[:last_tex + 1] + spill_meta + meta[last_tex + 1:]
    return '\n'.join(meta) + '\n' + body


def main(argv):
    if len(argv) != 3:
        sys.stderr.write('usage: %s INPUT_DIR OUTPUT_DIR\n' % argv[0])
        return 2
    src, dst = argv[1], argv[2]
    if not os.path.isdir(src):
        sys.stderr.write('%s: not a directory\n' % src)
        return 2
    if os.path.realpath(src) == os.path.realpath(dst):
        sys.stderr.write('output directory must differ from the input directory\n')
        return 2
    results, errors, spilled = {}, [], 0
    for fname in sorted(os.listdir(src)):
        if not fname.endswith('.glsl'):
            continue
        with open(os.path.join(src, fname), encoding='utf-8') as fh:
            text = fh.read()
        try:
            out = spill(fname, text)
        except SpillError as exc:
            errors.append('%s: %s' % (fname, exc))
            continue
        spilled += out != text
        results[fname] = out
    if errors:
        for e in errors:
            sys.stderr.write('mx_spill: %s\n' % e)
        sys.stderr.write('mx_spill: %d failure(s); nothing written\n' % len(errors))
        return 1
    os.makedirs(dst, exist_ok=True)
    for fname, out in results.items():
        with open(os.path.join(dst, fname), 'w', encoding='utf-8') as fh:
            fh.write(out)
    print('mx_spill: %d shaders, %d spilled' % (len(results), spilled))
    return 0


if __name__ == '__main__':
    sys.exit(main(sys.argv))
