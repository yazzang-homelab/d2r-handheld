#!/usr/bin/env python3
"""memref.py <image> <0xaddr>...: the loads and stores of the text that address a global directly (ADRP, then
within a few instructions a load, store or ADD through the same register). Addresses are file offsets of the
unpacked image; each line names the access."""
import struct, sys

def main():
    d = open(sys.argv[1], 'rb').read()
    text_size = struct.unpack_from('<I', d, 12)[0]
    n = (0x1000 + text_size) // 4
    words = struct.unpack_from(f'<{n}I', d)
    wants = {int(a, 16) for a in sys.argv[2:]}
    pages = {a & ~0xfff for a in wants}
    for i, w in enumerate(words):
        if (w & 0x9f000000) != 0x90000000: continue
        imm = ((w >> 5) & 0x7ffff) << 2 | (w >> 29) & 3
        if imm & 0x100000: imm -= 0x200000
        page = ((i * 4) & ~0xfff) + (imm << 12)
        if page not in pages: continue
        reg = w & 31
        for j in range(i + 1, min(i + 12, n)):
            x = words[j]
            if (x & 0x9f00001f) == (0x90000000 | reg): break # the register is loaded again
            if (x & 0x3b000000) == 0x39000000 and ((x >> 5) & 31) == reg: # load/store, unsigned offset
                size = x >> 30
                if (x >> 26) & 1: size = 4 if (x >> 23) & 1 and size == 0 else size
                target = page + (((x >> 10) & 0xfff) << size)
                if target in wants: print(f'{target:#x} {"load" if (x >> 22) & 3 else "store"}{8 << size if size < 4 else 128} at {j * 4:#x}')
            elif (x & 0x7f800000) == 0x11000000 and ((x >> 5) & 31) == reg: # add immediate
                target = page + ((x >> 10) & 0xfff)
                if target in wants: print(f'{target:#x} address at {j * 4:#x}')
                if (x & 31) == reg: break
            elif (x & 0xfc000000) in (0x94000000, 0x14000000) or x == 0xd65f03c0: break

if __name__ == '__main__':
    main()
