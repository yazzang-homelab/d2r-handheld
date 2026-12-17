#!/usr/bin/env python3
"""Takes the compiled shaders the program itself carries (not in the shader packs) out of its image.

    embedded.py MAIN_IMG RAW_DIR

Each is machine code followed by the compiler's control section (magic 0x98761234), as in a pack (packs.py).
RAW_DIR receives <id>.code and <id>.control in the form --dump-shaders writes them.
"""
import os
import struct
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from packs import CODE_SIZE_FIELD, CONTROL_MAGIC, WHOLE_SIZE_FIELD, fnv1a

CONTROL_SIZE_FIELD, CONTROL_SIZE_BASE = 0x14, 0x20


def main(argv):
    if len(argv) != 3:
        sys.stderr.write(__doc__)
        return 2
    with open(argv[1], 'rb') as f:
        image = f.read()
    os.makedirs(argv[2], exist_ok=True)
    magic = struct.pack('<I', CONTROL_MAGIC)
    found = set()
    at = image.find(magic)
    while at >= 0:
        if at + WHOLE_SIZE_FIELD + 4 <= len(image):
            control_size = struct.unpack_from('<I', image, at + CONTROL_SIZE_FIELD)[0] + CONTROL_SIZE_BASE
            whole = max(struct.unpack_from('<I', image, at + WHOLE_SIZE_FIELD)[0], struct.unpack_from('<I', image, at + CODE_SIZE_FIELD)[0])
            if 0 < whole <= at and control_size <= 1 << 20:
                code = image[at - whole:at]
                shader = '%016x' % fnv1a(code)
                if shader not in found:
                    found.add(shader)
                    with open(os.path.join(argv[2], shader + '.code'), 'wb') as f:
                        f.write(code)
                    with open(os.path.join(argv[2], shader + '.control'), 'wb') as f:
                        f.write(image[at:at + control_size])
        at = image.find(magic, at + 4)
    print('%d shaders' % len(found))
    return 0


if __name__ == '__main__':
    sys.exit(main(sys.argv))
