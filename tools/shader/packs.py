#!/usr/bin/env python3
"""Takes every compiled shader out of the game's shader packs, in the form --dump-shaders writes them.

    packs.py PACK_DIR RAW_DIR

PACK_DIR holds the *.bin files of data:data/hd/shaders (tools/casc.py extracts them). A pack is one shader in all the
variants the game was built with; each variant is a 'BTCD' record: 0x38 bytes of header with the sizes of the two
parts at 0x28 (control) and 0x30 (code), then the machine code and the compiler's control section (magic 0x98761234).
RAW_DIR receives <id>.code and <id>.control for each different shader, where <id> is the name the runtime looks a
translated shader up by (FNV-1a of the code, as runtime/nvnobj.c computes it), and index.tsv, which says for each id
the packs and variant numbers it came from.
"""
import os
import struct
import sys

RECORD = b'BTCDBTCD'
CONTROL_MAGIC = 0x98761234
WHOLE_SIZE_FIELD, CODE_SIZE_FIELD = 0x704, 0x700


def fnv1a(data):
    value = 0xcbf29ce484222325
    for byte in data:
        value = ((value ^ byte) * 0x100000001b3) & 0xffffffffffffffff
    return value


def variants(pack, name):
    at = pack.find(RECORD)
    while at >= 0:
        control_size, _blob, code_size = struct.unpack_from('<3I', pack, at + 0x28)
        code = pack[at + 0x38:at + 0x38 + code_size]
        control = pack[at + 0x38 + code_size:at + 0x38 + code_size + control_size]
        if len(control) != control_size or control_size < WHOLE_SIZE_FIELD + 4 or struct.unpack_from('<I', control)[0] != CONTROL_MAGIC:
            raise SystemExit(f'{name}: record at {at:#x} is not code followed by a control section')
        whole = max(struct.unpack_from('<I', control, WHOLE_SIZE_FIELD)[0], struct.unpack_from('<I', control, CODE_SIZE_FIELD)[0])
        if whole == 0 or whole > code_size:
            raise SystemExit(f'{name}: record at {at:#x} has {code_size:#x} bytes of code, its control section says {whole:#x}')
        yield code[:whole], control
        at = pack.find(RECORD, at + 0x38 + code_size + control_size)


def main(argv):
    if len(argv) != 3:
        sys.stderr.write(__doc__)
        return 2
    os.makedirs(argv[2], exist_ok=True)
    sources = {}
    count = 0
    for name in sorted(os.listdir(argv[1])):
        if not name.endswith('.bin'):
            continue
        with open(os.path.join(argv[1], name), 'rb') as f:
            pack = f.read()
        for number, (code, control) in enumerate(variants(pack, name)):
            count += 1
            shader = '%016x' % fnv1a(code)
            if shader not in sources:
                with open(os.path.join(argv[2], shader + '.code'), 'wb') as f:
                    f.write(code)
                with open(os.path.join(argv[2], shader + '.control'), 'wb') as f:
                    f.write(control)
            sources.setdefault(shader, []).append('%s:%d' % (name[:-4], number))
    with open(os.path.join(argv[2], 'index.tsv'), 'w') as f:
        for shader in sorted(sources):
            f.write('%s\t%s\n' % (shader, ' '.join(sources[shader])))
    print('%d variants, %d different shaders' % (count, len(sources)))
    return 0


if __name__ == '__main__':
    sys.exit(main(sys.argv))
