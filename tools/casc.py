#!/usr/bin/env python3
"""casc.py: reads files out of the game's static CASC container (romfs/data) by their manifest entry.

  casc.py ROMFS list [GLOB]            path, size and encoding of every matching file
  casc.py ROMFS extract GLOB OUT-DIR   writes the matching files below OUT-DIR (without the "data:" prefix)

build_manifest.psv names every file: FileId|KeyLayout|Chunk|Archive|CKey|CSize|EKey|ESize|Encoding|Path|Flags.
The file's bytes are ESize bytes of data/<Chunk>-<Archive>.data at the offset in the low 40 bits of EKey,
stored as Encoding says: "n" as they are, "z" one zlib stream, "b:{...}" in BLTE blocks.
"""
import fnmatch
import hashlib
import os
import struct
import sys
import zlib


def entries(romfs):
    with open(os.path.join(romfs, 'data', 'build_manifest.psv'), encoding='utf-8', errors='surrogateescape') as lines:
        for line in lines:
            if line.startswith('#') or line.startswith('FileId!'):
                continue
            fields = line.rstrip('\n').split('|')
            if len(fields) != 11:
                raise SystemExit(f'unexpected manifest line: {line[:80]!r}')
            yield {
                'path': fields[0], 'chunk': int(fields[2]), 'archive': int(fields[3]), 'ckey': fields[4],
                'size': int(fields[5]), 'offset': int(fields[6][-10:], 16), 'stored': int(fields[7]), 'encoding': fields[8],
            }


def blte(data, path):
    if data[:4] != b'BLTE':
        raise SystemExit(f'{path}: block-encoded file does not start with BLTE')
    header_size, = struct.unpack_from('>I', data, 4)
    if header_size == 0:
        return frame(data[8:], path)
    flags, count = data[8], int.from_bytes(data[9:12], 'big')
    if flags != 0xf:
        raise SystemExit(f'{path}: unknown BLTE table format {flags:#x}')
    out, at = [], header_size
    for i in range(count):
        stored, _plain = struct.unpack_from('>II', data, 12 + i * 24)
        out.append(frame(data[at:at + stored], path))
        at += stored
    return b''.join(out)


def frame(data, path):
    kind = data[:1]
    if kind == b'N':
        return data[1:]
    if kind == b'Z':
        return zlib.decompress(data[1:])
    raise SystemExit(f'{path}: unknown BLTE frame {kind!r}')


def read(romfs, entry):
    archive = os.path.join(romfs, 'data', f"{entry['chunk']:02d}-{entry['archive']:08d}.data")
    with open(archive, 'rb') as f:
        f.seek(entry['offset'])
        stored = f.read(entry['stored'])
    if len(stored) != entry['stored']:
        raise SystemExit(f"{entry['path']}: {archive} ends inside the file")
    encoding = entry['encoding']
    if encoding == 'n':
        data = stored
    elif encoding == 'z':
        data = zlib.decompress(stored)
    elif encoding.startswith('b:'):
        data = blte(stored, entry['path'])
    else:
        raise SystemExit(f"{entry['path']}: unknown encoding {encoding}")
    if len(data) != entry['size'] or hashlib.md5(data).hexdigest() != entry['ckey']:
        raise SystemExit(f"{entry['path']}: contents do not match the manifest")
    return data


def main(argv):
    if len(argv) < 3 or argv[2] not in ('list', 'extract') or (argv[2] == 'extract' and len(argv) != 5):
        raise SystemExit(__doc__)
    romfs, glob = argv[1], argv[3].lower() if len(argv) > 3 else '*'
    count = 0
    for entry in entries(romfs):
        if not fnmatch.fnmatchcase(entry['path'].lower(), glob):
            continue
        count += 1
        if argv[2] == 'list':
            print(entry['path'], entry['size'], entry['encoding'])
            continue
        out = os.path.join(argv[4], entry['path'].split(':', 1)[1])
        os.makedirs(os.path.dirname(out), exist_ok=True)
        with open(out, 'wb') as f:
            f.write(read(romfs, entry))
    print(f'{count} files', file=sys.stderr)


if __name__ == '__main__':
    main(sys.argv)
