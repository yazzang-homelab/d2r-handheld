#!/usr/bin/env python3
"""Inspect and unpack Nintendo Switch NSO0 executables (layout per switchbrew.org/wiki/NSO0).

  info    <nso>           header, integrity, dynamic-section and syscall summary
  imports <nso> [--list]  census of imported symbols grouped by namespace
  disasm  <nso> <where>   disassemble at an exported symbol or hex address, naming call targets
  unpack  <nso> <image>   write the page-aligned uncompressed image that loader/nsoload maps
"""
import argparse
import bisect
import collections
import ctypes
import ctypes.util
import hashlib
import re
import struct
import subprocess
import sys
import tempfile

PAGE = 0x1000
NSO_HEADER = struct.Struct("<4sIII III I III I III I 32s III 28s II II II 32s 32s 32s")
# magic, segment offsets/sizes, bss size, dynsym count, image size, module id; padded to one page.
IMAGE_HEADER = struct.Struct("<8s9I32s")
IMAGE_MAGIC = b"BRKIMG01"
SEGMENT_NAMES = ("text", "rodata", "data")

DT_NULL, DT_NEEDED, DT_PLTRELSZ, DT_STRTAB, DT_SYMTAB, DT_RELA, DT_RELASZ = 0, 1, 2, 5, 6, 7, 8
DT_INIT, DT_JMPREL, DT_INIT_ARRAYSZ, DT_RELRSZ, DT_RELR = 12, 23, 27, 35, 36
R_AARCH64_ABS64, R_AARCH64_GLOB_DAT, R_AARCH64_JUMP_SLOT = 257, 1025, 1026
RELA = struct.Struct("<QQq")
SYM = struct.Struct("<IBBHQQ")
STT_NAMES = {0: "notype", 1: "object", 2: "func"}
STB_WEAK = 2


class NsoError(Exception):
    pass


_lz4 = ctypes.CDLL(ctypes.util.find_library("lz4"))
_lz4.LZ4_decompress_safe.argtypes = [ctypes.c_char_p, ctypes.c_char_p, ctypes.c_int, ctypes.c_int]
_lz4.LZ4_compress_default.argtypes = [ctypes.c_char_p, ctypes.c_char_p, ctypes.c_int, ctypes.c_int]


def lz4_decompress(blob, size):
    out = ctypes.create_string_buffer(size)
    got = _lz4.LZ4_decompress_safe(bytes(blob), out, len(blob), size)
    if got != size:
        raise NsoError(f"LZ4 decompression failed (got {got}, expected {size} bytes)")
    return out.raw


def lz4_compress(data):
    out = ctypes.create_string_buffer(_lz4.LZ4_compressBound(len(data)))
    got = _lz4.LZ4_compress_default(bytes(data), out, len(data), len(out))
    if got <= 0:
        raise NsoError("LZ4 compression failed")
    return out.raw[:got]


def page_up(value):
    return (value + PAGE - 1) & ~(PAGE - 1)


