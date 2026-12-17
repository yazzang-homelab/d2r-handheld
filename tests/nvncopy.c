// Host test of the buffer <-> texture copies: levels, layers, strides and partial blocks at the edge.
// Built together with runtime/nvncopy.c.
#include "../runtime/nvn.h"
#include <assert.h>
#include <setjmp.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// Declared in nvn.h by the runtime as well; repeated so this test builds on its own.
void nvn_copy_texture(const Texture *src, const TextureView *sv, const int32_t sb[6], const Texture *dst, const TextureView *dv,
					  const int32_t db[6], uint32_t flags);

static jmp_buf died;
static int dying;

_Noreturn void rt_die(const char *fmt, ...) {
	va_list ap;
	va_start(ap, fmt);
	if (!dying) {
		vfprintf(stderr, fmt, ap);
		fputc('\n', stderr);
		abort();
	}
	va_end(ap);
	longjmp(died, 1);
}

#define DIES(call)                    \
	do {                              \
		dying = 1;                    \
		if (setjmp(died) == 0) {      \
			call;                     \
			assert(!"should have died"); \
		}                             \
		dying = 0;                    \
	} while (0)

static int find_format(int bytes, int width, int height) {
	for (int i = 1; i < nvn_format_count; i++)
		if (nvn_formats[i].bytes == bytes && nvn_formats[i].width == width && nvn_formats[i].height == height) return i;
	assert(!"format");
	return 0;
}

static uint8_t pool_memory[4096];
static MemoryPool pool = {(Device *)1, pool_memory, sizeof pool_memory, 0};

static Texture make(int format, int target, int w, int h, int depth, int levels, size_t size) {
	TextureShape s = {.format = format, .target = target, .width = w, .height = h, .depth = depth, .levels = levels};
	return (Texture){(Device *)1, &pool, 0x100, size, s};
}

static Texture at(int format, int target, int w, int h, int depth, int levels, ptrdiff_t offset, size_t size) {
	Texture t = make(format, target, w, h, depth, levels, size);
	t.offset = offset;
	return t;
}

