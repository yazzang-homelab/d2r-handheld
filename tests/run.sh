#!/bin/sh
# Checks tools/nsotool.py and tools/nspextract.py on the host, and loader/nsoload with the runtime behind it
# against synthetic modules; then, under qemu-user on this host, the start-up of the real game when it has
# been extracted.
# Select Brick over SSH with BRICK_SSH=user@host, or USB with ADB_SERIAL and ADB_TARGET=brick or rg34.
# Without an explicit target the loader runs under qemu-user on this host
# (QEMU_AARCH64, default third_party/qemu/usr/bin/qemu-aarch64); the summary line names which one ran.
# Run through `make test`. Set ADB_SERIAL when more than one adb device is attached.
set -u
# Several checks end in a deliberate abort. Under qemu-user each would leave a core file here, up to
# gigabytes of the game's address space.
ulimit -c 0
OUT=out
DEV=/mnt/mmc/ports/d2r-brick/test
ADB="adb ${ADB_SERIAL:+-s $ADB_SERIAL}"
SSH="ssh -o BatchMode=yes -o ConnectTimeout=15 ${BRICK_SSH_OPTS:-} ${BRICK_SSH:-}"
QEMU=${QEMU_AARCH64:-$(command -v qemu-aarch64 2>/dev/null || command -v qemu-aarch64-static 2>/dev/null || echo third_party/qemu/usr/bin/qemu-aarch64)}
QEMU_SYSROOT=${QEMU_SYSROOT:-/usr/aarch64-linux-gnu}
fail=0

check() { # check <label> <expected substring> <actual text>
	case "$3" in
	*"$2"*) echo "ok   $1" ;;
	*)
		echo "FAIL $1"
		echo "       expected: $2"
		echo "       actual:   $3"
		fail=1
		;;
	esac
}

# --- nsotool (host) ---
info=$(python3 tools/nsotool.py info $OUT/fixture.nso 2>&1)
check "info: all segments decompressed" "flags: 0x3f (text:lz4 rodata:lz4 data:lz4)" "$info"
check "info: segment hashes verified" "hashes: text=ok rodata=ok data=ok" "$info"
check "info: import/export split" "5 imports" "$info"
check "info: weak import counted" "weak=1" "$info"
check "info: svc census" "svc: 3 instructions, ids: 0x01:1 0x26:2" "$info"
check "info: thread pointer census" "thread_pointer_reads: tpidrro_el0=1 tpidr_el0=1" "$info"

imports=$(python3 tools/nsotool.py imports --list $OUT/fixture.nso 2>&1)
check "imports: namespace grouping" "     1  nn::os" "$imports"
check "imports: data import grouped by namespace" "     1  nn::oe" "$imports"
check "imports: demangled name" "nn::os::FixtureUnresolvedCall()" "$imports"
check "imports: C imports grouped" "     3  (C)" "$imports"

disasm=$(python3 tools/nsotool.py disasm $OUT/fixture.nso fixture_main 2>&1)
check "disasm: libc import named at its call" "; memcpy" "$disasm"
check "disasm: SDK import demangled at its call" "; nn::os::FixtureUnresolvedCall()" "$disasm"
case "$disasm" in
*"; fixture_main"*) echo "FAIL disasm: branch inside the function is not labelled"; fail=1 ;;
*) echo "ok   disasm: branch inside the function is not labelled" ;;
esac
disasm=$(python3 tools/nsotool.py disasm $OUT/fixture.nso 0x0 --length 4 2>&1)
check "disasm: address form names an exported target" "; fixture_main" "$disasm"
disasm=$(python3 tools/nsotool.py disasm $OUT/fixture.nso no_such_symbol 2>&1)
check "disasm: unknown symbol is rejected" "neither an exported symbol nor a hex address" "$disasm"
disasm=$(python3 tools/nsotool.py disasm $OUT/fixture.nso 0x100000 2>&1)
check "disasm: address past text is rejected" "outside the text segment" "$disasm"

