#!/usr/bin/env python3
"""Test helper: wraps the fixture ELF (laid out by tests/fixture.ld) into an NSO0 file.

usage: mknso.py <fixture.elf> <out.nso>
"""
import hashlib
import pathlib
import struct
import sys

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent.parent / "tools"))
from nsotool import NSO_HEADER, lz4_compress  # noqa: E402

PT_LOAD = 1
elf = pathlib.Path(sys.argv[1]).read_bytes()
e_phoff, e_shoff = struct.unpack_from("<QQ", elf, 0x20)
e_phentsize, e_phnum, e_shentsize, e_shnum, e_shstrndx = struct.unpack_from("<HHHHH", elf, 0x36)

loads = {}
for i in range(e_phnum):
    p_type, p_flags, p_offset, p_vaddr, _, p_filesz, p_memsz, _ = struct.unpack_from("<IIQQQQQQ", elf, e_phoff + i * e_phentsize)
    if p_type == PT_LOAD:
        loads[p_flags] = (p_vaddr, elf[p_offset : p_offset + p_filesz], p_memsz - p_filesz)
(text_addr, text, _), (ro_addr, ro, _), (data_addr, data, bss_size) = loads[5], loads[4], loads[6]

sections = {}
shstr_off = struct.unpack_from("<Q", elf, e_shoff + e_shstrndx * e_shentsize + 0x18)[0]
for i in range(e_shnum):
    sh_name, _, _, sh_addr, _, sh_size = struct.unpack_from("<IIQQQQ", elf, e_shoff + i * e_shentsize)
    name = elf[shstr_off + sh_name : elf.index(b"\0", shstr_off + sh_name)].decode()
    sections[name] = (sh_addr, sh_size)

blobs = [lz4_compress(seg) for seg in (text, ro, data)]
module_name = b"\0"
offsets = []
cursor = NSO_HEADER.size + len(module_name)
for blob in blobs:
    offsets.append(cursor)
    cursor += len(blob)

dynstr, dynsym = sections[".dynstr"], sections[".dynsym"]
header = NSO_HEADER.pack(
    b"NSO0", 0, 0, 0x3F,
    offsets[0], text_addr, len(text), NSO_HEADER.size,
    offsets[1], ro_addr, len(ro), len(module_name),
    offsets[2], data_addr, len(data), bss_size,
    hashlib.sha256(text).digest(),
    len(blobs[0]), len(blobs[1]), len(blobs[2]),
    b"", 0, 0,
    dynstr[0] - ro_addr, dynstr[1], dynsym[0] - ro_addr, dynsym[1],
    hashlib.sha256(text).digest(), hashlib.sha256(ro).digest(), hashlib.sha256(data).digest(),
)
pathlib.Path(sys.argv[2]).write_bytes(header + module_name + b"".join(blobs))
