// Standalone host + aarch64 microbenchmark for BC1/BC3/BC4/BC5/BC7 block-linear
// deswizzle + decode throughput using runtime/blocks.c.
//
// Host build:
//   gcc -O2 -std=gnu11 -Wall -Wextra -Iruntime bench/tex_bench.c runtime/blocks.c -lm -o out/host/tex_bench
// AArch64 build:
//   aarch64-linux-gnu-gcc -O2 -std=gnu11 -march=armv8-a+crc+simd -mcpu=cortex-a53 -Wall -Wextra -Iruntime bench/tex_bench.c runtime/blocks.c -lm -o out/tex_bench
#define _POSIX_C_SOURCE 200809L
#include "blocks.h"
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

enum {
	FMT_BC1 = 66,
	FMT_BC3 = 68,
	FMT_BC4 = 73,
	FMT_BC5 = 75,
	FMT_BC7 = 77,
};

typedef struct {
	const char *name;
	unsigned format;
	unsigned block_bytes;
} BcFormat;

static const BcFormat bc_formats[] = {
	{"BC1", FMT_BC1, 8},
	{"BC3", FMT_BC3, 16},
	{"BC4", FMT_BC4, 8},
	{"BC5", FMT_BC5, 16},
	{"BC7", FMT_BC7, 16},
};

static double now_ms(void) {
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (double)ts.tv_sec * 1e3 + (double)ts.tv_nsec * 1e-6;
}

// Tegra X1 block-linear GOB swizzle formula (identical to runtime/gputex.c).
static inline size_t swizzled(size_t x, size_t y, size_t pitch, unsigned block_height) {
	size_t at = (y / (8 * block_height)) * pitch * 8 * block_height +
				(x / 64) * 512 * block_height +
				(y / 8 % block_height) * 512;
	return at + (x & 32) * 8 + (y & 6) * 32 + (x & 16) * 2 + (y & 1) * 16 + (x & 15);
}

static unsigned choose_block_height(size_t block_rows) {
	unsigned bh = 16;
	while (bh > 1 && block_rows <= (size_t)bh * 4) bh >>= 1;
	return bh;
}

static size_t aligned_up(size_t v, size_t align) {
	return (v + align - 1) & ~(align - 1);
}

static uint64_t xorshift64(uint64_t *s) {
	uint64_t x = *s;
	x ^= x << 13;
	x ^= x >> 7;
	x ^= x << 17;
	return *s = x;
}

// Fill buffer with deterministic pseudo-random valid BC blocks (for BC7, ensure non-zero mode bit).
static void fill_bc_data(uint8_t *buf, size_t size, unsigned format, uint64_t seed) {
	uint64_t s = seed ? seed : 0x123456789abcdef0ull;
	for (size_t i = 0; i < size; i += 8) {
		uint64_t v = xorshift64(&s);
		size_t n = size - i < 8 ? size - i : 8;
		memcpy(buf + i, &v, n);
	}
	if (format == FMT_BC7) {
		for (size_t i = 0; i + 16 <= size; i += 16) {
			if (buf[i] == 0) buf[i] = 0x10; // valid BC7 mode 4
		}
	}
}

typedef struct {
	unsigned width, height;
	unsigned format;
	unsigned block_bytes;
	size_t pitch;
	unsigned block_height;
	size_t swizzled_size;
	size_t linear_size;
	uint8_t *swizzled_data;
} TexItem;

static void tex_init(TexItem *t, unsigned w, unsigned h, unsigned fmt, unsigned bbytes, uint64_t seed) {
	size_t cols = (w + 3) / 4;
	size_t rows = (h + 3) / 4;
	size_t row_bytes = cols * bbytes;
	unsigned bh = choose_block_height(rows);
	size_t pitch = aligned_up(row_bytes, 64);
	size_t gob_rows = aligned_up(rows, 8 * bh);
	size_t swz_size = pitch * gob_rows;

	t->width = w;
	t->height = h;
	t->format = fmt;
	t->block_bytes = bbytes;
	t->pitch = pitch;
	t->block_height = bh;
	t->swizzled_size = swz_size;
	t->linear_size = cols * rows * bbytes;
	t->swizzled_data = calloc(1, swz_size);
	if (!t->swizzled_data) {
		fprintf(stderr, "tex_bench: out of memory (%zu bytes)\n", swz_size);
		exit(1);
	}

	uint8_t *lin = malloc(t->linear_size);
	if (!lin) exit(1);
	fill_bc_data(lin, t->linear_size, fmt, seed);

	// Swizzle linear BC blocks into block-linear layout.
	for (size_t by = 0; by < rows; by++) {
		for (size_t bx = 0; bx < cols; bx++) {
			size_t at = swizzled(bx * bbytes, by, pitch, bh);
			memcpy(t->swizzled_data + at, lin + (by * cols + bx) * bbytes, bbytes);
		}
	}
	free(lin);
}

