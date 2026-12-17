# d2r-handheld — ARM64 cross-build for muOS Linux handhelds
# (Trimui Brick: Allwinner A133P / PowerVR GE8300; Anbernic RG34XXSP: Allwinner H700 / Mali-G31).
# Run `make deps` once to populate sysroot/include with Khronos GLES3/EGL and SDL2 headers.

CROSS   ?= aarch64-linux-gnu-
CC      := $(CROSS)gcc
SYSROOT := sysroot
OUT     := out

ARCH    := -march=armv8-a+crc+simd -mcpu=cortex-a53 -mno-outline-atomics
CFLAGS  := -O2 -std=gnu11 $(ARCH) -Wall -Wextra
# The device libraries were built against a newer glibc than the host cross toolchain ships.
DEVLIBS := -L$(SYSROOT)/lib -Wl,-rpath-link,$(SYSROOT)/lib -Wl,--allow-shlib-undefined -Wl,--as-needed

all: $(OUT)/nsoload

bench: $(OUT)/gpubench $(OUT)/vkprobe

deps:
	sh scripts/setup-deps.sh

# The loader finds libc++ (needed by modules that import the C++ standard library) in lib/ next to itself.
# DT_RPATH rather than DT_RUNPATH: it also covers the libraries libc++ itself depends on.
RUNTIME := runtime/os.c runtime/mem.c runtime/libc.c runtime/fs.c runtime/device.c runtime/nvn.c runtime/nvncmd.c \
		runtime/services.c runtime/wake.c runtime/audio.c runtime/opus.c runtime/movie.c runtime/film.c runtime/nvncopy.c runtime/display.c \
		runtime/blocks.c runtime/sprites.c runtime/nvnobj.c runtime/gl.c runtime/gpu.c runtime/gputex.c runtime/gputrace.c
CXXLIBS := libc++.so.1 libc++abi.so.1 libunwind.so.1

$(OUT)/nsoload: loader/nsoload.c $(RUNTIME) runtime/rt.h runtime/sync.h runtime/nvn.h runtime/nvncmd.h runtime/gl.h runtime/gpu.h runtime/glctx.h runtime/gputex.h runtime/gputrace.h runtime/pad.h runtime/display.h runtime/film.h runtime/blocks.h third_party/bcdec/bcdec.h | $(OUT)
	$(CC) $(CFLAGS) -I$(SYSROOT)/include -pthread loader/nsoload.c $(RUNTIME) -o $@ -Wl,--disable-new-dtags -Wl,-rpath,'$$ORIGIN/lib' -lm -ldl
	@if [ -d third_party/libcxx/usr/lib/aarch64-linux-gnu ]; then \
		mkdir -p $(OUT)/lib; \
		for f in $(CXXLIBS); do \
			[ -e third_party/libcxx/usr/lib/aarch64-linux-gnu/$$f ] && cp -L third_party/libcxx/usr/lib/aarch64-linux-gnu/$$f $(OUT)/lib/$$f; \
		done; \
	fi

$(OUT)/gpubench: bench/gpubench.c | $(OUT)
	$(CC) $(CFLAGS) -I$(SYSROOT)/include $< -o $@ $(DEVLIBS) -lSDL2 -lGLESv2 -lm

$(OUT)/vkprobe: bench/vkprobe.c | $(OUT)
	$(CC) $(CFLAGS) -I$(SYSROOT)/include $< -o $@ $(DEVLIBS) -lvulkan

# Synthetic Switch-layout modules: ELF -> NSO0 -> unpacked image, exercising the same path as a real module.
# fixture covers the loader itself, rtfixture the runtime behind the imports and the start-up sequence.
FIXTURE_CC = $(CC) -O1 $(ARCH) -fPIC -ffreestanding -fno-builtin -fno-asynchronous-unwind-tables -nostdlib -shared \
		-Wl,-T,tests/fixture.ld -Wl,--hash-style=sysv -Wl,--build-id=none -Wl,-z,norelro

$(OUT)/fixture.elf: tests/fixture.c tests/fixture_start.S tests/fixture.ld | $(OUT)
	$(FIXTURE_CC) tests/fixture_start.S tests/fixture.c -o $@

$(OUT)/rtfixture.elf: tests/rtfixture.c tests/fixture_start.S tests/fixture.ld | $(OUT)
	$(FIXTURE_CC) -Wl,-init,fixture_init tests/fixture_start.S tests/rtfixture.c -o $@

$(OUT)/%.nso: $(OUT)/%.elf tests/mknso.py tools/nsotool.py
	python3 tests/mknso.py $< $@

$(OUT)/%.img: $(OUT)/%.nso tools/nsotool.py
	python3 tools/nsotool.py unpack $< $@

# Host checks for nsotool, then loader checks on the Brick (BRICK_SSH=user@host over ssh, else adb; under
# qemu-user when neither is available).
test: $(OUT)/nsoload $(OUT)/fixture.img $(OUT)/rtfixture.img
	sh tests/run.sh
	python3 tools/shader/test_mx_opt.py

$(OUT):
	mkdir -p $@

clean:
	rm -rf $(OUT)/nsoload $(OUT)/gpubench $(OUT)/vkprobe $(OUT)/fixture.* $(OUT)/rtfixture.* $(OUT)/lib

.PHONY: all bench deps test clean
.PRECIOUS: $(OUT)/%.nso
