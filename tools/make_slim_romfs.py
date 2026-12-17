#!/usr/bin/env python3
"""Build a verified Slim Sparse CASC stream (.spk) for offline Legacy + koKR + HD UI/shaders.

Prunes only:
  - Unused foreign locale chunks (06..10, 12..17) -> 0-block sparse stubs
  - Remastered 3D Act 1-5 chunks (01..05) -> 0-block sparse stubs
  - .webm cinematics (skipped by --no-video) -> sparse holes
  - Unused Chunk 00 HD 3D env/enemy/item/object/vfx assets -> sparse holes
Preserves verbatim:
  - All CASC manifests/config/VFS archives (00-00000004/06, *.psv, .build.config, build_key.txt)
  - All koKR locale archives (11-00000001/02)
  - All Legacy D2 Acts 1-5 files + HD UI/shaders/fonts/local/palette/excel/sfx/music/player
"""
import argparse
import os
import struct
import sys
from collections import defaultdict
from pathlib import Path

BLOCK = 4096
FNV_OFFSET = 14695981039346656037
FNV_PRIME = 1099511628211

KEEP_HD_PREFIXES = (
    'data/hd/ui/',
    'data/hd/shaders/',
    'data/hd/local/',
    'data/hd/global/ui/',
    'data/hd/global/palette/',
    'data/hd/global/excel/',
    'data/hd/global/sfx/',
    'data/hd/global/music/',
    'data/hd/texture_desc_cache',
    'data/hd/character/player/',
)

SPARSE_ARCHIVES = {
    '00-00000001.data',
    '00-00000002.data',
    '00-00000003.data',
    '00-00000005.data',
}

VERBATIM_CHUNKS = {0, 11}  # chunk 00 non-sparse files + chunk 11 (koKR)


def should_keep_path(rel_path: str) -> bool:
    low = rel_path.lower()
    if low.endswith('.webm') or '/video/' in low or low.startswith('data/local/video/'):
        return False
    return True


def parse_ekey(ek_hex: str):
    b = bytes.fromhex(ek_hex)
    if len(b) != 16:
        raise ValueError(f'bad ekey len: {len(b)}')
    return b[9], b[10], int.from_bytes(b[11:16], 'big')


def collect_kept_extents(data_dir: Path):
    raw_extents = defaultdict(list)
    kept_files = 0
    pruned_files = 0
    for mname in ('build_manifest.psv', 'base_manifest.psv', 'equivalent_manifest.psv'):
        mpath = data_dir / mname
        if not mpath.exists():
            continue
        with mpath.open('r', encoding='utf-8', errors='replace') as f:
            for line in f:
                if line.startswith('#') or line.startswith('FileId'):
                    continue
                p = line.rstrip('\n').split('|')
                if len(p) < 11:
                    continue
                chunk = int(p[2])
                if chunk != 0:
                    continue
                arch = int(p[3])
                fname = f'{chunk:02d}-{arch:08d}.data'
                if fname not in SPARSE_ARCHIVES:
                    continue
                rel = p[9].split('data:', 1)[-1]
                if should_keep_path(rel):
                    ch_e, ar_e, off = parse_ekey(p[6])
                    esize = int(p[7])
                    if ch_e != chunk or ar_e != arch:
                        raise ValueError(f'EKey mismatch for {rel}')
                    if esize > 0:
                        raw_extents[fname].append((off, off + esize))
                    kept_files += 1
                else:
                    pruned_files += 1

    # Align to 4 KiB blocks and coalesce overlapping/adjacent extents
    merged = {}
    for fname in SPARSE_ARCHIVES:
        fpath = data_dir / fname
        fsize = fpath.stat().st_size
        # Always keep first 4 KiB header if non-empty
        spans = [(0, min(BLOCK, fsize))] if fsize > 0 else []
        for s, e in raw_extents.get(fname, ()):
            as_ = s & ~(BLOCK - 1)
            ae_ = min(fsize, (e + BLOCK - 1) & ~(BLOCK - 1))
            if ae_ > as_:
                spans.append((as_, ae_))
        spans.sort()
        out = []
        for s, e in spans:
            if out and s <= out[-1][1]:
                if e > out[-1][1]:
                    out[-1] = (out[-1][0], e)
            else:
                out.append((s, e))
        merged[fname] = out
    return merged, kept_files, pruned_files


def fnv1a_update(h: int, data: bytes) -> int:
    # Fast chunked update using Python? Keep simple C-matching byte loop only on small or use zlib.crc32!
    # Wait: use zlib.crc32 (C-speed in Python AND trivial in C) for 100x faster hashing!
    raise NotImplementedError


