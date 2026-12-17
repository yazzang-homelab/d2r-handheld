#!/bin/sh
# muOS Ports launcher for the native Diablo II: Resurrected runtime.
# Supports both Trimui Brick (1 GB RAM, 1024x768, TF1 /mnt/mmc/ports/d2r-brick)
# and Anbernic RG34XXSP (2 GB RAM, 720x480, TF2 /mnt/sdcard/ports/d2r-brick).
# Controls (per-device differentiated via --potion-mode / D2R_POTION_MODE):
#   Trimui Brick (brick-quick): D-pad move, L1+Y/X/B/A=Belt 1/2/3/4 (while moving), F1=Belt 1, F2=Belt 2, F1+F2=renderer toggle.
#   RG34XXSP (dpad): Left stick move, D-pad=Belt 1-4, L3+R3=renderer toggle.
#   Common: A confirm/attack, B back, X/Y skills, L2+belt=Mercenary, Start menu, Select automap.

if [ -s /mnt/sdcard/ports/d2r-brick/game/main.img ] && [ -d /mnt/sdcard/ports/d2r-brick/game/romfs/data ]; then
	PORT=/mnt/sdcard/ports/d2r-brick
else
	PORT=/mnt/mmc/ports/d2r-brick
fi
LOG="$PORT/last-run.log"

LD_LIBRARY_PATH=${LD_LIBRARY_PATH:-}
if [ -r /opt/muos/script/var/func.sh ]; then
	. /opt/muos/script/var/func.sh
fi
[ -r /opt/muos/script/var/display.sh ] && . /opt/muos/script/var/display.sh
command -v SETUP_SDL_ENVIRONMENT >/dev/null 2>&1 && SETUP_SDL_ENVIRONMENT

cd "$PORT" || exit 1

# Auto-detect native panel resolution from muOS config (fallback 1024x768).
RES=1024x768
if [ -r /opt/muos/device/config/screen/width ] && [ -r /opt/muos/device/config/screen/height ]; then
	sw=$(tr -dc '0-9' < /opt/muos/device/config/screen/width)
	sh=$(tr -dc '0-9' < /opt/muos/device/config/screen/height)
	[ -n "$sw" ] && [ -n "$sh" ] && [ "$sw" -ge 320 ] && [ "$sh" -ge 240 ] && RES="${sw}x${sh}"
fi

# Auto-detect RAM profile (>= 1.5 GB: 2 GB handheld without cold-cache/swap; < 1.5 GB: 1 GB Brick profile).
mem_total_kb=0
while read -r k v _; do
	if [ "$k" = "MemTotal:" ]; then
		mem_total_kb=$v
		break
	fi
done < /proc/meminfo

board_name=
[ -r /opt/muos/device/config/board/name ] && IFS= read -r board_name < /opt/muos/device/config/board/name || true

mkdir -p save temp scache
if [ "$mem_total_kb" -ge 1500000 ]; then
	mem_args="--asset-cache ${D2R_ASSET_CACHE_MB:-96} --texture-limit ${D2R_TEXTURE_LIMIT:-128} --vram-budget ${D2R_VRAM_BUDGET_MB:-0}"
	if [ -r "$PORT/rg34-mod/mods/brick/brick.mpq/modinfo.json" ]; then
		mem_args="$mem_args --overlay rg34-mod"
	fi
	potion_mode="${D2R_POTION_MODE:-dpad}"
	use_swap=0
else
	mem_args="--asset-cache ${D2R_ASSET_CACHE_MB:-48} --texture-limit ${D2R_TEXTURE_LIMIT:-128} --vram-budget ${D2R_VRAM_BUDGET_MB:-96}"
	if [ "${D2R_COLD_CACHE:-0}" = 1 ]; then
		mkdir -p cold
		mem_args="--cold-cache cold $mem_args"
	fi
	if [ -r "$PORT/brick-mod/mods/brick/brick.mpq/modinfo.json" ]; then
		mem_args="$mem_args --overlay brick-mod"
	fi
	case "$board_name" in
	rg34*|rg*h700*) potion_mode="${D2R_POTION_MODE:-dpad}";;
	*) potion_mode="${D2R_POTION_MODE:-brick-quick}";;
	esac
	use_swap=1
fi

# Default to Korean (ko_KR.UTF-8) for offline handheld builds; override with D2R_LANG=... or LANG=...
if [ -n "${D2R_LANG:-}" ]; then
	LANG="$D2R_LANG"
elif [ -z "${LANG:-}" ]; then
	LANG=ko_KR.UTF-8
fi
export LANG

# Memory the game does not fit in without on 1 GB devices: a swap file on the card (zram is not safe to use).
swapped=
if [ "$use_swap" = 1 ] && [ -s "$PORT/swap.bin" ] && ! grep -q "$PORT/swap.bin" /proc/swaps; then
	swapon "$PORT/swap.bin" 2>/dev/null && swapped=1
fi

G=/sys/devices/system/cpu/cpufreq/policy0/scaling_governor
old_governor=
[ -w "$G" ] && read -r old_governor < "$G" && echo performance > "$G"
restore() {
	[ -n "$old_governor" ] && echo "$old_governor" > "$G"
	[ -n "$swapped" ] && swapoff "$PORT/swap.bin" 2>/dev/null
}
trap restore EXIT INT TERM HUP

aoc_args=
if [ -d "$PORT/game/aoc" ]; then
	aoc_args="--aoc game/aoc"
fi

# Loader options of this installation, one line.
extra=
[ -r "$PORT/options" ] && read -r extra < "$PORT/options"

# Keep the governor recovery shell out of the loader's OOM priority class.
# shellcheck disable=SC2086 # the options are words
sh -c 'echo 1000 > /proc/self/oom_score_adj || exit 1; exec "$@"' loader bin/nsoload game/main.img \
	--rom game/romfs --save save --temp temp \
	--display --gpu --shaders game/glsl --shader-cache scache \
	--brick --legacy --etc2 --render-thread \
	--res "$RES" --no-vsync --present-interval 1 \
	--potion-mode "$potion_mode" \
	$mem_args \
	$aoc_args \
	$extra \
	--run > "$LOG" 2>&1