python3 - "$OUT/fixture.nso" "$OUT/corrupt.nso" <<'EOF'
import sys
raw = bytearray(open(sys.argv[1], "rb").read())
raw[-1] ^= 0x01  # last byte of the compressed data segment
open(sys.argv[2], "wb").write(raw)
EOF
corrupt=$(python3 tools/nsotool.py info $OUT/corrupt.nso 2>&1)
check "corrupt segment is rejected" "nsotool: $OUT/corrupt.nso: data segment" "$corrupt"
head -c 300 $OUT/fixture.nso >$OUT/truncated.nso
truncated=$(python3 tools/nsotool.py info $OUT/truncated.nso 2>&1)
check "truncated file is rejected" "segment is truncated" "$truncated"
notnso=$(python3 tools/nsotool.py info tests/fixture.c 2>&1)
check "non-NSO file is rejected" "not an NSO0 file" "$notnso"
rm -f $OUT/corrupt.nso $OUT/truncated.nso

# --- nspextract (host) ---
T=$(mktemp -d)
python3 - "$T" <<'EOF'
import hashlib, struct, sys
def pfs0(path, files):
    strtab = b"".join(n.encode() + b"\0" for n, _ in files)
    table, body, name_off = b"", b"", 0
    for name, data in files:
        table += struct.pack("<QQII", len(body), len(data), name_off, 0)
        body += data
        name_off += len(name) + 1
    open(path, "wb").write(struct.pack("<4sIII", b"PFS0", len(files), len(strtab), 0) + table + strtab + body)
