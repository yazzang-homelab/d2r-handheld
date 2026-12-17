#!/usr/bin/env python3
"""callers.py <image> <0xoffset>...: for each offset, the start of the function holding it (the nearest
earlier instruction after a ret/br/b that sets up a frame) and every BL/B in the text that targets that start.
Offsets are file offsets of the unpacked image, as objdump -b binary shows them."""
import struct, sys

def main():
    data = open(sys.argv[1], 'rb').read()
    text_size = struct.unpack_from('<I', data, 12)[0] if data[:8] == b'BRKIMG01' else len(data)
    limit = min(len(data), 0x1000 + text_size) // 4
    words = struct.unpack_from(f'<{limit}I', data)
    for want in sys.argv[2:]:
        at = int(want, 16) // 4
        start = at
        while start > 0:
            w, prev = words[start], words[start - 1]
            frame = (w & 0xffc003ff) == 0xd10003ff or (w & 0xffc07fff) == 0xa9807bfd or (w & 0xffe07fff) == 0xa9a07bfd or (w & 0xffc003e0) == 0xa98003e0 & 0xffc003e0
            ended = prev == 0xd65f03c0 or (prev & 0xfc000000) == 0x14000000 or (prev & 0xfffffc1f) == 0xd61f0000 or prev == 0 or prev == 0xd503201f
            if ((w & 0xff0003ff) == 0xd10003ff or (w & 0xffc003e0) == 0xa98003e0 or (w & 0xffc003e0) == 0x6d8003e0 or (w & 0xffe003e0) == 0xa9a003e0) and ended: break
            start -= 1
        print(f'{want}: function at {start * 4:#x}')
        for i, w in enumerate(words):
            if (w & 0x7c000000) == 0x14000000:
                imm = w & 0x3ffffff
                if imm & (1 << 25): imm -= 1 << 26
                if i + imm == start: print(f'  {"bl" if w >> 31 else "b "} from {i * 4:#x}')
        target = start * 4
        for off in range(0x1000, len(data) - 7, 8):
            if struct.unpack_from('<Q', data, off)[0] == target - 0x1000: print(f'  pointer at {off:#x}')
    return 0

if __name__ == '__main__':
    sys.exit(main())