static void test_texture_copies(int r8, int bc) {
	uint8_t *m = pool_memory;
	// Level 1 (4x4) of an 8x8 R8 texture at 0x000 to level 0 of a 4x4 one at 0x400: a 2x2 subregion.
	Texture a = at(r8, TARGET_2D, 8, 8, 1, 2, 0x000, 0x100), b = at(r8, TARGET_2D, 4, 4, 1, 1, 0x400, 0x100);
	memset(m, 0, sizeof pool_memory);
	for (int i = 0; i < 16; i++) m[64 + i] = (uint8_t)(i + 1);
	TextureView l1 = {.set = VIEW_LEVELS, .base_level = 1, .levels = 1};
	nvn_copy_texture(&a, &l1, (int32_t[6]){1, 2, 0, 2, 2, 1}, &b, NULL, (int32_t[6]){2, 0, 0, 2, 2, 1}, 0);
	assert(m[0x400 + 2] == 10 && m[0x400 + 3] == 11 && m[0x400 + 6] == 14 && m[0x400 + 7] == 15);
	int nonzero = 0;
	for (int i = 0; i < 16; i++) nonzero += m[0x400 + i] != 0;
	assert(nonzero == 4);

	// Compressed: the partial bottom-right block of a 10x6 texture to an inner block of a 16x16 one, and back.
	Texture c = at(bc, TARGET_2D, 10, 6, 1, 1, 0x000, 0x100), e = at(bc, TARGET_2D, 16, 16, 1, 1, 0x400, 0x100);
	memset(m, 0, sizeof pool_memory);
	for (int i = 0; i < 8; i++) m[(1 * 3 + 2) * 8 + i] = (uint8_t)(0x10 + i);
	nvn_copy_texture(&c, NULL, (int32_t[6]){8, 4, 0, 2, 2, 1}, &e, NULL, (int32_t[6]){4, 8, 0, 2, 2, 1}, 0);
	for (int i = 0; i < 8; i++) assert(m[0x400 + (2 * 4 + 1) * 8 + i] == 0x10 + i);
	memset(m, 0, 0x100);
	nvn_copy_texture(&e, NULL, (int32_t[6]){4, 8, 0, 2, 2, 1}, &c, NULL, (int32_t[6]){8, 4, 0, 2, 2, 1}, 0);
	for (int i = 0; i < 8; i++) assert(m[(1 * 3 + 2) * 8 + i] == 0x10 + i);
	nonzero = 0;
	for (int i = 0; i < 0x100; i++) nonzero += m[i] != 0;
	assert(nonzero == 8);
	// The whole of both sides: 10x6 texels are 3x2 blocks.
	memset(m + 0x400, 0, 0x100);
	for (int i = 0; i < 48; i++) m[i] = (uint8_t)(i + 1);
	Texture c2 = at(bc, TARGET_2D, 10, 6, 1, 1, 0x400, 0x100);
	nvn_copy_texture(&c, NULL, (int32_t[6]){0, 0, 0, 10, 6, 1}, &c2, NULL, (int32_t[6]){0, 0, 0, 10, 6, 1}, 0);
	assert(memcmp(m, m + 0x400, 48) == 0 && m[0x400 + 48] == 0);
	DIES(nvn_copy_texture(&c, NULL, (int32_t[6]){4, 0, 0, 2, 4, 1}, &e, NULL, (int32_t[6]){0, 0, 0, 2, 4, 1}, 0)); // neither at edge
	DIES(nvn_copy_texture(&c, NULL, (int32_t[6]){2, 0, 0, 4, 4, 1}, &e, NULL, (int32_t[6]){0, 0, 0, 4, 4, 1}, 0)); // not on a block
	DIES(nvn_copy_texture(&c, NULL, (int32_t[6]){0, 0, 0, 4, 4, 1}, &b, NULL, (int32_t[6]){0, 0, 0, 4, 4, 1}, 0)); // other blocks

	// Array layers 1..2 of one texture to slices 0..1 of a 3D one.
	Texture arr = at(r8, TARGET_2D_ARRAY, 2, 2, 3, 1, 0x000, 0x100), vol = at(r8, TARGET_3D, 2, 2, 2, 1, 0x400, 0x100);
	memset(m, 0, sizeof pool_memory);
	for (int i = 0; i < 12; i++) m[i] = (uint8_t)(i + 1);
	TextureView from1 = {.set = VIEW_LAYERS, .base_layer = 1, .layers = 2};
	nvn_copy_texture(&arr, &from1, (int32_t[6]){0, 0, 0, 2, 2, 2}, &vol, NULL, (int32_t[6]){0, 0, 0, 2, 2, 2}, 0);
	assert(memcmp(m + 4, m + 0x400, 8) == 0 && m[0x408] == 0);
	DIES(nvn_copy_texture(&arr, &from1, (int32_t[6]){0, 0, 1, 2, 2, 2}, &vol, NULL, (int32_t[6]){0, 0, 0, 2, 2, 2}, 0));
	// Within one texture: disjoint layers are fine, layers that meet are refused.
	nvn_copy_texture(&arr, NULL, (int32_t[6]){0, 0, 0, 2, 2, 1}, &arr, NULL, (int32_t[6]){0, 0, 2, 2, 2, 1}, 0);
	assert(memcmp(m, m + 8, 4) == 0);
	DIES(nvn_copy_texture(&arr, NULL, (int32_t[6]){0, 0, 0, 2, 2, 2}, &arr, &from1, (int32_t[6]){0, 0, 0, 2, 2, 2}, 0));
	DIES(nvn_copy_texture(&arr, NULL, (int32_t[6]){0, 0, 0, 2, 2, 1}, &arr, NULL, (int32_t[6]){0, 0, 0, 2, 2, 1}, 0));
	// Disjoint texels of one level, and different levels, of one texture.
	memset(m, 0, sizeof pool_memory);
	for (int i = 0; i < 64; i++) m[i] = (uint8_t)i;
	nvn_copy_texture(&a, NULL, (int32_t[6]){0, 0, 0, 4, 8, 1}, &a, NULL, (int32_t[6]){4, 0, 0, 4, 8, 1}, 0);
	for (int y = 0; y < 8; y++)
		for (int x = 0; x < 4; x++) assert(m[y * 8 + 4 + x] == y * 8 + x);
	DIES(nvn_copy_texture(&a, NULL, (int32_t[6]){0, 0, 0, 4, 4, 1}, &a, NULL, (int32_t[6]){2, 2, 0, 4, 4, 1}, 0));
	nvn_copy_texture(&a, NULL, (int32_t[6]){0, 0, 0, 4, 4, 1}, &a, &l1, (int32_t[6]){0, 0, 0, 4, 4, 1}, 0);
	for (int y = 0; y < 4; y++) assert(memcmp(m + 64 + y * 4, m + y * 8, 4) == 0);
	// Storage that overlaps without being the same texture is refused.
	Texture alias = at(r8, TARGET_2D, 4, 4, 1, 1, 0x004, 0x100);
	DIES(nvn_copy_texture(&a, NULL, (int32_t[6]){0, 0, 0, 4, 4, 1}, &alias, NULL, (int32_t[6]){0, 0, 0, 4, 4, 1}, 0));

	// A copy larger than the stack tile: 128x128 R8 between two linear-free textures, through several tiles.
	static uint8_t big[2][128 * 128];
	MemoryPool bp = {(Device *)1, &big[0][0], sizeof big, 0};
	Texture p = {(Device *)1, &bp, 0, 128 * 128, {.format = r8, .target = TARGET_2D, .width = 128, .height = 128, .depth = 1, .levels = 1}};
	Texture q = p;
	q.offset = 128 * 128;
	for (int i = 0; i < 128 * 128; i++) big[0][i] = (uint8_t)(i * 7 + i / 128);
	nvn_copy_texture(&p, NULL, (int32_t[6]){0, 0, 0, 128, 128, 1}, &q, NULL, (int32_t[6]){0, 0, 0, 128, 128, 1}, 0);
	assert(memcmp(big[0], big[1], sizeof big[0]) == 0);
	memset(big[1], 0, sizeof big[1]);
	nvn_copy_texture(&p, NULL, (int32_t[6]){3, 5, 0, 100, 90, 1}, &q, NULL, (int32_t[6]){20, 30, 0, 100, 90, 1}, 0);
	for (int y = 0; y < 128; y++)
		for (int x = 0; x < 128; x++) {
			bool in = x >= 20 && x < 120 && y >= 30 && y < 120;
			assert(big[1][y * 128 + x] == (in ? big[0][(y - 25) * 128 + x - 17] : 0));
		}

	// Rejected: scaling, flags, a box outside a level, a missing level, mismatched view blocks, small storage.
	DIES(nvn_copy_texture(&a, NULL, (int32_t[6]){0, 0, 0, 2, 2, 1}, &b, NULL, (int32_t[6]){0, 0, 0, 4, 4, 1}, 0));
	DIES(nvn_copy_texture(&a, NULL, (int32_t[6]){0, 0, 0, 2, 2, 1}, &b, NULL, (int32_t[6]){0, 0, 0, 2, 2, 1}, 1));
	DIES(nvn_copy_texture(&a, NULL, (int32_t[6]){0, 0, 0, 2, 2, 1}, &b, NULL, (int32_t[6]){3, 0, 0, 2, 2, 1}, 0));
	DIES(nvn_copy_texture(&a, &(TextureView){.set = VIEW_LEVELS, .base_level = 2}, (int32_t[6]){0, 0, 0, 1, 1, 1}, &b, NULL,
						  (int32_t[6]){0, 0, 0, 1, 1, 1}, 0));
	DIES(nvn_copy_texture(&a, NULL, (int32_t[6]){0, 0, 0, 1, 1, 1}, &b, &(TextureView){.set = VIEW_FORMAT, .format = (uint16_t)bc},
						  (int32_t[6]){0, 0, 0, 1, 1, 1}, 0));
	Texture tiny = at(r8, TARGET_2D, 4, 4, 1, 1, 0x400, 8);
	DIES(nvn_copy_texture(&a, NULL, (int32_t[6]){0, 0, 0, 4, 4, 1}, &tiny, NULL, (int32_t[6]){0, 0, 0, 4, 4, 1}, 0));
	DIES(nvn_copy_texture(NULL, NULL, (int32_t[6]){0, 0, 0, 1, 1, 1}, &b, NULL, (int32_t[6]){0, 0, 0, 1, 1, 1}, 0));
}

