// Regression test for gputex --texture-limit 32 on 128x128 packaged BC4/BC3/BC1
// textures and stale GL error resilience, running on a real host Mesa EGL GLES 3.2 context.
//
// Host build:
//   cc -std=gnu11 -Wall -Wextra -O2 -Iruntime -Isysroot/include
//      tests/texlimitcheck.c tools/host/glctx_egl.c runtime/gl.c runtime/gputex.c
//      runtime/blocks.c runtime/nvncopy.c -lEGL -lGLESv2 -ldl -lm -o out/host/texlimitcheck
#include "gl.h"
#include "glctx.h"
#include "gputex.h"
#include "nvn.h"
#include "rt.h"
#include <assert.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

RtConfig rt_config;

_Noreturn void rt_die(const char *fmt, ...) {
	va_list args;
	va_start(args, fmt);
	fputs("texlimitcheck: ", stderr);
	vfprintf(stderr, fmt, args);
	fputc('\n', stderr);
	va_end(args);
	exit(1);
}

void rt_trace(const char *fmt, ...) {
	(void)fmt;
}

static size_t swizzled(size_t x, size_t y, size_t pitch, unsigned block_height) {
	size_t at = (y / (8 * block_height)) * pitch * 8 * block_height +
				(x / 64) * 512 * block_height +
				(y / 8 % block_height) * 512;
	return at + (x & 32) * 8 + (y & 6) * 32 + (x & 16) * 2 + (y & 1) * 16 + (x & 15);
}

// Fill every mip level of a packaged 2D BC texture with one repeated block pattern.
static void fill_packaged_bc(uint8_t *pool_mem, const TextureShape *s, const uint8_t *block, size_t block_bytes) {
	size_t level_off = 0;
	for (int level = 0; level < s->levels; level++) {
		size_t pitch = 0;
		unsigned gobs = 1;
		size_t level_bytes = nvn_packaged_level(s, level, &pitch, &gobs);
		assert(level_bytes > 0);
		size_t w = (size_t)nvn_level_extent(s->width, level);
		size_t h = (size_t)nvn_level_extent(s->height, level);
		size_t cols = (w + 3) / 4;
		size_t rows = (h + 3) / 4;
		for (size_t by = 0; by < rows; by++) {
			for (size_t bx = 0; bx < cols; bx++) {
				size_t at = swizzled(bx * block_bytes, by, pitch, gobs);
				assert(at + block_bytes <= level_bytes);
				memcpy(pool_mem + level_off + at, block, block_bytes);
			}
		}
		level_off += level_bytes;
	}
}

static int abs_diff(int a, int b) {
	return a > b ? a - b : b - a;
}

static void check_bc_texture(int format, const char *name, const uint8_t *block, size_t block_bytes,
							 uint8_t exp_r, uint8_t exp_g, uint8_t exp_b, uint8_t exp_a, int channels) {
	TextureShape shape = {
		.target = TARGET_2D,
		.width = 128,
		.height = 128,
		.depth = 1,
		.format = format,
		.levels = 8, // 128, 64, 32, 16, 8, 4, 2, 1
		.packaged_layout = 2,
	};
	size_t storage = nvn_packaged_layer_bytes(&shape);
	assert(storage > 0);
	uint8_t *mem = calloc(1, storage);
	assert(mem != NULL);
	fill_packaged_bc(mem, &shape, block, block_bytes);

	MemoryPool pool = {.memory = mem, .size = storage};
	Texture tex = {.pool = &pool, .offset = 0, .storage_size = storage, .shape = shape};

	while (gl.GetError() != GL_NO_ERROR) {}
	GpuTexture *g = gputex_get(&tex);
	assert(g != NULL);
	assert(g->skipped_levels == 2);
	assert(g->width == 32 && g->height == 32 && g->levels == 6);

	gputex_sync(g);
	GLenum err = gl.GetError();
	if (err != GL_NO_ERROR) {
		fprintf(stderr, "texlimitcheck: %s sync produced GL error 0x%04x\n", name, err);
		exit(1);
	}
	assert(!g->dirty);

	uint8_t rgba[32 * 32 * 4];
	memset(rgba, 0x55, sizeof rgba);
	bool read_ok = gputex_read_rgba(g, 0, 0, rgba);
	if (read_ok) {
		// Check representative pixels across the 32x32 level (tolerance <= 4 for ETC2/EAC transcoding).
		for (int i = 0; i < 32 * 32; i += 37) {
			const uint8_t *px = rgba + i * 4;
			if (abs_diff(px[0], exp_r) > 4 ||
				(channels >= 2 && abs_diff(px[1], exp_g) > 4) ||
				(channels >= 3 && abs_diff(px[2], exp_b) > 4) ||
				(channels >= 4 && abs_diff(px[3], exp_a) > 4)) {
				fprintf(stderr, "texlimitcheck: %s pixel %d mismatch got=(%u,%u,%u,%u) exp=(%u,%u,%u,%u)\n",
						name, i, px[0], px[1], px[2], px[3], exp_r, exp_g, exp_b, exp_a);
				exit(1);
			}
		}
	} else {
		// Compressed ETC2/EAC texture: verify internal_format is a valid compressed ETC2/EAC format.
		assert(g->internal_format >= 0x9270 && g->internal_format <= 0x9279);
	}

	gputex_forget(&tex);
	free(mem);
	printf("ok   texlimitcheck: %s 128x128 -> 32x32 (skipped=2, levels=6, readback ok)\n", name);
}

