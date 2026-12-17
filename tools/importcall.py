#!/usr/bin/env python3
"""importcall.py <image> <text in a symbol's name>...: the call sites of imported functions, as file offsets
of the unpacked image (image offset + 0x1000). An import is reached through a stub that loads its slot."""
import struct, sys

def main():
    d = open(sys.argv[1], 'rb').read()
    base = 0x1000
    text_size = struct.unpack_from('<I', d, 12)[0]
    mod = struct.unpack_from('<I', d, base + 4)[0]
    dyn = base + mod + struct.unpack_from('<i', d, base + mod + 4)[0]
    tags = {}
    while True:
        tag, value = struct.unpack_from('<qQ', d, dyn)
        if tag == 0: break
        tags[tag] = value
        dyn += 16
    symtab, strtab = base + tags[6], base + tags[5]
    def name(index):
        at = strtab + struct.unpack_from('<I', d, symtab + 24 * index)[0]
        return d[at:d.index(b'\0', at)].decode()
    slots = {}
    for table, size in ((tags.get(23), tags.get(2, 0)), (tags.get(7), tags.get(8, 0))):
        if table is None: continue
        for at in range(base + table, base + table + size, 24):
            offset, info, _ = struct.unpack_from('<QQq', d, at)
            if info & 0xffffffff in (1025, 1026, 257): slots[offset] = name(info >> 32)
    words = struct.unpack_from(f'<{text_size // 4}I', d, base)
    stubs = {}
    for i in range(len(words) - 3):
        a, l, _, b = words[i:i + 4]
        if (a & 0x9f00001f) != 0x90000010 or (l & 0xffc003ff) != 0xf9400211 or b != 0xd61f0220: continue
        page = ((a >> 5) & 0x7ffff) << 2 | (a >> 29) & 3
        if page & 0x100000: page -= 0x200000
        slot = ((i * 4) & ~0xfff) + (page << 12) + ((l >> 10) & 0xfff) * 8
        if slot in slots: stubs[i * 4] = slots[slot]
    for want in sys.argv[2:]:
        for stub, symbol in stubs.items():
            if want not in symbol: continue
            sites = []
            for i, w in enumerate(words):
                if (w & 0x7c000000) != 0x14000000: continue
                rel = w & 0x3ffffff
                if rel & 0x2000000: rel -= 0x4000000
                if i * 4 + rel * 4 == stub: sites.append(i * 4 + base)
            print(symbol, 'stub', hex(stub + base), 'sites', ' '.join(hex(s) for s in sites))

if __name__ == '__main__':
    main()
