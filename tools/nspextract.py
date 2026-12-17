#!/usr/bin/env python3
"""Unpack Nintendo Switch NSP containers into verified NCA files. Needs no console keys.

usage: nspextract.py <outdir> <file.nsp>...

An NSP is a PFS0 archive. Every entry is written to <outdir>/<title id>/ and every NCA is checked against its
own file name, which is the first half of its SHA-256. Prints the Program NCA and ticket rights id per title,
and saves a common ticket's (still encrypted) title key as <outdir>/<title id>/title.keys.
"""
import hashlib
import pathlib
import re
import struct
import sys

CHUNK = 8 << 20
# Ticket layout per switchbrew.org/wiki/Ticket: signature type, signature + padding, then the ticket body.
TICKET_SIGNATURE_SIZE = {0x10000: 0x23C, 0x10001: 0x13C, 0x10002: 0x7C, 0x10003: 0x23C, 0x10004: 0x13C, 0x10005: 0x7C}


class NspError(Exception):
    pass


def read_entries(f, file_size):
    head = f.read(16)
    if len(head) != 16 or head[:4] != b"PFS0":
        raise NspError("not a PFS0/NSP container")
    count, strtab_size = struct.unpack_from("<II", head, 4)
    table = f.read(24 * count)
    strtab = f.read(strtab_size)
    if len(table) != 24 * count or len(strtab) != strtab_size:
        raise NspError("truncated file table")
    base = 16 + 24 * count + strtab_size
    entries = []
    for i in range(count):
        offset, size, name_off, _ = struct.unpack_from("<QQII", table, 24 * i)
        name = strtab[name_off : strtab.index(b"\0", name_off)].decode()
        if "/" in name or name in ("", ".", ".."):
            raise NspError(f"unsafe entry name {name!r}")
        if base + offset + size > file_size:
            raise NspError(f"{name} extends past the end of the file (incomplete copy?)")
        entries.append((name, base + offset, size))
    return entries


def ticket_info(raw):
    """Returns (rights id, key type, encrypted title key) from a ticket."""
    sig_type = struct.unpack_from("<I", raw)[0]
    if sig_type not in TICKET_SIGNATURE_SIZE:
        raise NspError(f"unknown ticket signature type 0x{sig_type:x}")
    body = 4 + TICKET_SIGNATURE_SIZE[sig_type]
    common = raw[body + 0x141] == 0
    # Only a common ticket stores the title key directly; a personalized one wraps it for a single console.
    title_key = raw[body + 0x40 : body + 0x50].hex() if common else None
    return raw[body + 0x160 : body + 0x170].hex(), "common" if common else "personalized", title_key


def extract(nsp_path, outdir):
    nsp = pathlib.Path(nsp_path)
    with open(nsp, "rb") as f:
        entries = read_entries(f, nsp.stat().st_size)
        blobs = {}
        for name, offset, size in entries:
            if name.endswith((".cnmt.xml", ".tik")):
                f.seek(offset)
                blobs[name] = f.read(size)
        xml = next((v.decode() for k, v in blobs.items() if k.endswith(".cnmt.xml")), "")
        title = re.search(r"<Id>0x([0-9a-fA-F]{16})</Id>", xml)
        dest = pathlib.Path(outdir) / (title.group(1).lower() if title else nsp.stem)
        dest.mkdir(parents=True, exist_ok=True)
        total = 0
        for name, offset, size in entries:
            digest = hashlib.sha256()
            f.seek(offset)
            with open(dest / name, "wb") as out:
                left = size
                while left:
                    chunk = f.read(min(CHUNK, left))
                    if not chunk:
                        raise NspError(f"{name}: unexpected end of file")
                    out.write(chunk)
                    digest.update(chunk)
                    left -= len(chunk)
            if name.endswith(".nca") and digest.hexdigest()[:32] != name.split(".")[0]:
                raise NspError(f"{name}: SHA-256 does not match the content id (corrupt or incomplete dump)")
            total += size
    kind = re.search(r"<Type>(\w+)</Type>", xml)
    version = re.search(r"<Version>(\d+)</Version>", xml)
    program = re.search(r"<Type>Program</Type>\s*<Id>([0-9a-f]{32})</Id>", xml)
    tik = next((v for k, v in blobs.items() if k.endswith(".tik")), None)
    rights_id, key_type, title_key = ticket_info(tik) if tik else ("none", "none", None)
    if title_key:
        # hactool's title.keys format; the key is still encrypted and needs the console keys to be usable.
        (dest / "title.keys").write_text(f"{rights_id} = {title_key}\n")
    print(f"TITLE {dest.name} type={kind.group(1) if kind else 'unknown'} version={version.group(1) if version else 'unknown'} "
          f"files={len(entries)} bytes={total} ncas=verified")
    print(f"  program_nca={dest / (program.group(1) + '.nca') if program else 'unknown'}")
    print(f"  rights_id={rights_id} titlekey={key_type}")


def main():
    if len(sys.argv) < 3:
        sys.exit(__doc__.strip())
    for nsp in sys.argv[2:]:
        try:
            extract(nsp, sys.argv[1])
        except (NspError, OSError) as e:
            sys.exit(f"nspextract: {nsp}: {e}")


if __name__ == "__main__":
    main()