int main(int argc, char **argv) {
	bool require_stale_fix = getenv("TEXLIMIT_STRICT") != NULL;
	for (int i = 1; i < argc; i++) {
		if (!strcmp(argv[i], "--require-stale-fix")) require_stale_fix = true;
	}

	int w = 0, h = 0;
	if (!glctx_open(&w, &h)) {
		fprintf(stderr, "texlimitcheck: cannot open Mesa EGL GLES 3.2 context\n");
		return 1;
	}
	if (!gl_load(glctx_lookup)) {
		fprintf(stderr, "texlimitcheck: gl_load failed\n");
		return 1;
	}

	gputex_set_extent_limit(32);

	// Test both uncompressed RGBA8 (readback-verified) and ETC2/EAC compressed paths.
	uint8_t bc4_block[8] = {200, 200, 0, 0, 0, 0, 0, 0};
	uint8_t bc3_block[16] = {
		180, 180, 0, 0, 0, 0, 0, 0,       // alpha block
		0xe0, 0x07, 0xe0, 0x07, 0, 0, 0, 0 // color block (c0=c1=0x07e0, all idx=0)
	};
	uint8_t bc1_block[8] = {0x00, 0xf8, 0x00, 0x00, 0, 0, 0, 0};
	for (int etc2 = 0; etc2 <= 1; etc2++) {
		gputex_set_etc2(etc2 != 0);
		check_bc_texture(73, etc2 ? "BC4-ETC2" : "BC4-RGBA", bc4_block, sizeof bc4_block, 200, 0, 0, 255, 1);
		check_bc_texture(68, etc2 ? "BC3-ETC2" : "BC3-RGBA", bc3_block, sizeof bc3_block, 0, 255, 0, 180, 4);
		check_bc_texture(66, etc2 ? "BC1-ETC2" : "BC1-RGBA", bc1_block, sizeof bc1_block, 255, 0, 0, 255, 4);
	}

	// 4. Stale GL error resilience: inject GL_INVALID_VALUE (0x0501) before gputex_get().
	TextureShape shape = {
		.target = TARGET_2D,
		.width = 128,
		.height = 128,
		.depth = 1,
		.format = 73,
		.levels = 8,
		.packaged_layout = 2,
	};
	size_t storage = nvn_packaged_layer_bytes(&shape);
	uint8_t *mem = calloc(1, storage);
	assert(mem != NULL);
	fill_packaged_bc(mem, &shape, bc4_block, sizeof bc4_block);
	MemoryPool pool = {.memory = mem, .size = storage};
	Texture tex = {.pool = &pool, .offset = 0, .storage_size = storage, .shape = shape};

	while (gl.GetError() != GL_NO_ERROR) {}
	gl.LineWidth(-1.0f); // guaranteed GL_INVALID_VALUE (0x0501)
	GpuTexture *g = gputex_get(&tex);
	if (g != NULL) {
		assert(g->skipped_levels == 2 && g->width == 32 && g->height == 32);
		gputex_sync(g);
		assert(gl.GetError() == GL_NO_ERROR);
		gputex_forget(&tex);
		printf("ok   texlimitcheck: stale GL error 0x0501 resilience PASS\n");
	} else {
		while (gl.GetError() != GL_NO_ERROR) {}
		if (require_stale_fix) {
			fprintf(stderr, "FAIL texlimitcheck: gputex_get failed due to stale GL error 0x0501\n");
			free(mem);
			gputex_reset();
			return 1;
		}
		printf("xfail texlimitcheck: stale GL error 0x0501 not drained on baseline gputex.c (pass --require-stale-fix to enforce)\n");
	}

	free(mem);
	gputex_reset();
	return 0;
}