class Nso:
    def __init__(self, raw):
        if len(raw) < NSO_HEADER.size or raw[:4] != b"NSO0":
            raise NsoError("not an NSO0 file")
        h = NSO_HEADER.unpack_from(raw)
        self.version, self.flags = h[1], h[3]
        self.bss_size, self.module_id = h[15], h[16]
        self.dynsym_off, self.dynsym_size = h[25], h[26]
        if self.flags & 0x80:
            raise NsoError("zstd-compressed NSO (flag bit 7) is not supported")
        layout = ((h[4], h[5], h[6], h[17], h[27]), (h[8], h[9], h[10], h[18], h[28]), (h[12], h[13], h[14], h[19], h[29]))
        self.segments = []  # (name, mem_offset, data, hash_state)
        end = 0
        for i, (file_off, mem_off, size, file_size, digest) in enumerate(layout):
            name = SEGMENT_NAMES[i]
            compressed = bool(self.flags & (1 << i))
            stored = file_size if compressed else size
            blob = raw[file_off : file_off + stored]
            if len(blob) != stored:
                raise NsoError(f"{name} segment is truncated")
            if compressed:
                try:
                    data = lz4_decompress(blob, size)
                except NsoError as e:
                    raise NsoError(f"{name} segment: {e}") from None
            else:
                data = blob
            hash_state = "unchecked"
            if self.flags & (8 << i):
                if hashlib.sha256(data).digest() != digest:
                    raise NsoError(f"{name} segment hash mismatch (corrupt or modified file)")
                hash_state = "ok"
            if mem_off % PAGE or mem_off < end:
                raise NsoError(f"{name} segment memory offset 0x{mem_off:x} is misaligned or overlaps")
            end = mem_off + size
            self.segments.append((name, mem_off, data, hash_state))
        self.image = bytearray(page_up(end))
        for _, mem_off, data, _ in self.segments:
            self.image[mem_off : mem_off + len(data)] = data
        self._parse_dynamic()

    def _parse_dynamic(self):
        img = self.image
        self.mod0 = struct.unpack_from("<I", img, 4)[0]
        if img[self.mod0 : self.mod0 + 4] != b"MOD0":
            raise NsoError("MOD0 header not found")
        self.dynamic_off = self.mod0 + struct.unpack_from("<i", img, self.mod0 + 4)[0]
        self.dynamic = {}
        needed = []
        off = self.dynamic_off
        while True:
            tag, val = struct.unpack_from("<QQ", img, off)
            off += 16
            if tag == DT_NULL:
                break
            if tag == DT_NEEDED:
                needed.append(val)
            else:
                self.dynamic.setdefault(tag, val)
        strtab = self.dynamic[DT_STRTAB]
        symtab = self.dynamic[DT_SYMTAB]
        ro_off = self.segments[1][1]
        if ro_off + self.dynsym_off != symtab:
            raise NsoError("header DynSymOffset disagrees with DT_SYMTAB")

        def name_at(offset):
            return img[strtab + offset : img.index(b"\0", strtab + offset)].decode()

        self.needed = [name_at(n) for n in needed]
        self.symbols = []  # (name, bind, type, defined)
        self.exports = {}  # name -> (image offset, size)
        for i in range(1, self.dynsym_size // SYM.size):
            st_name, st_info, _, st_shndx, st_value, st_size = SYM.unpack_from(img, symtab + i * SYM.size)
            self.symbols.append((name_at(st_name), st_info >> 4, st_info & 0xF, st_shndx != 0))
            if st_shndx != 0:
                self.exports[name_at(st_name)] = (st_value, st_size)

    def imports(self):
        return [s for s in self.symbols if not s[3] and s[0]]

    def plt_stubs(self):
        """Maps each PLT stub (adrp x16 / ldr x17 / add x16 / br x17) in .text to the symbol its GOT slot binds."""
        img, text = self.image, self.segments[0][2]
        slots = {}
        for table, size in ((self.dynamic.get(DT_RELA), self.dynamic.get(DT_RELASZ, 0)),
                            (self.dynamic.get(DT_JMPREL), self.dynamic.get(DT_PLTRELSZ, 0))):
            for i in range(size // RELA.size if table is not None else 0):
                offset, info, _ = RELA.unpack_from(img, table + i * RELA.size)
                if info & 0xFFFFFFFF in (R_AARCH64_ABS64, R_AARCH64_GLOB_DAT, R_AARCH64_JUMP_SLOT):
                    slots[offset] = self.symbols[(info >> 32) - 1][0]
        stubs = {}
        for addr in range(0, len(text) - 15, 4):
            adrp, ldr, _, br = struct.unpack_from("<4I", text, addr)
            if adrp & 0x9F00001F != 0x90000010 or ldr & 0xFFC003FF != 0xF9400211 or br != 0xD61F0220:
                continue
            page = ((adrp >> 5) & 0x7FFFF) << 2 | (adrp >> 29) & 3
            page -= (page & 0x100000) << 1
            slot = ((addr >> 12) + page << 12) + ((ldr >> 10) & 0xFFF) * 8
            if slot in slots:
                stubs[addr] = slots[slot]
        return stubs

    def insn_census(self):
        """Kernel entry points and thread-pointer reads in .text: both need handling when run outside Horizon."""
        text = self.segments[0][2]
        svc = collections.Counter()
        tls = collections.Counter()
        for (word,) in struct.iter_unpack("<I", text[: len(text) & ~3]):
            if word & 0xFFE0001F == 0xD4000001:
                svc[(word >> 5) & 0xFFFF] += 1
            elif word & 0xFFFFFFE0 == 0xD53BD060:
                tls["tpidrro_el0"] += 1
            elif word & 0xFFFFFFE0 == 0xD53BD040:
                tls["tpidr_el0"] += 1
        return svc, tls


def demangle(names):
    if not names:
        return []
    out = subprocess.run(["c++filt"], input="\n".join(names), capture_output=True, text=True, check=True)
    return out.stdout.rstrip("\n").split("\n")


def namespace_of(demangled):
    parts = demangled.split("(", 1)[0].split("::")
    parts[0] = parts[0].split(" ")[-1]  # drop a leading return type on template instantiations
    if len(parts) >= 3 and parts[0] == "nn":
        return "nn::" + parts[1]
    if len(parts) >= 2:
        return parts[0]
    return "nvn" if parts[0].startswith("nvn") else "(C)"


def cmd_info(nso, _args):
    print(f"module_id: {nso.module_id.hex()}")
    modes = " ".join(f"{n}:{'lz4' if nso.flags & (1 << i) else 'raw'}" for i, n in enumerate(SEGMENT_NAMES))
    print(f"flags: 0x{nso.flags:02x} ({modes})")
    for name, mem_off, data, _ in nso.segments:
        print(f"segment {name:<6} mem=0x{mem_off:08x} size=0x{len(data):08x} ({len(data) / 1048576:.2f} MiB)")
    print(f"bss: 0x{nso.bss_size:x} ({nso.bss_size / 1048576:.2f} MiB)")
    print("hashes: " + " ".join(f"{name}={state}" for name, _, _, state in nso.segments))
    print(f"mod0: 0x{nso.mod0:x} dynamic: 0x{nso.dynamic_off:x}")
    print(f"needed: {nso.needed}")
    imports = nso.imports()
    kinds = collections.Counter(STT_NAMES.get(t, "other") for _, _, t, _ in imports)
    weak = sum(1 for _, bind, _, _ in imports if bind == STB_WEAK)
    exports = sum(1 for s in nso.symbols if s[3])
    print(f"symbols: {len(nso.symbols)} total, {len(imports)} imports {dict(kinds)} weak={weak}, {exports} exports")
    d = nso.dynamic
    print(f"relocations: rela={d.get(DT_RELASZ, 0) // 24} jmprel={d.get(DT_PLTRELSZ, 0) // 24} relr_words={d.get(DT_RELRSZ, 0) // 8}")
    print(f"init: DT_INIT={'0x%x' % d[DT_INIT] if DT_INIT in d else 'none'} init_array_entries={d.get(DT_INIT_ARRAYSZ, 0) // 8}")
    svc, tls = nso.insn_census()
    print(f"svc: {sum(svc.values())} instructions, ids: {' '.join('0x%02x:%d' % (i, n) for i, n in sorted(svc.items()))}")
    print(f"thread_pointer_reads: tpidrro_el0={tls['tpidrro_el0']} tpidr_el0={tls['tpidr_el0']}")


def cmd_imports(nso, args):
    imports = nso.imports()
    names = demangle([name for name, _, _, _ in imports])
    groups = collections.defaultdict(list)
    for (_, bind, kind, _), pretty in zip(imports, names):
        tag = STT_NAMES.get(kind, "other") + (",weak" if bind == STB_WEAK else "")
        groups[namespace_of(pretty)].append((pretty, tag))
    print(f"{len(imports)} imports in {len(groups)} namespaces")
    for namespace, members in sorted(groups.items(), key=lambda kv: (-len(kv[1]), kv[0])):
        print(f"{len(members):6d}  {namespace}")
        if args.list:
            for pretty, tag in sorted(members):
                print(f"          [{tag}] {pretty}")


def cmd_disasm(nso, args):
    text = nso.segments[0][2]
    if args.where in nso.exports:
        start, size = nso.exports[args.where]
    elif re.fullmatch(r"(0x)?[0-9a-fA-F]+", args.where):
        start, size = int(args.where, 16), 0
    else:
        raise NsoError(f"{args.where} is neither an exported symbol nor a hex address")
    length = args.length or size or 0x100
    if start % 4 or start + length > len(text):
        raise NsoError(f"0x{start:x}+0x{length:x} is outside the text segment")
    stubs = nso.plt_stubs()
    local = sorted((value, name) for name, (value, _) in nso.exports.items() if value < len(text))
    starts = [value for value, _ in local]

    def owner(addr):
        """The exported function containing addr, as (name, start), or None."""
        i = bisect.bisect_right(starts, addr) - 1
        if i < 0:
            return None
        value, name = local[i]
        return (name, value) if addr < value + max(nso.exports[name][1], 1) else None

    def label(addr, source):
        """Names a branch target, unless it stays inside the function the branch is in."""
        if addr in stubs:
            return stubs[addr]
        target = owner(addr)
        if target is None or target == owner(source):
            return None
        return target[0] if addr == target[1] else f"{target[0]}+0x{addr - target[1]:x}"

    with tempfile.NamedTemporaryFile() as f:
        f.write(text)
        f.flush()
        out = subprocess.run(["aarch64-linux-gnu-objdump", "-D", "-b", "binary", "-m", "aarch64", f"--start-address={start}",
                              f"--stop-address={start + length}", f.name], capture_output=True, text=True, check=True).stdout
    rows, targets = [], {}
    for line in out.splitlines():
        parts = line.split("\t")
        if len(parts) < 3 or not parts[0].rstrip().endswith(":"):
            continue
        insn = " ".join(parts[2:]).split("//")[0].rstrip()
        target = re.match(r"(?:bl?|b\.\w+|cbn?z|tbn?z)\b.*\b0x([0-9a-f]+)$", insn)
        addr = int(parts[0].strip(" :"), 16)
        if target and (name := label(int(target.group(1), 16), addr)):
            targets[len(rows)] = name
        rows.append((addr, insn))
    pretty = dict(zip(targets, demangle(list(targets.values()))))
    for i, (addr, insn) in enumerate(rows):
        print(f"{addr:8x}: {insn}" + (f"    ; {pretty[i]}" if i in pretty else ""))


def cmd_unpack(nso, args):
    (_, text_off, text, _), (_, ro_off, ro, _), (_, data_off, data, _) = nso.segments
    header = IMAGE_HEADER.pack(IMAGE_MAGIC, text_off, len(text), ro_off, len(ro), data_off, len(data),
                               nso.bss_size, nso.dynsym_size // SYM.size, len(nso.image), nso.module_id)
    with open(args.image, "wb") as f:
        f.write(header.ljust(PAGE, b"\0"))
        f.write(nso.image)
    print(f"wrote {args.image}: image=0x{len(nso.image):x} bytes, bss=0x{nso.bss_size:x}")


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = parser.add_subparsers(dest="cmd", required=True)
    sub.add_parser("info").add_argument("nso")
    p = sub.add_parser("imports")
    p.add_argument("nso")
    p.add_argument("--list", action="store_true", help="print every imported symbol")
    p = sub.add_parser("disasm")
    p.add_argument("nso")
    p.add_argument("where", help="exported symbol name (mangled) or hex text offset")
    p.add_argument("--length", type=lambda v: int(v, 0), help="bytes to disassemble (default: the symbol's size)")
    p = sub.add_parser("unpack")
    p.add_argument("nso")
    p.add_argument("image")
    args = parser.parse_args()
    try:
        with open(args.nso, "rb") as f:
            nso = Nso(f.read())
        {"info": cmd_info, "imports": cmd_imports, "disasm": cmd_disasm, "unpack": cmd_unpack}[args.cmd](nso, args)
    except (NsoError, OSError, subprocess.CalledProcessError) as e:
        sys.exit(f"nsotool: {args.nso}: {e}")


if __name__ == "__main__":
    main()