int main(void) {
	int r8 = find_format(1, 1, 1), bc = find_format(8, 4, 4);

	// Level 1 of a 8x8 three-level R8 texture: 4x4 texels after the 64 of level 0.
	Texture t = make(r8, TARGET_2D, 8, 8, 1, 3, 0x200);
	memset(pool_memory, 0xee, sizeof pool_memory);
	uint8_t src[4] = {1, 2, 3, 4};
	TextureView view = {.set = VIEW_LEVELS, .base_level = 1, .levels = 1};
	int32_t box[6] = {1, 1, 0, 2, 2, 1};
	nvn_copy_texels(&t, &view, box, (uint64_t)(uintptr_t)src, 0, 0, true);
	uint8_t *level1 = pool_memory + 0x100 + 64;
	assert(level1[1 * 4 + 1] == 1 && level1[1 * 4 + 2] == 2 && level1[2 * 4 + 1] == 3 && level1[2 * 4 + 2] == 4);
	assert(level1[0] == 0xee && level1[3] == 0xee && level1[3 * 4 + 3] == 0xee && level1[2 * 4 + 3] == 0xee);
	assert(pool_memory[0xff] == 0xee && pool_memory[0x100] == 0xee && pool_memory[0x100 + 64 + 16] == 0xee);
	uint8_t back[6] = {0};
	nvn_copy_texels(&t, &view, box, (uint64_t)(uintptr_t)back, 3, 0, false); // rows 3 bytes apart
	assert(back[0] == 1 && back[1] == 2 && back[3] == 3 && back[4] == 4 && back[2] == 0 && back[5] == 0);
	DIES(nvn_copy_texels(&t, &view, (int32_t[6]){3, 0, 0, 2, 1, 1}, (uint64_t)(uintptr_t)src, 0, 0, true)); // past the level
	DIES(nvn_copy_texels(&t, &view, box, (uint64_t)(uintptr_t)src, 1, 0, true));							// stride < row
	DIES(nvn_copy_texels(&t, &view, box, (uint64_t)(uintptr_t)src, 0, 1, true));							// flags
	DIES(nvn_copy_texels(&t, &(TextureView){.set = VIEW_LEVELS, .base_level = 3}, box, (uint64_t)(uintptr_t)src, 0, 0, true));

	// Compressed 4x4 blocks, 10x6 texels: 3x2 blocks of 8 bytes; the last column and row are partial.
	Texture c = make(bc, TARGET_2D, 10, 6, 1, 1, 0x200);
	memset(pool_memory, 0, sizeof pool_memory);
	uint8_t block[8] = {1, 2, 3, 4, 5, 6, 7, 8};
	nvn_copy_texels(&c, NULL, (int32_t[6]){8, 4, 0, 2, 2, 1}, (uint64_t)(uintptr_t)block, 0, 0, true);
	for (int i = 0; i < 8; i++) assert(pool_memory[0x100 + (1 * 3 + 2) * 8 + i] == block[i]);
	int nonzero = 0;
	for (size_t i = 0; i < sizeof pool_memory; i++) nonzero += pool_memory[i] != 0;
	assert(nonzero == 8);
	DIES(nvn_copy_texels(&c, NULL, (int32_t[6]){2, 0, 0, 4, 4, 1}, (uint64_t)(uintptr_t)block, 0, 0, true)); // not on a block
	DIES(nvn_copy_texels(&c, NULL, (int32_t[6]){0, 0, 0, 3, 4, 1}, (uint64_t)(uintptr_t)block, 0, 0, true)); // ends inside one
	uint8_t blocks[32] = {0};
	nvn_copy_texels(&c, NULL, (int32_t[6]){4, 0, 0, 6, 6, 1}, (uint64_t)(uintptr_t)blocks, 0, 0, false); // 2x2 blocks
	for (int i = 0; i < 8; i++) assert(blocks[i] == 0 && blocks[24 + i] == block[i]);

	// Array layers: the view's base layer plus the box's layer; each layer after the other.
	Texture a = make(r8, TARGET_2D_ARRAY, 2, 2, 3, 1, 0x200);
	memset(pool_memory, 0, sizeof pool_memory);
	uint8_t two[8] = {1, 2, 3, 4, 5, 6, 7, 8};
	TextureView layer1 = {.set = VIEW_LAYERS, .base_layer = 1, .layers = 2};
	nvn_copy_texels(&a, &layer1, (int32_t[6]){0, 0, 0, 2, 2, 2}, (uint64_t)(uintptr_t)two, 0, 0, true);
	assert(pool_memory[0x100 + 3] == 0 && pool_memory[0x100 + 4] == 1 && pool_memory[0x100 + 11] == 8);
	DIES(nvn_copy_texels(&a, &layer1, (int32_t[6]){0, 0, 1, 2, 2, 2}, (uint64_t)(uintptr_t)two, 0, 0, true)); // layer 3 of 3

	// 3D: slices of a level follow one another inside the one layer.
	Texture v = make(r8, TARGET_3D, 2, 2, 2, 2, 0x200);
	memset(pool_memory, 0, sizeof pool_memory);
	nvn_copy_texels(&v, NULL, (int32_t[6]){0, 0, 1, 2, 2, 1}, (uint64_t)(uintptr_t)two, 0, 0, true);
	assert(pool_memory[0x100 + 3] == 0 && pool_memory[0x100 + 4] == 1 && pool_memory[0x100 + 7] == 4);

	// A texture whose storage does not hold the box.
	Texture small = make(r8, TARGET_2D, 8, 8, 1, 1, 16);
	DIES(nvn_copy_texels(&small, NULL, (int32_t[6]){0, 0, 0, 8, 8, 1}, (uint64_t)(uintptr_t)src, 0, 0, false));
	test_texture_copies(r8, bc);
	puts("nvncopy ok");
	return 0;
}