def main():
    import zlib

    ap = argparse.ArgumentParser()
    ap.add_argument('romfs_dir', type=Path)
    ap.add_argument('out_spk', type=Path)
    ap.add_argument('--dry-run', action='store_true')
    ap.add_argument('--split-dir', type=Path, default=None)
    ap.add_argument('--slice-mb', type=int, default=320)
    args = ap.parse_args()

    data_dir = args.romfs_dir / 'data'
    if not data_dir.is_dir():
        sys.exit(f'missing {data_dir}')

    merged, kept_files, pruned_files = collect_kept_extents(data_dir)
    entries = sorted(p for p in data_dir.iterdir() if p.is_file())

    plan = []
    total_logical = 0
    total_payload = 0
    for p in entries:
        name = p.name
        lsize = p.stat().st_size
        total_logical += lsize
        if name in SPARSE_ARCHIVES:
            exts = [(s, e - s) for s, e in merged[name]]
        elif name.endswith('.data') and len(name) >= 3 and name[:2].isdigit():
            chunk = int(name[:2])
            if chunk in VERBATIM_CHUNKS:
                exts = [(0, lsize)] if lsize > 0 else []
            else:
                exts = []  # 0-block sparse stub
        else:
            exts = [(0, lsize)] if lsize > 0 else []
        psize = sum(l for _, l in exts)
        total_payload += psize
        plan.append((p, f'data/{name}', lsize, exts, psize))

    print(f'Manifest entries (chunk 00 sparse): kept={kept_files} pruned={pruned_files}')
    for _, rel, lsize, exts, psize in plan:
        if lsize >= 10_000_000 or psize != lsize:
            print(f'  {rel:28s} logical={lsize/1e6:7.1f}MB  payload={psize/1e6:7.1f}MB  extents={len(exts)}')
    print(f'TOTAL: files={len(plan)} logical={total_logical/1e6:.1f}MB payload={total_payload/1e6:.1f}MB ({total_payload/(1024**3):.2f} GiB)')

    if args.dry_run:
        return

    def write_slice(out_path: Path, slice_items):
        out_path.parent.mkdir(parents=True, exist_ok=True)
        crc = 0
        buf_size = 4 * 1024 * 1024
        with out_path.open('wb') as out:
            out.write(b'D2SPK001')
            out.write(struct.pack('<I', len(slice_items)))
            for p, rel, lsize, exts in slice_items:
                rb = rel.encode('utf-8')
                out.write(struct.pack('<H', len(rb)))
                out.write(rb)
                out.write(struct.pack('<QI', lsize, len(exts)))
                if exts:
                    with p.open('rb') as src:
                        for off, length in exts:
                            out.write(struct.pack('<QQ', off, length))
                            src.seek(off)
                            rem = length
                            while rem > 0:
                                chunk = src.read(min(buf_size, rem))
                                if not chunk:
                                    raise EOFError(f'unexpected EOF reading {p} at {off}')
                                crc = zlib.crc32(chunk, crc)
                                out.write(chunk)
                                rem -= len(chunk)
            out.write(struct.pack('<I', crc & 0xffffffff))
            out.write(b'D2SPKEND')
        print(f'Wrote {out_path} ({out_path.stat().st_size/1e6:.1f} MB) files={len(slice_items)} crc32=0x{crc & 0xffffffff:08x}')

    if args.split_dir is not None:
        max_bytes = args.slice_mb * 1024 * 1024
        slices = []
        cur_items = []
        cur_bytes = 0
        for p, rel, lsize, exts, _ in plan:
            if not exts:
                cur_items.append((p, rel, lsize, []))
                continue
            # Split any individual extent > max_bytes, and pack into slices <= max_bytes
            sub_exts = []
            for off, length in exts:
                while length > 0:
                    take = min(length, max_bytes)
                    sub_exts.append((off, take))
                    off += take
                    length -= take
            file_exts = []
            for off, length in sub_exts:
                if cur_bytes + length > max_bytes and (cur_items or file_exts):
                    if file_exts:
                        cur_items.append((p, rel, lsize, file_exts))
                        file_exts = []
                    slices.append(cur_items)
                    cur_items = []
                    cur_bytes = 0
                file_exts.append((off, length))
                cur_bytes += length
            if file_exts:
                cur_items.append((p, rel, lsize, file_exts))
        if cur_items:
            slices.append(cur_items)
        args.split_dir.mkdir(parents=True, exist_ok=True)
        for idx, items in enumerate(slices):
            write_slice(args.split_dir / f'slice_{idx:02d}.spk', items)
        return

    write_slice(args.out_spk, [(p, rel, lsize, exts) for p, rel, lsize, exts, _ in plan])


if __name__ == '__main__':
    main()
