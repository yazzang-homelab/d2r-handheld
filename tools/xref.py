#!/usr/bin/env python3
"""xref.py <image> <string-or-0xaddr>... : where the unpacked module image refers to an address.

For a string argument every occurrence of it as a NUL-terminated string is located first. Reports
ADRP+ADD/LDR pairs and ADR in the text segment that compute the address, and 8-byte data words that hold it
(image-relative, as the unpacked image stores them before relocation).
"""
import struct, sys, mmap

def main():
    path, wants = sys.argv[1], sys.argv[2:]
    data = open(path, 'rb').read()
    text_end = len(data)
    targets = {}
    for w in wants:
        if w.startswith('0x'):
            targets[int(w, 16)] = w
            continue
        needle = w.encode() + b'\0'
        at = data.find(needle)
        while at >= 0:
            if at == 0 or data[at - 1] == 0:
                targets[at] = w
            at = data.find(needle, at + 1)
    if not targets:
        print('no such address or string')
        return 1
    for t, name in sorted(targets.items()):
        print(f'target {t:#x} {name!r}')
    # Code: scan every word for ADRP, remember per register, match a following ADD/LDR within 8 instructions.
    words = struct.unpack_from(f'<{len(data) // 4}I', data)
    pages = {t & ~0xfff for t in targets}
    for i, w in enumerate(words):
        if w & 0x9f000000 == 0x90000000:  # ADRP
            rd = w & 31
            imm = ((w >> 5) & 0x7ffff) << 2 | ((w >> 29) & 3)
            if imm & (1 << 20): imm -= 1 << 21
            page = ((i * 4) & ~0xfff) + (imm << 12)
            if page not in pages: continue
            for j in range(i + 1, min(i + 9, len(words))):
                x = words[j]
                if x & 0xffc00000 == 0x91000000 and (x >> 5) & 31 == rd:  # ADD imm
                    addr = page + ((x >> 10) & 0xfff)
                    if addr in targets: print(f'  code {j * 4:#x} adrp@{i * 4:#x} -> {addr:#x} {targets[addr]!r}')
                    break
                if x & 0xffc00000 == 0xf9400000 and (x >> 5) & 31 == rd:  # LDR x, [xn, #imm]
                    addr = page + ((x >> 10) & 0xfff) * 8
                    if addr in targets: print(f'  code {j * 4:#x} adrp@{i * 4:#x} ldr [{addr:#x}] {targets[addr]!r}')
                    break
        elif w & 0x9f000000 == 0x10000000:  # ADR
            imm = ((w >> 5) & 0x7ffff) << 2 | ((w >> 29) & 3)
            if imm & (1 << 20): imm -= 1 << 21
            addr = i * 4 + imm
            if addr in targets: print(f'  code {i * 4:#x} adr -> {addr:#x} {targets[addr]!r}')
    for off in range(0, len(data) - 7, 8):
        v = struct.unpack_from('<Q', data, off)[0]
        if v in targets: print(f'  data {off:#x} holds {v:#x} {targets[v]!r}')
    return 0

if __name__ == '__main__':
    sys.exit(main())
