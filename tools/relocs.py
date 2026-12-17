#!/usr/bin/env python3
"""relocs.py <image> <0xoffset> [words]: the 8-byte words of the unpacked image from a file offset on, as the
loader leaves them: relative relocations applied (shown as file offsets, i.e. image offset + 0x1000)."""
import struct, sys

def load(path):
    d = open(path, 'rb').read()
    base = 0x1000
    mod = struct.unpack_from('<I', d, base + 4)[0]
    assert d[base + mod:base + mod + 4] == b'MOD0', 'no MOD0'
    dyn = base + mod + struct.unpack_from('<i', d, base + mod + 4)[0]
    tags = {}
    while True:
        tag, value = struct.unpack_from('<qQ', d, dyn)
        if tag == 0: break
        tags[tag] = value
        dyn += 16
    rela, size = tags.get(7), tags.get(8, 0)
    out = {}
    for at in range(base + rela, base + rela + size, 24):
        offset, info, addend = struct.unpack_from('<QQq', d, at)
        if info & 0xffffffff == 1027: out[offset + base] = addend + base
    return d, out

def main():
    d, rel = load(sys.argv[1])
    at = int(sys.argv[2], 16)
    for i in range(int(sys.argv[3]) if len(sys.argv) > 3 else 8):
        o = at + 8 * i
        print(f'{o:#x}: ' + (f'-> {rel[o]:#x}' if o in rel else f'{struct.unpack_from("<Q", d, o)[0]:#x}'))

if __name__ == '__main__':
    main()
