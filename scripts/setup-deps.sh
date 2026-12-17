#!/bin/sh
# setup-deps.sh: populate arch-independent OpenGL ES / EGL / KHR / SDL2 headers into sysroot/include/
# for ARM64 cross-compilation without exposing host x86_64 glibc headers to aarch64-linux-gnu-gcc.
#
# Usage:
#   sh scripts/setup-deps.sh
set -eu
cd "$(dirname "$0")/.."

INC=sysroot/include
mkdir -p "$INC"

# 1. Khronos GLES3 / GLES2 / EGL / KHR headers (from host /usr/include when installed)
for d in EGL GLES2 GLES3 KHR; do
	if [ ! -d "$INC/$d" ]; then
		if [ -d "/usr/include/$d" ]; then
			cp -a "/usr/include/$d" "$INC/$d"
		else
			echo "missing /usr/include/$d — install libegl-dev and libgles-dev (e.g. apt-get install libegl-dev libgles-dev)" >&2
			exit 1
		fi
	fi
done

# 2. Upstream SDL2 headers (arch-independent include/ directory from official release tarball)
SDL_VER=${SDL2_VERSION:-2.32.2}
if [ ! -f "$INC/SDL2/SDL.h" ]; then
	echo "Fetching SDL2 $SDL_VER headers..."
	tmp=$(mktemp -d)
	trap 'rm -rf "$tmp"' EXIT
	curl -fsSL "https://github.com/libsdl-org/SDL/archive/refs/tags/release-${SDL_VER}.tar.gz" -o "$tmp/sdl2.tar.gz"
	tar -C "$tmp" -xzf "$tmp/sdl2.tar.gz" "SDL-release-${SDL_VER}/include"
	mkdir -p "$INC/SDL2"
	cp -a "$tmp/SDL-release-${SDL_VER}/include/"*.h "$INC/SDL2/"
fi

echo "Headers ready in $INC:"
ls -1 "$INC"
