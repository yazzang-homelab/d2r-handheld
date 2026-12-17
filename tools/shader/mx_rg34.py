"""Convert compact GLSL for Mali-G31's 16 KiB UBO limit and lack of vertex SSBOs."""
import re
import sys
from pathlib import Path

BLOCK = re.compile(r'layout\(std140\) uniform ((vs|fs|cs)_cb(\d+)) \{ uvec4 (\w+)\[4096\]; \};')


def convert(text):
    # G31 cannot link a 512-invocation group. Preserve the logical group coordinates
    # and run four independent slices per lane. This is not valid with shared state.
    if '//! local 8 8 8\n' in text:
        if re.search(r'\b(shared|barrier|memoryBarrier\w*|atomic\w*|imageAtomic\w*)\b', text):
            raise ValueError('dependent work group cannot be split')
        if set(re.findall(r'\bgl_\w+', text)) - {'gl_LocalInvocationID', 'gl_WorkGroupID'}:
            raise ValueError('unsupported compute coordinates')
        if 'local_size_z = 8)' not in text or text.count('void main() {') != 1:
            raise ValueError('unexpected compute declaration')
        text = text.replace('local_size_z = 8)', 'local_size_z = 2)')
        text = text.replace('gl_LocalInvocationID', 'lane').replace('void main() {', 'void slice_main(uvec3 lane) {')
        text += '\nvoid main() { for (uint z = 0u; z < 8u; z += 2u) slice_main(gl_LocalInvocationID + uvec3(0u, 0u, z)); }\n'
    # G31 exposes no vertex SSBOs. Each 1024-wide RGBA32UI row holds 4096 words.
    for slot in range(2):
        name = f'vs_sb{slot}'
        marker = f'//! ssbo {name} '
        if marker not in text:
            continue
        decl = f'layout(std430, binding = {slot}) readonly buffer vs_sbb{slot} {{ uint {name}[]; }};'
        if decl not in text or f'{name}[w]' not in text or text.count('//! tex ') > 14:
            raise ValueError(f'unsupported vertex storage access: {name}')
        text = text.replace(marker, f'//! rgtex {name} ')
        text = text.replace(decl, f'layout(binding = {14+slot}) uniform highp usampler2D {name};')
        text = text.replace(f'{name}[w]', f'texelFetch({name}, ivec2((w >> 2) & 1023u, w >> 12), 0)[w & 3u]')
    if '//! ssbo vs_' in text:
        raise ValueError('too many vertex storage blocks')
    for match in list(BLOCK.finditer(text)):
        block, stage, index, name = match.groups()
        marker = f'//! ubo {index} 65536'
        if marker not in text or int(index) >= 14:
            raise ValueError(block)
        if stage == 'vs':
            # Four contiguous ranges from one upload; no dynamic indexing of block arrays.
            declarations = [f'layout(std140, binding={28 + n}) uniform {block}_{n} {{ uvec4 {name}_{n}[1024]; }};' for n in range(4)]
            declarations += [f'uvec4 read_{name}(uint i) {{', 'uint lane = i & 1023u;']
            declarations += [f'if (i < {(n+1)*1024}u) return {name}_{n}[lane];' for n in range(3)]
            declarations.append(f'return {name}_3[lane]; }}')
            text = text.replace(match[0], '\n'.join(declarations))
            text = re.sub(rf'\b{name}\[([^\[\]]+)\]', rf'read_{name}(uint(\1))', text)
            if re.search(rf'\b{name}\[', text) or '//! rgubo ' in text:
                raise ValueError('unsupported vertex block layout')
        else:
            # std430 uvec4 arrays have exactly the std140 stride (16 bytes).
            text = text.replace(match[0], f'layout(std430, binding={20 + int(index)}) readonly buffer {block} {{ uvec4 {name}[4096]; }};')
        text = text.replace(marker, f'//! rgubo {index} 65536')
    if '//! ubo ' in text and re.search(r'//! ubo \d+ 65536', text):
        raise ValueError('unconverted large uniform block')
    return text


if __name__ == '__main__':
    args = [a for a in sys.argv[1:] if a != '--skip-unsupported']
    skip_unsup = '--skip-unsupported' in sys.argv[1:]
    source, target = map(Path, args)
    if source.resolve() == target.resolve():
        sys.exit('use a separate RG34 output directory')
    target.mkdir(parents=True, exist_ok=True)
    ok = skipped = 0
    for path in sorted(source.glob('*.glsl')):
        try:
            (target / path.name).write_text(convert(path.read_text()))
            ok += 1
        except ValueError as e:
            if not skip_unsup:
                raise
            skipped += 1
            print(f'SKIP {path.name}: {e}', file=sys.stderr)
    print(f'mx_rg34: converted={ok} skipped={skipped}')