// Deswizzle + decode one texture (matches gputex.c block-by-block path).
static uint64_t decode_tex_swizzled(const TexItem *t, uint8_t *lin_scratch, uint8_t *rgba_out) {
	size_t cols = (t->width + 3) / 4;
	size_t rows = (t->height + 3) / 4;
	unsigned bb = t->block_bytes;
	for (size_t by = 0; by < rows; by++) {
		for (size_t bx = 0; bx < cols; bx++) {
			size_t at = swizzled(bx * bb, by, t->pitch, t->block_height);
			memcpy(lin_scratch + (by * cols + bx) * bb, t->swizzled_data + at, bb);
		}
	}
	if (!blocks_decode_rgba(rgba_out, (size_t)t->width * 4, lin_scratch, t->linear_size,
							t->width, t->height, t->format)) {
		fprintf(stderr, "tex_bench: blocks_decode_rgba failed (fmt=%u %ux%u)\n", t->format, t->width, t->height);
		exit(1);
	}
	// Sample 8 bytes into a lightweight checksum to prevent dead-code elimination.
	uint64_t sum = 0;
	size_t out_bytes = (size_t)t->width * t->height * 4;
	for (size_t i = 0; i < out_bytes; i += 257) sum = sum * 131 + rgba_out[i];
	return sum;
}

static void bench_format(const BcFormat *f, int reps) {
	TexItem t;
	tex_init(&t, 256, 256, f->format, f->block_bytes, 0x9e3779b9ull ^ f->format);
	uint8_t *lin = malloc(t.linear_size);
	uint8_t *rgba = malloc(256u * 256u * 4u);
	if (!lin || !rgba) exit(1);

	// Warmup
	uint64_t chk = decode_tex_swizzled(&t, lin, rgba);

	double t0 = now_ms();
	for (int i = 0; i < reps; i++) chk ^= decode_tex_swizzled(&t, lin, rgba);
	double elapsed = now_ms() - t0;

	double in_mb = (double)t.linear_size * reps / (1024.0 * 1024.0);
	double out_mb = (double)(256u * 256u * 4u) * reps / (1024.0 * 1024.0);
	double secs = elapsed / 1000.0;
	printf("FORMAT %-3s 256x256 x%-3d  ms=%7.2f  in_MBps=%7.1f  out_MBps=%7.1f  chk=%016llx\n",
		   f->name, reps, elapsed, in_mb / secs, out_mb / secs, (unsigned long long)chk);

	free(rgba);
	free(lin);
	free(t.swizzled_data);
}

int main(int argc, char **argv) {
	int iters = 1;
	for (int i = 1; i < argc; i++) {
		if (!strcmp(argv[i], "--iters") && i + 1 < argc) {
			iters = atoi(argv[++i]);
			if (iters < 1) iters = 1;
		}
	}

	printf("=== tex_bench: per-format 256x256 block-linear deswizzle + BC decode ===\n");
	for (size_t i = 0; i < sizeof(bc_formats) / sizeof(bc_formats[0]); i++) {
		bench_format(&bc_formats[i], 32);
	}

	// 500 representative textures matching texlist2.txt distribution:
	// Sizes: 275 x 256x256 (55%), 175 x 128x128 (35%), 50 x 64x64 (10%)
	// Formats: 83% BC3, 11% BC4, 2% BC1, 2% BC5, 2% BC7
	enum { N_TEX = 500 };
	TexItem *suite = calloc(N_TEX, sizeof *suite);
	if (!suite) exit(1);

	size_t total_in = 0, total_out = 0;
	for (int i = 0; i < N_TEX; i++) {
		unsigned w = i < 275 ? 256 : (i < 450 ? 128 : 64);
		unsigned h = w;
		int m = i % 100;
		const BcFormat *f = (m < 83) ? &bc_formats[1] : // BC3
							(m < 94) ? &bc_formats[2] : // BC4
							(m < 96) ? &bc_formats[0] : // BC1
							(m < 98) ? &bc_formats[3] : // BC5
									   &bc_formats[4];  // BC7
		tex_init(&suite[i], w, h, f->format, f->block_bytes, 0x517cc1b727220a95ull + (uint64_t)i);
		total_in += suite[i].linear_size;
		total_out += (size_t)w * h * 4;
	}

	uint8_t *lin = malloc(256u * 256u); // >= max linear BC size (64 KiB)
	uint8_t *rgba = malloc(256u * 256u * 4u);
	if (!lin || !rgba) exit(1);

	// Warmup first 10 textures
	uint64_t chk = 0;
	for (int i = 0; i < 10; i++) chk ^= decode_tex_swizzled(&suite[i], lin, rgba);

	double t0 = now_ms();
	for (int it = 0; it < iters; it++) {
		for (int i = 0; i < N_TEX; i++) {
			chk ^= decode_tex_swizzled(&suite[i], lin, rgba);
		}
	}
	double elapsed = now_ms() - t0;
	double per_suite_ms = elapsed / iters;
	double in_mb = (double)total_in * iters / (1024.0 * 1024.0);
	double out_mb = (double)total_out * iters / (1024.0 * 1024.0);
	double secs = elapsed / 1000.0;

	printf("=== tex_bench: 500-texture texlist2 suite (275x256 + 175x128 + 50x64) ===\n");
	printf("SUITE500 textures=%d iters=%d total_ms=%.2f in_MB=%.2f out_MB=%.2f in_MBps=%.1f out_MBps=%.1f tex_per_s=%.1f chk=%016llx\n",
		   N_TEX, iters, per_suite_ms, (double)total_in / (1024.0 * 1024.0), (double)total_out / (1024.0 * 1024.0),
		   in_mb / secs, out_mb / secs, (double)(N_TEX * iters) / secs, (unsigned long long)chk);

	for (int i = 0; i < N_TEX; i++) free(suite[i].swizzled_data);
	free(suite);
	free(rgba);
	free(lin);
	return 0;
}
