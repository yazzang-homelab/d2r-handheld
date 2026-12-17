#!/bin/sh
# deploy.sh: install the native runtime, translated shaders, device UI overlay, optional AOC metadata,
# and muOS Ports launcher onto a Trimui Brick or Anbernic RG34XXSP.
#
# Usage:
#   ADB_SERIAL=<serial> DEVICE=brick|rg34 sh port/deploy.sh
#   DEVICE=brick|rg34 sh port/deploy.sh <user@host>
#
# Environment variables:
#   DEVICE           brick (default, /mnt/mmc) or rg34 (TF2 /mnt/sdcard ONLY; never touches RG34 /mnt/mmc)
#   ADB_SERIAL       deploy over USB ADB instead of SSH (use ANDROID_ADB_SERVER_PORT if needed)
#   D2R_SHADERS      directory of translated *.glsl shaders (default: game/shaders/glsl)
#   OVERLAY_DIR      local overlay dir (default: brick-mod for brick, rg34-mod for rg34)
#   AOC_DIR          optional unpacked Switch Add-On Content (.cnmt) dir (default: game/aoc)
#   SSH_KNOWN_HOSTS  known_hosts path for SSH mode (default: ~/.ssh/known_hosts)
set -eu
cd "$(dirname "$0")/.."

device=${DEVICE:-brick}
case "$device" in
brick)
	base=${PORT_ROOT:-/mnt/mmc/ports/d2r-brick}
	roms_ports=${ROMS_PORTS:-/mnt/mmc/ROMS/Ports}
	overlay=${OVERLAY_DIR:-brick-mod}
	;;
rg34)
	# Always target TF2 (/mnt/sdcard) on RG34XXSP; never write to TF1 (/mnt/mmc).
	base=${PORT_ROOT:-/mnt/sdcard/ports/d2r-brick}
	roms_ports=${ROMS_PORTS:-/mnt/sdcard/ROMS/Ports}
	overlay=${OVERLAY_DIR:-rg34-mod}
	;;
*)
	echo "unsupported DEVICE=$device (expected: brick or rg34)" >&2
	exit 2
	;;
esac

target=${1:-}
shaders=${D2R_SHADERS:-game/shaders/glsl}
aoc_dir=${AOC_DIR:-game/aoc}
known=${SSH_KNOWN_HOSTS:-$HOME/.ssh/known_hosts}
ssh_opts="-o BatchMode=yes -o ConnectTimeout=10 -o StrictHostKeyChecking=accept-new -o UserKnownHostsFile=$known"
launcher="port/Diablo II Resurrected.sh"

if [ -z "${ADB_SERIAL:-}" ] && [ -z "$target" ]; then
	echo "usage: ADB_SERIAL=<serial> [DEVICE=brick|rg34] sh port/deploy.sh" >&2
	echo "   or: [DEVICE=brick|rg34] sh port/deploy.sh <user@host>" >&2
	exit 2
fi

[ -x out/nsoload ] || { echo "build out/nsoload first (make)"; exit 1; }
sh -n "$launcher"

if [ -n "${ADB_SERIAL:-}" ]; then
	on() { adb -s "$ADB_SERIAL" shell "$1"; }
	put() { adb -s "$ADB_SERIAL" push --sync "$@" >/dev/null; }
	checked=$(on "mkdir -p '$base/bin/lib' '$base/game/glsl' '$base/save' '$base/temp' '$base/scache' '$roms_ports' &&
		test -s '$base/game/main.img' && test -d '$base/game/romfs/data' && ! pidof nsoload >/dev/null &&
		([ ! -x '$base/bin/nsoload' ] || cp -p '$base/bin/nsoload' '$base/bin/nsoload.prev') && echo ready" | tr -d '\r')
	case "$checked" in *ready) ;; *) echo "game data missing on $base, or nsoload is running"; exit 1 ;; esac

	put out/nsoload "$base/bin/nsoload"
	if [ -f out/lib/libc++.so.1 ]; then
		put out/lib/libc++.so.1 out/lib/libc++abi.so.1 out/lib/libunwind.so.1 "$base/bin/lib/"
	fi
	if [ -d "$shaders" ] && ls "$shaders"/*.glsl >/dev/null 2>&1; then
		put "$shaders/." "$base/game/glsl/"
	fi
	if [ -d "$overlay" ]; then
		tmp_tar=$(mktemp /tmp/d2r-overlay.XXXXXX.tar.gz)
		trap 'rm -f "$tmp_tar"' EXIT
		tar -czf "$tmp_tar" "$overlay"
		adb -s "$ADB_SERIAL" push "$tmp_tar" /tmp/d2r-overlay.tar.gz >/dev/null
		on "rm -rf '$base/$overlay.new' && mkdir -p '$base/$overlay.new' &&
			gzip -dc /tmp/d2r-overlay.tar.gz | tar -C '$base/$overlay.new' -xf - &&
			rm -rf '$base/$overlay' && mv '$base/$overlay.new/$overlay' '$base/$overlay' &&
			rm -rf '$base/$overlay.new' /tmp/d2r-overlay.tar.gz"
	fi
	if [ -d "$aoc_dir" ]; then
		on "mkdir -p '$base/game/aoc'"
		put "$aoc_dir/." "$base/game/aoc/"
	fi
	put "$launcher" "$roms_ports/"
	on "chmod +x '$base/bin/nsoload' '$roms_ports/Diablo II Resurrected.sh' && sync && sha256sum '$base/bin/nsoload'"
	echo "deployed ($device) to ADB $ADB_SERIAL:$base"
	exit 0
fi

ssh $ssh_opts "$target" "mkdir -p '$base/bin/lib' '$base/game/glsl' '$base/save' '$base/temp' '$base/scache' '$roms_ports' &&
	test -s '$base/game/main.img' && test -d '$base/game/romfs/data' && ! pidof nsoload >/dev/null &&
	([ ! -x '$base/bin/nsoload' ] || cp -p '$base/bin/nsoload' '$base/bin/nsoload.prev')"
rsync -e "ssh $ssh_opts" -t out/nsoload "$target:$base/bin/nsoload"
if [ -f out/lib/libc++.so.1 ]; then
	rsync -e "ssh $ssh_opts" -t out/lib/libc++.so.1 out/lib/libc++abi.so.1 out/lib/libunwind.so.1 "$target:$base/bin/lib/"
fi
if [ -d "$shaders" ] && ls "$shaders"/*.glsl >/dev/null 2>&1; then
	rsync -e "ssh $ssh_opts" -rt "$shaders/" "$target:$base/game/glsl/"
fi
if [ -d "$overlay" ]; then
	rsync -e "ssh $ssh_opts" -rt --delete "$overlay/" "$target:$base/$overlay/"
fi
if [ -d "$aoc_dir" ]; then
	rsync -e "ssh $ssh_opts" -rt "$aoc_dir/" "$target:$base/game/aoc/"
fi
rsync -e "ssh $ssh_opts" -t "$launcher" "$target:$roms_ports/"
ssh $ssh_opts "$target" "chmod +x '$base/bin/nsoload' '$roms_ports/Diablo II Resurrected.sh' && sync && sha256sum '$base/bin/nsoload'"
echo "deployed ($device) to $target:$base"