nca = b"synthetic program content" * 4096
cid = hashlib.sha256(nca).hexdigest()[:32]
xml = f"<ContentMeta><Type>Application</Type><Id>0x0100aaaabbbbc000</Id><Version>7</Version><Content><Type>Program</Type>\n<Id>{cid}</Id></Content></ContentMeta>".encode()
tik = struct.pack("<I", 0x10004) + bytes(0x13C) + bytes(0x40) + bytes(range(0xA0, 0xB0)) + bytes(0xF0) + bytes(0x20) + bytes.fromhex("0100aaaabbbbc000000000000000000b") + bytes(0x150)
pfs0(f"{sys.argv[1]}/good.nsp", [(cid + ".nca", nca), ("meta.cnmt.xml", xml), ("t.tik", tik)])
pfs0(f"{sys.argv[1]}/bad.nsp", [(cid + ".nca", nca[:-1] + b"X")])
raw = open(f"{sys.argv[1]}/good.nsp", "rb").read()
open(f"{sys.argv[1]}/short.nsp", "wb").write(raw[: len(raw) // 2])
EOF
r=$(python3 tools/nspextract.py "$T/x" "$T/good.nsp" 2>&1)
check "nsp: title id, type and version from metadata" "TITLE 0100aaaabbbbc000 type=Application version=7 files=3" "$r"
check "nsp: content hash verified" "ncas=verified" "$r"
check "nsp: program NCA located" "program_nca=$T/x/0100aaaabbbbc000/" "$r"
check "nsp: ticket rights id and key type" "rights_id=0100aaaabbbbc000000000000000000b titlekey=common" "$r"
check "nsp: title key saved in hactool format" "0100aaaabbbbc000000000000000000b = a0a1a2a3a4a5a6a7a8a9aaabacadaeaf" "$(cat "$T/x/0100aaaabbbbc000/title.keys")"
nca=$(ls "$T"/x/0100aaaabbbbc000/*.nca)
check "nsp: extracted bytes are identical" "$(sha256sum "$nca" | cut -c1-32).nca" "$nca"
r=$(python3 tools/nspextract.py "$T/y" "$T/bad.nsp" 2>&1)
check "nsp: corrupt NCA is rejected" "SHA-256 does not match the content id" "$r"
r=$(python3 tools/nspextract.py "$T/z" "$T/short.nsp" 2>&1)
check "nsp: incomplete copy is rejected" "extends past the end of the file" "$r"
rm -rf "$T"

# --- nsoload (Brick over ssh or adb, else qemu-user) ---
# Each branch defines: run <image> <loader arguments>, on_target <shell command run in the test directory>,
# cleanup, and D, the test directory as the loader's arguments name it. The test directory gets the loader,
# the images and rom/, the ROM file system the runtime fixture reads.
STAGE=$(mktemp -d)
if ${HOSTCC:-cc} -std=gnu11 -Wall -Wextra -O2 -Isysroot/include -ffunction-sections -fdata-sections -Wl,--gc-sections tests/ringcheck.c -lm -o "$STAGE/ringcheck" && "$STAGE/ringcheck"; then
	echo "ok   renderer: mapped ring wrap, padding and alignment"
else
	echo "FAIL renderer: mapped ring reuse"
	fail=1
fi
if ${HOSTCC:-cc} -std=gnu11 -Wall -Wextra -O2 -Isysroot/include -ffunction-sections -fdata-sections -Wl,--gc-sections tests/unseencheck.c -lm -o "$STAGE/unseencheck" && "$STAGE/unseencheck"; then
	echo "ok   renderer: passes nothing looks at are left out, caches and read-back memory are not"
else
	echo "FAIL renderer: leaving out unseen passes"
	fail=1
fi
if PYTHONPATH=tools/shader python3 - <<'EOF'
from mx_parse import parse_line
from mx_ops import Emit
from mx_more import op_ld, op_ldg
for width in (32, 64, 128):
    for base in (3, 4, 5, 6, 7, 8):
        for op, source, emit in [('ld', 'c5', op_ld), ('ldg', 'ncg', op_ldg)]:
            inst = parse_line(0, f'{op} b{width} $r4 {source}[$r{base}]')
            lines = emit(Emit(None, 'vs'), inst)
            destinations = [int(line.split()[0][1:]) for line in lines]
            assert sorted(destinations) == list(range(4, 4 + width // 32))
            assert base not in destinations[:-1], lines
EOF
then
	echo 'ok   renderer: vector loads preserve their address through the final lane'
else
	echo 'FAIL renderer: vector load addressing'
	fail=1
fi
if ${HOSTCC:-cc} -std=gnu11 -Wall -Wextra -O2 -Isysroot/include -ffunction-sections -fdata-sections -Wl,--gc-sections tests/stripcheck.c runtime/blocks.c runtime/nvncopy.c -lm -o "$STAGE/stripcheck" && "$STAGE/stripcheck"; then
	echo "ok   renderer: bounded BC uploads, linear and tiled"
else
	echo "FAIL renderer: BC strip uploads"
	fail=1
fi
if [ "${SKIP_HOST_EGL:-0}" = 1 ]; then
	echo "skip renderer: texture-limit 32 packaged BC4/BC3/BC1 (SKIP_HOST_EGL=1)"
elif ${HOSTCC:-cc} -std=gnu11 -Wall -Wextra -O2 -Iruntime -Isysroot/include tests/texlimitcheck.c tools/host/glctx_egl.c runtime/gl.c runtime/gputex.c runtime/blocks.c runtime/nvncopy.c -lEGL -lGLESv2 -ldl -lm -pthread -o "$STAGE/texlimitcheck" && "$STAGE/texlimitcheck" --require-stale-fix >/dev/null 2>&1; then
	echo "ok   renderer: texture-limit 32 packaged BC4/BC3/BC1 and stale GL error check"
else
	echo "FAIL renderer: texture-limit 32 packaged BC textures"
	fail=1
fi
if ${HOSTCC:-cc} -std=gnu11 -Wall -Wextra -O2 tests/spritecheck.c runtime/sprites.c runtime/blocks.c runtime/nvncopy.c -lm -o "$STAGE/spritecheck" && "$STAGE/spritecheck"; then
	echo "ok   renderer: projected text, clipped alpha blend and BC3 sprite"
else
	echo "FAIL renderer: UI rasterization"
	fail=1
fi
if ${HOSTCC:-cc} -std=gnu11 -Wall -Wextra -O2 tests/nvncopy.c runtime/nvncopy.c -o "$STAGE/copytest" && "$STAGE/copytest"; then
	echo "ok   renderer: texel copies, array layers and compressed block edges"
else
	echo "FAIL renderer: texture copies"
	fail=1
fi
if ${HOSTCC:-cc} -std=gnu11 -Wall -Wextra -O2 tests/brickpad.c -lm -o "$STAGE/padtest" && "$STAGE/padtest"; then
	echo "ok   controller: face buttons, sticks, hat, diagonal range and release"
else
	echo "FAIL controller: Brick mapping"
	fail=1
fi
mkdir -p "$STAGE/rom/data" && printf 'romfile-0123456789' > "$STAGE/rom/data/hello.txt" || exit 1
mkdir -p "$STAGE/aoc/0100726014353001" && python3 -c '
import struct, sys
hdr = struct.pack("<QIBBHHH", 0x0100726014353001, 0, 0x82, 0, 16, 1, 0) + b"\x00" * 12
ext = struct.pack("<QII", 0x0100726014352000, 0, 0)
open(sys.argv[1], "wb").write(hdr + ext)
' "$STAGE/aoc/0100726014353001/AddOnContent_0100726014353001.cnmt" || exit 1
if [ -n "${BRICK_SSH:-}" ]; then
	# Asked for explicitly: an unreachable Brick is a failure, not a reason to fall back to qemu.
	where="on the Brick over ssh ($BRICK_SSH)"
	D=.
	tar -C $OUT -cf - nsoload fixture.img rtfixture.img -C "$STAGE" rom aoc |
		$SSH "rm -rf $DEV && mkdir -p $DEV && tar -C $DEV -xf -" || {
		echo "FAIL cannot copy the loader to $BRICK_SSH:$DEV: loader checks not run"
		exit 1
	}
	on_target() { $SSH "cd $DEV && $*"; }
	run() { $SSH "cd $DEV && chmod +x nsoload && ./nsoload $* 2>&1; echo exit=\$?"; }
	cleanup() { $SSH "rm -rf $DEV"; rm -rf "$STAGE"; }
elif [ -n "${ADB_SERIAL:-}${ADB_TARGET:-}" ]; then
	[ -n "${ADB_SERIAL:-}" ] && $ADB get-state >/dev/null || exit 1
	case "${ADB_TARGET:-}" in
	brick) where="on the Brick over adb" ;;
	rg34) where="on RG34XXSP over adb, NOT on the Brick" ;;
	*) echo 'set ADB_TARGET=brick or rg34'; exit 1 ;;
	esac
	D=.
	DEV=$($ADB shell 'mktemp -d /tmp/loader-test.XXXXXX' | tr -d '\r')
	case "$DEV" in /tmp/loader-test.??????) ;; *) exit 1 ;; esac
		$ADB push $OUT/nsoload $OUT/fixture.img $OUT/rtfixture.img "$STAGE/rom" "$STAGE/aoc" $DEV/ >/dev/null || exit 1
	on_target() { $ADB shell "cd $DEV && $*" | tr -d '\r'; }
	run() { $ADB shell "cd $DEV && ulimit -c 0 && chmod +x nsoload && ./nsoload $* 2>&1; echo exit=\$?" | tr -d '\r'; }
	cleanup() { $ADB shell "rm -rf $DEV"; rm -rf "$STAGE"; }
elif [ -x "$QEMU" ]; then
	where="under qemu-user, NOT on the Brick"
	D=$STAGE
	cp $OUT/fixture.img $OUT/rtfixture.img "$STAGE/" || exit 1
	on_target() { (cd "$STAGE" && sh -c "$*"); }
	run() { img=$1; shift; "$QEMU" -L "$QEMU_SYSROOT" $OUT/nsoload "$STAGE/$img" "$@" 2>&1; echo exit=$?; }
	cleanup() { rm -rf "$STAGE"; }
else
	echo "FAIL no adb device and no $QEMU: loader checks not run"
	exit 1
fi
on_target "head -c 5000 fixture.img > short.img"

r=$(run fixture.img)
check "load: relocation counts" "RELOC relative=1 symbolic=8" "$r"
check "load: import classification" "IMPORTS self=2 host=2 cxx=0 weak_null=1 unresolved=2" "$r"
check "load: clean exit" "exit=0" "$r"

r=$(run fixture.img --unresolved)
check "load: unresolved imports are listed" "UNRESOLVED _ZN2nn2oe17g_FixtureDataFlagE" "$r"

r=$(run fixture.img --call-entry 0)
check "run: relocated data + host imports + bss" "ENTRY_RETURN=51" "$r"

r=$(run fixture.img --call-entry 1)
check "run: unresolved call names the symbol" "UNRESOLVED_CALL symbol=_ZN2nn2os21FixtureUnresolvedCallEv return_address=image+0x" "$r"
check "run: unresolved call exit code" "exit=70" "$r"

r=$(run fixture.img --call-entry 2)
check "run: unresolved data names the symbol" "UNRESOLVED_DATA symbol=_ZN2nn2oe17g_FixtureDataFlagE pc=image+0x" "$r"
check "run: unresolved data exit code" "exit=70" "$r"

r=$(run short.img)
check "load: truncated image is rejected" "file size does not match the image header" "$r"

# --- runtime behind the imports (same place as the loader checks) ---
r=$(run rtfixture.img)
check "runtime: every import of the runtime fixture is bound" "weak_null=0 unresolved=0" "$r"
for mode in 0:mutex 1:event 2:semaphore 3:condition-variable 4:reader-writer-lock 5:multi-wait \
	6:thread-local-storage 7:ticks 8:memory 9:thread-properties 10:C-library; do
	r=$(run rtfixture.img --call-entry "${mode%%:*}")
	check "runtime: ${mode#*:}" "ENTRY_RETURN=1" "$r"
done
r=$(run rtfixture.img --call-entry 11)
check "runtime: game abort reports its location" "GAME_ABORT condition=fixture condition function=fixture_main file=rtfixture.c line=123" "$r"
r=$(run rtfixture.img --run alpha beta | tr -d '\r' | tr '\n' ' ')
check "run: start-up order, heap before constructors, TLS, game arguments" \
	"STAGE nninitStartup STAGE init STAGE nnMain MAIN startup=1 init=1 tls=1 argc=3 last_argument=beta STAGE exit exit=0" "$r"

# File systems: rom/ was put in place above; save/ and temp/ do not exist yet and the runtime creates them.
DIRS="--rom $D/rom --save $D/save --temp $D/temp"
r=$(run rtfixture.img $DIRS --call-entry 12)
check "runtime: nn::fs on host directories" "ENTRY_RETURN=1" "$r"
check "runtime: save data lands in the --save directory" "saved by the fixture" "$(on_target "cat save/character.d2s" 2>&1)"
check "runtime: the ROM directory is left as it was" "data/hello.txt" "$(on_target "find rom -type f" 2>&1 | tr '\n' ' ')"
r=$(run rtfixture.img $DIRS --call-entry 13)
check "runtime: C library paths go through the mounts" "ENTRY_RETURN=1" "$r"
check "runtime: stdio output lands in the --temp directory" "line 2" "$(on_target "cat temp/c.txt" 2>&1)"
r=$(run rtfixture.img $DIRS --trace --call-entry 13)
check "trace: file system calls are reported" "TRACE fs fopen /etc/passwd -> No such file or directory" "$r"
r=$(run rtfixture.img --save $D/save --temp $D/temp --call-entry 12)
check "runtime: a mount without its directory names the option" "pass --rom <directory> to the loader" "$r"
r=$(run rtfixture.img --call-entry 14)
check "runtime: time, environment, account, network, expanded heap, display" "ENTRY_RETURN=1" "$r"
r=$(run rtfixture.img --aoc $D/aoc --trace --call-entry 28)
check "runtime: nn::aoc lists installed add-on content from .cnmt" "ENTRY_RETURN=1" "$r"
check "trace: nn::aoc reports discovered content count" "TRACE aoc dir=" "$r"
r=$(run rtfixture.img --call-entry 15)
check "run: a renderer function looked up by name and missing names itself" "UNRESOLVED_CALL symbol=nvnFixtureOther return_address=image+0x" "$r"
check "run: missing renderer function exit code" "exit=70" "$r"
r=$(run rtfixture.img --call-entry 16)
check "renderer: textures, pools, samplers, events, syncs, window, state objects" "ENTRY_RETURN=1" "$r"
r=$(run rtfixture.img --dump-commands $D/commands.txt --call-entry 17)
check "renderer: commands are recorded into the game's memory and carried out on submit" "ENTRY_RETURN=1" "$r"
r=$(on_target "cat commands.txt" 2>&1 | tr '\n' ' ')
check "renderer: the command dump names what was submitted" "PushDebugGroup 0 \"fixture pass\"   SetScissor 0 200000001 1e000000280" "$r"
check "renderer: the command dump keeps draw arguments" "DrawArrays 4 300000000" "$r"
r=$(run rtfixture.img --call-entry 18)
check "renderer: presenting keeps the display's pace" "ENTRY_RETURN=1" "$r"
r=$(run rtfixture.img --frames 2 --call-entry 18)
check "renderer: --frames leaves after that many presents" "FRAME_LIMIT frames=2 exit=0" "$(echo "$r" | tr '\n' ' ')"
r=$(run rtfixture.img --call-entry 19)
check "renderer: a command outside a recording is reported" "runtime: nvnCommandBufferDrawArrays outside BeginRecording/EndRecording" "$r"
r=$(run rtfixture.img --call-entry 20)
check "renderer: submitting a finalized handle is reported" "runtime: nvnQueueSubmitCommands: handle 0 is not a recorded command list" "$r"
r=$(run rtfixture.img $DIRS --trace --call-entry 21)
check "runtime: one handheld, style filtering and local profile" "ENTRY_RETURN=1" "$r"
case "$where" in
"on the Brick"*) check "controller: reads the Brick evdev device" "PAD connected=1" "$r" ;;
esac
on_target 'cp save/.offline-uuid id-before'
r=$(run rtfixture.img $DIRS --call-entry 21)
check "runtime: reopens local profile" "ENTRY_RETURN=1" "$r"
check "runtime: profile persists across runs" "unchanged" "$(on_target 'cmp id-before save/.offline-uuid && echo unchanged')"
r=$(run rtfixture.img --call-entry 22)
check "runtime: eventfd, select readiness, close and offline errors" "ENTRY_RETURN=1" "$r"
r=$(run rtfixture.img --trace --call-entry 23)
check "runtime: audio output discovery and parameters" "ENTRY_RETURN=1" "$r"
case "$where" in
"on the Brick"*) check "audio: callback returns both buffers in order" "AUDIO released=2" "$r" ;;
esac
r=$(run rtfixture.img --call-entry 24)
check "runtime: offline resolution and independent notification queues" "ENTRY_RETURN=1" "$r"
r=$(run rtfixture.img --call-entry 25)
check "runtime: borrowed media buffers retain their selected range" "ENTRY_RETURN=1" "$r"
r=$(run rtfixture.img --call-entry 26)
check "runtime: media range overflow is rejected" "movie::Buffer: range 9+24 exceeds capacity 32" "$r"
r=$(run rtfixture.img --call-entry 27)
check "renderer: upload, masked clears, pitched readback and replay" "ENTRY_RETURN=1" "$r"
r=$(run fixture.img --unused)
check "load: runtime functions the module does not import are listed" "UNUSED nvnBootstrapLoader" "$r"
case "$r" in
*"UNUSED memcpy"*) echo "FAIL load: an imported runtime function is listed as unused"; fail=1 ;;
*) echo "ok   load: an imported runtime function is not listed as unused" ;;
esac
cleanup

# --- the real game module, when it has been extracted (qemu-user on this host) ---
if [ -f game/img/main.img ] && [ -x "$QEMU" ]; then
	r=$("$QEMU" -L "$QEMU_SYSROOT" $OUT/nsoload game/img/main.img --unresolved 2>&1)
	case "$r" in
	*"UNRESOLVED _ZN2nn2os"* | *"UNRESOLVED _ZNK2nn2os"* | *"UNRESOLVED _ZN2nn3mem"* | *"UNRESOLVED _ZNK2nn3mem"* | *"UNRESOLVED nnos"*)
		echo "FAIL game: nn::os / nn::mem imports left unresolved"
		echo "$r" | grep -E 'UNRESOLVED (_ZNK?2nn(2os|3mem)|nnos)' | sed 's/^/       /'
		fail=1
		;;
	*"IMPORTS self="*) echo "ok   game: every nn::os / nn::mem import is bound" ;;
	*)
		echo "FAIL game: module did not load"
		echo "       $r"
		fail=1
		;;
	esac
	# A runtime entry the game does not import is a mistyped name, bound to nothing.
	r=$("$QEMU" -L "$QEMU_SYSROOT" $OUT/nsoload game/img/main.img --unused 2>&1)
	case "$r" in
	*"UNUSED "*)
		echo "FAIL game: runtime functions the game does not import"
		echo "$r" | grep '^UNUSED ' | sed 's/^/       /'
		fail=1
		;;
	*"IMPORTS self="*) echo "ok   game: every runtime function is one the game imports" ;;
	*) echo "FAIL game: module did not load"; fail=1 ;;
	esac
	# The renderer's functions are bound by name while the game runs, so a mistyped one would simply never
	# be asked for. Every name the runtime offers has to be one of the names in the game.
	names=$(mktemp)
	strings -a game/img/main.img | grep '^nvn[A-Z]' | sort -u >"$names"
	missing=$(grep -oh 'N("nvn[A-Za-z0-9]*"' runtime/nvn.c runtime/nvncmd.c | sed 's/^N("//; s/"$//' | sort -u |
		grep -vxF -f "$names" | tr '\n' ' ')
	rm -f "$names"
	check "game: every renderer function of the runtime is one the game looks up" "none" "${missing:-none}"
	# The extracted image configures the handheld before opening local wakeups and querying audio.
	if [ -f game/update/romfs/data/.build.config ]; then
		G=$(mktemp -d)
		r=$( (timeout 60 "$QEMU" -L "$QEMU_SYSROOT" $OUT/nsoload game/img/main.img --rom game/update/romfs \
			--save "$G/save" --temp "$G/temp" --frames 2 --no-video --dump-frame "$G/ui.ppm" --dump-shaders "$G" --dump-commands "$G/commands.txt" --trace --run 2>&1) | tr '\n' ' ')
		check "game: nnMain is entered" "STAGE nninitStartup STAGE init STAGE nnMain" "$r"
		check "game: the ROM is mounted and the data archives open" "TRACE fs OpenFile \$:/data/.build.config -> 0x0" "$r"
		check "game: the build configuration is read from the archives" "<BUILD>" "$r"
		check "game: save data is mounted" "TRACE fs Mount save -> 0x0" "$r"
		check "game: the graphics device and the window are created" "TRACE nvn WindowInitialize 1600x900 textures=3 interval=2" "$r"
		# Repeated stage loads share one content-addressed file pair. Verify every logged size.
		if printf '%s' "$r" | python3 -c '
import pathlib, re, sys
root = pathlib.Path(sys.argv[1])
loads = re.findall(r"TRACE nvn shader ([0-9a-f]{16}) code=(0x[0-9a-f]+) control=(0x[0-9a-f]+)", sys.stdin.buffer.read().decode("latin1"))
ids = {name for name, _, _ in loads}
print(f"shader loads: {len(loads)}, unique: {len(ids)}")
if len(loads) < 80 or len(ids) < 68:
    sys.exit(1)
for name, code, control in loads:
    for suffix, size in ((".code", code), (".control", control)):
        if not (root / (name + suffix)).stat().st_size == int(size, 16) > 0:
            sys.exit(1)
' "$G"; then
			echo "ok   game: shader loads and dumped code/control pairs"
		else
			echo "FAIL game: shader loads or dumped code/control pairs"
			fail=1
		fi
		check "game: texture uploads are submitted to the queue" "CopyBufferToTexture" "$(grep -m1 -o CopyBufferToTexture "$G/commands.txt" 2>&1)"
		check "game: handheld is requested" "TRACE hid handheld requested=1 styles=3" "$r"
		check "game: nonblocking wakeup is opened" "TRACE wake EventFd flags=4" "$r"
		check "game: start-up reaches audio" "TRACE audio ListAudioOuts available=" "$r"
		check "game: name resolution stays offline" "TRACE nsd offline" "$r"
		check "game: local notification queue starts" "TRACE friends NotificationQueue initialized" "$r"
		check "game: movie allocator is registered" "TRACE movie SetAllocator" "$r"
		check "game: extractor opens a game stream" "TRACE movie client stream bytes=" "$r"
		check "game: texture upload executes" "TRACE nvn transfer CopyBufferToTexture" "$r"
		check "game: the application presents twice" "FRAME_LIMIT frames=2" "$r"
		check "game: interface draw calls are executed" "TRACE nvn UI quads=" "$r"
		rm -rf "$G"
		# Brick Edition checks: --overlay VFS isolation, --res 1024x768 native 4:3, --brick preset + brick-mod
		if [ -f brick-mod/mods/brick/brick.mpq/modinfo.json ]; then
			B=$(mktemp -d)
			rb=$( (timeout 60 "$QEMU" -L "$QEMU_SYSROOT" $OUT/nsoload game/img/main.img --rom game/update/romfs \
				--overlay brick-mod --save "$B/save" --temp "$B/temp" --brick --frames 2 \
				--dump-frame "$B/brick1024.ppm" --trace --run 2>&1) | tr '\n' ' ')
			check "brick: native 4:3 swapchain 1024x768" "TRACE nvn WindowInitialize 1024x768 textures=3" "$rb"
			check "brick: telemetry disabled at registration" "TRACE patch Telemetry.Enabled default=0" "$rb"
			check "brick: overlay serves brick-mod modinfo.json" "TRACE fs OpenFile \$:/mods/brick/brick.mpq/modinfo.json -> 0x0" "$rb"
			check "brick: overlay serves 4:3 console profile" "TRACE fs OpenFile \$:/mods/brick/brick.mpq/data/global/ui/Layouts/Controller/_profileConsoleHD.json -> 0x0" "$rb"
			check "brick: Settings.json auto-seeded" "TRACE seeded $B/save/Settings/Settings.json" "$rb"
			check "brick: presents 2 frames cleanly" "FRAME_LIMIT frames=2" "$rb"
			hdr=$(head -n 2 "$B/brick1024.ppm" 2>/dev/null | tr '\n' ' ')
			check "brick: dumped frame is native 1024x768" "P6 1024 768" "$hdr"
			rm -rf "$B"
		fi
	else
		echo "skip game start-up: game/update/romfs not present"
	fi
else
	echo "skip game: game/img/main.img or $QEMU not present"
fi

[ $fail -eq 0 ] && echo "ALL PASS (loader checks ran $where)" || echo "FAILURES (loader checks ran $where)"
exit $fail
