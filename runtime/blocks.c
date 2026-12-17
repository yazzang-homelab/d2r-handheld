// BCn block decoding to RGBA8/R8/RG8 and fast BCn -> ETC2/EAC transcoding on top of bcdec v0.985
// (third_party/bcdec/bcdec.h, unmodified from github.com/iOrange/bcdec commit
// 80859ed3b7afb1c527a2a99d70c61457bea72d0c, MIT or Unlicense: see the end of that file).
#include "blocks.h"
#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#ifdef __aarch64__
#include <arm_neon.h>
#endif

#define BCDEC_STATIC
#define BCDEC_IMPLEMENTATION
#include "../third_party/bcdec/bcdec.h"

enum {
	FORMAT_RGB_DXT1 = 65,
	FORMAT_RGBA_DXT1,
	FORMAT_RGBA_DXT3,
	FORMAT_RGBA_DXT5,
	FORMAT_RGB_DXT1_SRGB,
	FORMAT_RGBA_DXT1_SRGB,
	FORMAT_RGBA_DXT3_SRGB,
	FORMAT_RGBA_DXT5_SRGB,
	FORMAT_RGTC1_UNORM,
	FORMAT_RGTC1_SNORM,
	FORMAT_RGTC2_UNORM,
	FORMAT_RGTC2_SNORM,
	FORMAT_BPTC_UNORM,
	FORMAT_BPTC_UNORM_SRGB,
	FORMAT_BPTC_SFLOAT,
	FORMAT_BPTC_UFLOAT,
};

enum { BLOCK_PITCH = 4 * 4 }; // bytes in one row of a decoded 4x4 RGBA8 block

// Bytes in one block of the format, 0 when it is not one this file decodes.
static unsigned block_bytes(unsigned format) {
	switch (format) {
	case FORMAT_RGB_DXT1:
	case FORMAT_RGBA_DXT1:
	case FORMAT_RGB_DXT1_SRGB:
	case FORMAT_RGBA_DXT1_SRGB:
	case FORMAT_RGTC1_UNORM:
	case FORMAT_RGTC1_SNORM: return 8;
	case FORMAT_RGBA_DXT3:
	case FORMAT_RGBA_DXT5:
	case FORMAT_RGBA_DXT3_SRGB:
	case FORMAT_RGBA_DXT5_SRGB:
	case FORMAT_RGTC2_UNORM:
	case FORMAT_RGTC2_SNORM:
	case FORMAT_BPTC_UNORM:
	case FORMAT_BPTC_UNORM_SRGB:
	case FORMAT_BPTC_SFLOAT:
	case FORMAT_BPTC_UFLOAT: return 16;
	default: return 0;
	}
}

// One channel of a signed BC4 block to unsigned bytes written into `out` with row stride `pitch` and pixel
// stride `pixel_stride` (1 for R8, 2 for RG8, 4 for RGBA8).
// Values are SNORM (n / 127); negative ones become 0.
static void signed_channel_strided(const uint8_t *block, uint8_t *out, size_t pitch, size_t pixel_stride) {
	int a0 = (int8_t)block[0], a1 = (int8_t)block[1];
	if (a0 < -127) a0 = -127;
	if (a1 < -127) a1 = -127;
	int num[8], den = a0 > a1 ? 7 : 5;
	num[0] = a0 * den;
	num[1] = a1 * den;
	if (a0 > a1) {
		for (int i = 1; i <= 6; i++) num[1 + i] = (7 - i) * a0 + i * a1;
	} else {
		for (int i = 1; i <= 4; i++) num[1 + i] = (5 - i) * a0 + i * a1;
		num[6] = -127 * den;
		num[7] = 127 * den;
	}
	uint8_t value[8];
	for (int i = 0; i < 8; i++)
		value[i] = num[i] <= 0 ? 0 : (uint8_t)((num[i] * 255 * 2 + den * 127) / (2 * den * 127));
	uint64_t indices = 0;
	for (int i = 0; i < 6; i++) indices |= (uint64_t)block[2 + i] << (8 * i);
	for (int y = 0; y < 4; y++) {
		uint8_t *row = out + (size_t)y * pitch;
		for (int x = 0; x < 4; x++, indices >>= 3)
			row[(size_t)x * pixel_stride] = value[indices & 7];
	}
}

static uint8_t unit_float(float f) {
	if (!(f > 0.0f)) return 0; // negative, zero and NaN
	if (f >= 1.0f) return 255;
	return (uint8_t)(f * 255.0f + 0.5f);
}

static inline void set_opaque_alpha_4x4(uint8_t *dst, size_t pitch) {
#ifdef __aarch64__
	uint32x4_t alpha = vdupq_n_u32(0xFF000000u);
	for (int y = 0; y < 4; y++) {
		uint8_t *row = dst + (size_t)y * pitch;
		uint32x4_t v = vld1q_u32((const uint32_t *)(const void *)row);
		vst1q_u32((uint32_t *)(void *)row, vorrq_u32(v, alpha));
	}
#else
	for (int y = 0; y < 4; y++) {
		uint8_t *row = dst + (size_t)y * pitch;
		row[3] = 255;
		row[7] = 255;
		row[11] = 255;
		row[15] = 255;
	}
#endif
}

void blocks_decode_block_rgba(const uint8_t *block, uint8_t *dst, size_t pitch, unsigned format) {
	switch (format) {
	case FORMAT_RGB_DXT1:
	case FORMAT_RGB_DXT1_SRGB:
		bcdec_bc1(block, dst, (int)pitch);
		set_opaque_alpha_4x4(dst, pitch);
		break;
	case FORMAT_RGBA_DXT1:
	case FORMAT_RGBA_DXT1_SRGB: bcdec_bc1(block, dst, (int)pitch); break;
	case FORMAT_RGBA_DXT3:
	case FORMAT_RGBA_DXT3_SRGB: bcdec_bc2(block, dst, (int)pitch); break;
	case FORMAT_RGBA_DXT5:
	case FORMAT_RGBA_DXT5_SRGB: bcdec_bc3(block, dst, (int)pitch); break;
	case FORMAT_RGTC1_UNORM: {
		uint8_t r[16];
		bcdec_bc4(block, r, 4);
		for (int y = 0; y < 4; y++) {
			uint8_t *row = dst + (size_t)y * pitch;
			for (int x = 0; x < 4; x++) {
				row[x * 4 + 0] = r[y * 4 + x];
				row[x * 4 + 1] = 0;
				row[x * 4 + 2] = 0;
				row[x * 4 + 3] = 255;
			}
		}
		break;
	}
	case FORMAT_RGTC2_UNORM: {
		uint8_t rg[16 * 2];
		bcdec_bc5(block, rg, 4 * 2);
		for (int y = 0; y < 4; y++) {
			uint8_t *row = dst + (size_t)y * pitch;
			for (int x = 0; x < 4; x++) {
				row[x * 4 + 0] = rg[(y * 4 + x) * 2 + 0];
				row[x * 4 + 1] = rg[(y * 4 + x) * 2 + 1];
				row[x * 4 + 2] = 0;
				row[x * 4 + 3] = 255;
			}
		}
		break;
	}
	case FORMAT_RGTC1_SNORM:
	case FORMAT_RGTC2_SNORM:
		for (int y = 0; y < 4; y++) {
			uint8_t *row = dst + (size_t)y * pitch;
			memset(row, 0, 16);
			row[3] = row[7] = row[11] = row[15] = 255;
		}
		signed_channel_strided(block, dst, pitch, 4);
		if (format == FORMAT_RGTC2_SNORM) signed_channel_strided(block + 8, dst + 1, pitch, 4);
		break;
	case FORMAT_BPTC_UNORM:
	case FORMAT_BPTC_UNORM_SRGB: bcdec_bc7(block, dst, (int)pitch); break;
	case FORMAT_BPTC_SFLOAT:
	case FORMAT_BPTC_UFLOAT: {
		float rgb[16 * 3];
		bcdec_bc6h_float(block, rgb, 4 * 3, format == FORMAT_BPTC_SFLOAT);
		for (int y = 0; y < 4; y++) {
			uint8_t *row = dst + (size_t)y * pitch;
			for (int x = 0; x < 4; x++) {
				int i = y * 4 + x;
				row[x * 4 + 0] = unit_float(rgb[i * 3 + 0]);
				row[x * 4 + 1] = unit_float(rgb[i * 3 + 1]);
				row[x * 4 + 2] = unit_float(rgb[i * 3 + 2]);
				row[x * 4 + 3] = 255;
			}
		}
		break;
	}
	}
}

void blocks_decode_block_r8(const uint8_t *block, uint8_t *dst, size_t pitch, unsigned format) {
	if (format == FORMAT_RGTC1_UNORM) {
		bcdec_bc4(block, dst, (int)pitch);
	} else {
		signed_channel_strided(block, dst, pitch, 1);
	}
}

void blocks_decode_block_rg8(const uint8_t *block, uint8_t *dst, size_t pitch, unsigned format) {
	if (format == FORMAT_RGTC2_UNORM) {
		bcdec_bc5(block, dst, (int)pitch);
	} else {
		signed_channel_strided(block, dst, pitch, 2);
		signed_channel_strided(block + 8, dst + 1, pitch, 2);
	}
}

int blocks_decode_rgba(uint8_t *dst, size_t pitch, const uint8_t *src, size_t src_size, unsigned width, unsigned height,
		unsigned format) {
	size_t bytes = block_bytes(format);
	if (bytes == 0 || dst == NULL || src == NULL || width == 0 || height == 0) return 0;
	if (pitch / 4 < width) return 0;
	size_t blocks_x = width / 4 + (width % 4 != 0), blocks_y = height / 4 + (height % 4 != 0);
	if (blocks_x > SIZE_MAX / bytes || blocks_y > SIZE_MAX / (blocks_x * bytes)) return 0;
	if (src_size < blocks_x * blocks_y * bytes) return 0;
	// The last row of texels must be addressable too.
	if ((size_t)(height - 1) > (SIZE_MAX - (size_t)width * 4) / pitch) return 0;

	size_t full_x = width / 4, full_y = height / 4;
	_Alignas(16) uint8_t out[4 * BLOCK_PITCH]; // for partial edge blocks only
	for (size_t by = 0; by < blocks_y; by++) {
		size_t rows = by < full_y ? 4 : height - by * 4;
		uint8_t *row_dst = dst + by * 4 * pitch;
		const uint8_t *row_src = src + by * blocks_x * bytes;
		if (rows == 4) {
			for (size_t bx = 0; bx < full_x; bx++)
				blocks_decode_block_rgba(row_src + bx * bytes, row_dst + bx * 16, pitch, format);
			if (full_x < blocks_x) {
				size_t columns = width - full_x * 4;
				blocks_decode_block_rgba(row_src + full_x * bytes, out, BLOCK_PITCH, format);
				for (size_t y = 0; y < 4; y++)
					memcpy(row_dst + y * pitch + full_x * 16, out + y * BLOCK_PITCH, columns * 4);
			}
		} else {
			for (size_t bx = 0; bx < blocks_x; bx++) {
				size_t columns = width - bx * 4 < 4 ? width - bx * 4 : 4;
				blocks_decode_block_rgba(row_src + bx * bytes, out, BLOCK_PITCH, format);
				for (size_t y = 0; y < rows; y++)
					memcpy(row_dst + y * pitch + bx * 16, out + y * BLOCK_PITCH, columns * 4);
			}
		}
	}
	return 1;
}

// --- Fast BCn -> ETC2/EAC transcoder ---

// Khronos GLES 3.0 EAC modifier table (Table C.12).
static const int8_t eac_mod_table[16][8] = {
	{-3, -6, -9, -15, 2, 5, 8, 14},  // 0  span=29
	{-3, -7, -10, -13, 2, 6, 9, 12}, // 1
	{-2, -5, -8, -13, 1, 4, 7, 12},  // 2
	{-2, -4, -6, -13, 1, 3, 5, 12},  // 3
	{-3, -6, -8, -12, 2, 5, 7, 11},  // 4
	{-3, -7, -9, -11, 2, 6, 8, 10},  // 5
	{-4, -7, -8, -11, 3, 6, 7, 10},  // 6
	{-3, -5, -8, -11, 2, 4, 7, 10},  // 7
	{-2, -6, -8, -10, 1, 5, 7, 9},   // 8
	{-2, -5, -8, -10, 1, 4, 7, 9},   // 9
	{-2, -4, -8, -10, 1, 3, 7, 9},   // 10
	{-2, -5, -7, -10, 1, 4, 6, 9},   // 11
	{-3, -4, -7, -10, 2, 3, 6, 9},   // 12
	{-1, -2, -3, -10, 0, 1, 2, 9},   // 13 span=19 (has exact 0 at index 4)
	{-4, -6, -8, -9, 3, 5, 7, 8},    // 14
	{-3, -5, -7, -9, 2, 4, 6, 8},    // 15 span=17 (uniform step 2)
};

// Khronos GLES 3.0 ETC1/ETC2 luminance modifier table (Table C.4): {small, big}.
static const int etc_mod_table[8][2] = {
	{2, 8}, {5, 17}, {9, 29}, {13, 42}, {18, 60}, {24, 80}, {33, 106}, {47, 183},
};

static inline int clamp255(int v) {
	return v < 0 ? 0 : (v > 255 ? 255 : v);
}

// Fast direct BC4 -> 8-byte EAC transcoder (used for BC3 alpha, BC4 -> R11_EAC, BC5 -> RG11_EAC).
static void eac_encode_from_bc4(const uint8_t *bc4, uint8_t *dst) {
	int a0 = bc4[0], a1 = bc4[1];
	uint8_t pal[8];
	pal[0] = (uint8_t)a0;
	pal[1] = (uint8_t)a1;
	if (a0 > a1) {
		pal[2] = (uint8_t)((6 * a0 + 1 * a1 + 3) / 7);
		pal[3] = (uint8_t)((5 * a0 + 2 * a1 + 3) / 7);
		pal[4] = (uint8_t)((4 * a0 + 3 * a1 + 3) / 7);
		pal[5] = (uint8_t)((3 * a0 + 4 * a1 + 3) / 7);
		pal[6] = (uint8_t)((2 * a0 + 5 * a1 + 3) / 7);
		pal[7] = (uint8_t)((1 * a0 + 6 * a1 + 3) / 7);
	} else {
		pal[2] = (uint8_t)((4 * a0 + 1 * a1 + 2) / 5);
		pal[3] = (uint8_t)((3 * a0 + 2 * a1 + 2) / 5);
		pal[4] = (uint8_t)((2 * a0 + 3 * a1 + 2) / 5);
		pal[5] = (uint8_t)((1 * a0 + 4 * a1 + 2) / 5);
		pal[6] = 0;
		pal[7] = 255;
	}

	uint64_t raw = 0;
	for (int i = 0; i < 6; i++) raw |= (uint64_t)bc4[2 + i] << (8 * i);
	uint8_t idx[16];
	uint8_t cnt[8] = {0};
	for (int i = 0; i < 16; i++, raw >>= 3) {
		uint8_t c = (uint8_t)(raw & 7);
		idx[i] = c;
		cnt[c]++;
	}

	int min_v = 255, max_v = 0;
	for (int k = 0; k < 8; k++) {
		if (!cnt[k]) continue;
		if (pal[k] < min_v) min_v = pal[k];
		if (pal[k] > max_v) max_v = pal[k];
	}

	if (min_v == max_v) {
		// Solid block: table 13 index 4 has modifier 0; 16x 3-bit '4' (100) = 0x924924924924.
		dst[0] = (uint8_t)min_v;
		dst[1] = 0x0D;
		dst[2] = 0x92;
		dst[3] = 0x49;
		dst[4] = 0x24;
		dst[5] = 0x92;
		dst[6] = 0x49;
		dst[7] = 0x24;
		return;
	}

	int range = max_v - min_v;
	int cands[2];
	if (range <= 14) {
		cands[0] = 13;
		cands[1] = 15;
	} else {
		cands[0] = 15;
		cands[1] = 0;
	}

	int best_err = 0x7fffffff, best_base = 0, best_mult = 1, best_tbl = 15;
	uint8_t best_map[8] = {0};

	for (int ci = 0; ci < 2; ci++) {
		int tbl = cands[ci];
		const int8_t *mt = eac_mod_table[tbl];
		int mmin = mt[3], mmax = mt[7], span = mmax - mmin;
		int mult = (range + span / 2) / span;
		if (mult < 1) mult = 1;
		if (mult > 15) mult = 15;
		int base = clamp255((min_v + max_v - mult * (mmin + mmax)) / 2);
		int ev[8];
		for (int j = 0; j < 8; j++) ev[j] = clamp255(base + mult * mt[j]);

		int err = 0;
		uint8_t map[8];
		for (int k = 0; k < 8; k++) {
			if (!cnt[k]) {
				map[k] = 0;
				continue;
			}
			int v = pal[k], bj = 0, bd = 256;
			for (int j = 0; j < 8; j++) {
				int d = v - ev[j];
				if (d < 0) d = -d;
				if (d < bd) {
					bd = d;
					bj = j;
				}
			}
			map[k] = (uint8_t)bj;
			err += bd * bd * cnt[k];
		}
		if (err < best_err) {
			best_err = err;
			best_base = base;
			best_mult = mult;
			best_tbl = tbl;
			memcpy(best_map, map, 8);
		}
	}

	// Column-major 48-bit index packing: pixel (x, y) at p = x*4 + y, MSB first.
	uint64_t out_idx = 0;
	for (int x = 0; x < 4; x++)
		for (int y = 0; y < 4; y++)
			out_idx = (out_idx << 3) | best_map[idx[y * 4 + x]];

	dst[0] = (uint8_t)best_base;
	dst[1] = (uint8_t)((best_mult << 4) | best_tbl);
	dst[2] = (uint8_t)(out_idx >> 40);
	dst[3] = (uint8_t)(out_idx >> 32);
	dst[4] = (uint8_t)(out_idx >> 24);
	dst[5] = (uint8_t)(out_idx >> 16);
	dst[6] = (uint8_t)(out_idx >> 8);
	dst[7] = (uint8_t)out_idx;
}

// Generic 16-byte alpha -> 8-byte EAC encoder (for BC2/BC7).
static void eac_encode_from_rgba_alpha(const uint8_t rgba[64], uint8_t *dst) {
	int min_v = 255, max_v = 0;
	for (int i = 0; i < 16; i++) {
		int a = rgba[i * 4 + 3];
		if (a < min_v) min_v = a;
		if (a > max_v) max_v = a;
	}
	if (min_v == max_v) {
		dst[0] = (uint8_t)min_v;
		dst[1] = 0x0D;
		dst[2] = 0x92;
		dst[3] = 0x49;
		dst[4] = 0x24;
		dst[5] = 0x92;
		dst[6] = 0x49;
		dst[7] = 0x24;
		return;
	}
	int range = max_v - min_v;
	int tbl = range <= 14 ? 13 : 15;
	const int8_t *mt = eac_mod_table[tbl];
	int mmin = mt[3], mmax = mt[7], span = mmax - mmin;
	int mult = (range + span / 2) / span;
	if (mult < 1) mult = 1;
	if (mult > 15) mult = 15;
	int base = clamp255((min_v + max_v - mult * (mmin + mmax)) / 2);
	int ev[8];
	for (int j = 0; j < 8; j++) ev[j] = clamp255(base + mult * mt[j]);

	uint64_t out_idx = 0;
	for (int x = 0; x < 4; x++) {
		for (int y = 0; y < 4; y++) {
			int a = rgba[(y * 4 + x) * 4 + 3], bj = 0, bd = 256;
			for (int j = 0; j < 8; j++) {
				int d = a - ev[j];
				if (d < 0) d = -d;
				if (d < bd) {
					bd = d;
					bj = j;
				}
			}
			out_idx = (out_idx << 3) | (uint64_t)bj;
		}
	}
	dst[0] = (uint8_t)base;
	dst[1] = (uint8_t)((mult << 4) | tbl);
	dst[2] = (uint8_t)(out_idx >> 40);
	dst[3] = (uint8_t)(out_idx >> 32);
	dst[4] = (uint8_t)(out_idx >> 24);
	dst[5] = (uint8_t)(out_idx >> 16);
	dst[6] = (uint8_t)(out_idx >> 8);
	dst[7] = (uint8_t)out_idx;
}

// Subblock pixel coordinates (y*4 + x) for flip=0 (vertical 2x4) and flip=1 (horizontal 4x2).
static const uint8_t sub_idx[2][2][8] = {
	// flip = 0: left half (x=0,1), right half (x=2,3)
	{{0, 4, 8, 12, 1, 5, 9, 13}, {2, 6, 10, 14, 3, 7, 11, 15}},
	// flip = 1: top half (y=0,1), bottom half (y=2,3)
	{{0, 4, 1, 5, 2, 6, 3, 7}, {8, 12, 9, 13, 10, 14, 11, 15}},
};
// Corresponding column-major bit position p = x*4 + y for each subblock entry above.
static const uint8_t sub_bit[2][2][8] = {
	{{0, 1, 2, 3, 4, 5, 6, 7}, {8, 9, 10, 11, 12, 13, 14, 15}},
	{{0, 1, 4, 5, 8, 9, 12, 13}, {2, 3, 6, 7, 10, 11, 14, 15}},
};

// Fast 4x4 RGBA -> 8-byte ETC2 RGB8 (or Punchthrough Alpha1) encoder.
static void etc2_encode_rgb(const uint8_t rgba[64], uint8_t *dst, bool punchthrough) {
	bool has_trans = false;
	if (punchthrough) {
		for (int i = 0; i < 16; i++) {
			if (rgba[i * 4 + 3] < 128) {
				has_trans = true;
				break;
			}
		}
	}

	// Pick flip orientation (0 = vertical 2x4, 1 = horizontal 4x2) by comparing inter-half mean distance
	// (larger difference between halves = lower variance inside each half).
	int sum_quad[4][3] = {{0}};
	int cnt_quad[4] = {0};
	for (int y = 0; y < 4; y++) {
		for (int x = 0; x < 4; x++) {
			int i = y * 4 + x;
			if (has_trans && rgba[i * 4 + 3] < 128) continue;
			int q = ((y >> 1) << 1) | (x >> 1);
			sum_quad[q][0] += rgba[i * 4 + 0];
			sum_quad[q][1] += rgba[i * 4 + 1];
			sum_quad[q][2] += rgba[i * 4 + 2];
			cnt_quad[q]++;
		}
	}
	int v_left_c = cnt_quad[0] + cnt_quad[2], v_right_c = cnt_quad[1] + cnt_quad[3];
	int h_top_c = cnt_quad[0] + cnt_quad[1], h_bot_c = cnt_quad[2] + cnt_quad[3];
	int v_diff = 0, h_diff = 0;
	if (v_left_c && v_right_c) {
		for (int c = 0; c < 3; c++) {
			int d = (sum_quad[0][c] + sum_quad[2][c]) / v_left_c - (sum_quad[1][c] + sum_quad[3][c]) / v_right_c;
			v_diff += d * d;
		}
	}
	if (h_top_c && h_bot_c) {
		for (int c = 0; c < 3; c++) {
			int d = (sum_quad[0][c] + sum_quad[1][c]) / h_top_c - (sum_quad[2][c] + sum_quad[3][c]) / h_bot_c;
			h_diff += d * d;
		}
	}
	int flip = h_diff > v_diff ? 1 : 0;

	// Mean RGB per subblock.
	int avg[2][3] = {{0}};
	int cnt[2] = {0};
	if (flip == 0) {
		cnt[0] = v_left_c;
		cnt[1] = v_right_c;
		for (int c = 0; c < 3; c++) {
			if (cnt[0]) avg[0][c] = (sum_quad[0][c] + sum_quad[2][c] + cnt[0] / 2) / cnt[0];
			if (cnt[1]) avg[1][c] = (sum_quad[1][c] + sum_quad[3][c] + cnt[1] / 2) / cnt[1];
		}
	} else {
		cnt[0] = h_top_c;
		cnt[1] = h_bot_c;
		for (int c = 0; c < 3; c++) {
			if (cnt[0]) avg[0][c] = (sum_quad[0][c] + sum_quad[1][c] + cnt[0] / 2) / cnt[0];
			if (cnt[1]) avg[1][c] = (sum_quad[2][c] + sum_quad[3][c] + cnt[1] / 2) / cnt[1];
		}
	}
	if (!cnt[0] && cnt[1]) {
		avg[0][0] = avg[1][0];
		avg[0][1] = avg[1][1];
		avg[0][2] = avg[1][2];
	} else if (!cnt[1] && cnt[0]) {
		avg[1][0] = avg[0][0];
		avg[1][1] = avg[0][1];
		avg[1][2] = avg[0][2];
	}

	int r1 = (avg[0][0] * 31 + 127) / 255, g1 = (avg[0][1] * 31 + 127) / 255, b1 = (avg[0][2] * 31 + 127) / 255;
	int r2 = (avg[1][0] * 31 + 127) / 255, g2 = (avg[1][1] * 31 + 127) / 255, b2 = (avg[1][2] * 31 + 127) / 255;
	int dr = r2 - r1, dg = g2 - g1, db = b2 - b1;
	int diff = 1;
	int base[2][3];

	if (punchthrough) {
		// Punchthrough Alpha1 always uses differential encoding; clamp deltas to [-4, 3] and keep R1+dR in [0, 31].
		if (dr < -4) dr = -4; else if (dr > 3) dr = 3;
		if (dg < -4) dg = -4; else if (dg > 3) dg = 3;
		if (db < -4) db = -4; else if (db > 3) db = 3;
		if (r1 + dr < 0) dr = -r1; else if (r1 + dr > 31) dr = 31 - r1;
		if (g1 + dg < 0) dg = -g1; else if (g1 + dg > 31) dg = 31 - g1;
		if (b1 + db < 0) db = -b1; else if (b1 + db > 31) db = 31 - b1;
		r2 = r1 + dr;
		g2 = g1 + dg;
		b2 = b1 + db;
		base[0][0] = (r1 << 3) | (r1 >> 2);
		base[0][1] = (g1 << 3) | (g1 >> 2);
		base[0][2] = (b1 << 3) | (b1 >> 2);
		base[1][0] = (r2 << 3) | (r2 >> 2);
		base[1][1] = (g2 << 3) | (g2 >> 2);
		base[1][2] = (b2 << 3) | (b2 >> 2);
	} else if (dr >= -4 && dr <= 3 && dg >= -4 && dg <= 3 && db >= -4 && db <= 3) {
		diff = 1;
		base[0][0] = (r1 << 3) | (r1 >> 2);
		base[0][1] = (g1 << 3) | (g1 >> 2);
		base[0][2] = (b1 << 3) | (b1 >> 2);
		base[1][0] = (r2 << 3) | (r2 >> 2);
		base[1][1] = (g2 << 3) | (g2 >> 2);
		base[1][2] = (b2 << 3) | (b2 >> 2);
	} else {
		diff = 0;
		r1 = (avg[0][0] * 15 + 127) / 255;
		g1 = (avg[0][1] * 15 + 127) / 255;
		b1 = (avg[0][2] * 15 + 127) / 255;
		r2 = (avg[1][0] * 15 + 127) / 255;
		g2 = (avg[1][1] * 15 + 127) / 255;
		b2 = (avg[1][2] * 15 + 127) / 255;
		base[0][0] = (r1 << 4) | r1;
		base[0][1] = (g1 << 4) | g1;
		base[0][2] = (b1 << 4) | b1;
		base[1][0] = (r2 << 4) | r2;
		base[1][1] = (g2 << 4) | g2;
		base[1][2] = (b2 << 4) | b2;
	}

	uint16_t msb_mask = 0, lsb_mask = 0;
	int cw_out[2] = {0, 0};

	for (int h = 0; h < 2; h++) {
		int delta[8];
		uint8_t trans[8];
		int br = base[h][0], bg = base[h][1], bb = base[h][2];
		int max_abs = 0;
		for (int k = 0; k < 8; k++) {
			int pi = sub_idx[flip][h][k] * 4;
			trans[k] = has_trans && rgba[pi + 3] < 128;
			int sum = (rgba[pi + 0] - br) + (rgba[pi + 1] - bg) + (rgba[pi + 2] - bb);
			int d = (sum * 21845 + (sum >= 0 ? 32768 : -32768)) >> 16; // fast round(sum / 3)
			delta[k] = d;
			if (!trans[k]) {
				int ad = d < 0 ? -d : d;
				if (ad > max_abs) max_abs = ad;
			}
		}

		// Pick the 2 candidate tables bracketing max_abs (3x faster than searching all 8).
		int cw_lo = 0;
		if (max_abs > 115) cw_lo = 6;
		else if (max_abs > 85) cw_lo = 5;
		else if (max_abs > 65) cw_lo = 4;
		else if (max_abs > 46) cw_lo = 3;
		else if (max_abs > 32) cw_lo = 2;
		else if (max_abs > 19) cw_lo = 1;
		int cw_hi = cw_lo < 7 ? cw_lo + 1 : 7;

		int best_cw = cw_lo, best_err = 0x7fffffff;
		if (!has_trans) {
			for (int cw = cw_lo; cw <= cw_hi; cw++) {
				int sm = etc_mod_table[cw][0], bgm = etc_mod_table[cw][1], mid = (sm + bgm) >> 1;
				int err = 0;
				for (int k = 0; k < 8; k++) {
					int d = delta[k];
					int ad = d < 0 ? -d : d;
					int m = ad > mid ? bgm : sm;
					if (d < 0) m = -m;
					int e = d - m;
					err += e * e;
				}
				if (err < best_err) {
					best_err = err;
					best_cw = cw;
				}
			}
			int sm = etc_mod_table[best_cw][0], bgm = etc_mod_table[best_cw][1], mid = (sm + bgm) >> 1;
			for (int k = 0; k < 8; k++) {
				int d = delta[k];
				int ad = d < 0 ? -d : d;
				uint16_t bit = (uint16_t)(1u << sub_bit[flip][h][k]);
				if (d < 0) msb_mask |= bit;
				if (ad > mid) lsb_mask |= bit;
			}
		} else {
			for (int cw = cw_lo; cw <= cw_hi; cw++) {
				int bgm = etc_mod_table[cw][1], mid = bgm >> 1;
				int err = 0;
				for (int k = 0; k < 8; k++) {
					if (trans[k]) continue;
					int d = delta[k];
					int m = d > mid ? bgm : (d < -mid ? -bgm : 0);
					int e = d - m;
					err += e * e;
				}
				if (err < best_err) {
					best_err = err;
					best_cw = cw;
				}
			}
			int bgm = etc_mod_table[best_cw][1], mid = bgm >> 1;
			for (int k = 0; k < 8; k++) {
				uint16_t bit = (uint16_t)(1u << sub_bit[flip][h][k]);
				if (trans[k]) {
					msb_mask |= bit; // (msb=1, lsb=0) = transparent black
				} else {
					int d = delta[k];
					if (d > mid) {
						lsb_mask |= bit; // (0, 1) = +big
					} else if (d < -mid) {
						msb_mask |= bit;
						lsb_mask |= bit; // (1, 1) = -big
					}
					// else (0, 0) = 0
				}
			}
		}
		cw_out[h] = best_cw;
	}

	if (punchthrough || diff) {
		dst[0] = (uint8_t)((r1 << 3) | (dr & 7));
		dst[1] = (uint8_t)((g1 << 3) | (dg & 7));
		dst[2] = (uint8_t)((b1 << 3) | (db & 7));
	} else {
		dst[0] = (uint8_t)((r1 << 4) | r2);
		dst[1] = (uint8_t)((g1 << 4) | g2);
		dst[2] = (uint8_t)((b1 << 4) | b2);
	}
	int bit33 = punchthrough ? (has_trans ? 0 : 1) : diff;
	dst[3] = (uint8_t)((cw_out[0] << 5) | (cw_out[1] << 2) | (bit33 << 1) | flip);
	dst[4] = (uint8_t)(msb_mask >> 8);
	dst[5] = (uint8_t)(msb_mask & 0xFF);
	dst[6] = (uint8_t)(lsb_mask >> 8);
	dst[7] = (uint8_t)(lsb_mask & 0xFF);
}

int blocks_transcode_etc2_block(const uint8_t *block, uint8_t *dst, unsigned format) {
	_Alignas(16) uint8_t rgba[64];
	switch (format) {
	case FORMAT_RGB_DXT1:
	case FORMAT_RGB_DXT1_SRGB:
		bcdec_bc1(block, rgba, BLOCK_PITCH);
		etc2_encode_rgb(rgba, dst, false);
		return 8;
	case FORMAT_RGBA_DXT1:
	case FORMAT_RGBA_DXT1_SRGB:
		bcdec_bc1(block, rgba, BLOCK_PITCH);
		etc2_encode_rgb(rgba, dst, true);
		return 8;
	case FORMAT_RGBA_DXT3:
	case FORMAT_RGBA_DXT3_SRGB:
		bcdec_bc2(block, rgba, BLOCK_PITCH);
		eac_encode_from_rgba_alpha(rgba, dst);
		etc2_encode_rgb(rgba, dst + 8, false);
		return 16;
	case FORMAT_RGBA_DXT5:
	case FORMAT_RGBA_DXT5_SRGB:
		// Direct BC4->EAC on the alpha half (bytes 0..7) + opaque BC3 color block -> ETC2 on bytes 8..15.
		eac_encode_from_bc4(block, dst);
		bcdec__color_block(block + 8, rgba, BLOCK_PITCH, 1);
		etc2_encode_rgb(rgba, dst + 8, false);
		return 16;
	case FORMAT_RGTC1_UNORM:
		eac_encode_from_bc4(block, dst);
		return 8;
	case FORMAT_RGTC2_UNORM:
		eac_encode_from_bc4(block, dst);
		eac_encode_from_bc4(block + 8, dst + 8);
		return 16;
	case FORMAT_BPTC_UNORM:
	case FORMAT_BPTC_UNORM_SRGB:
		bcdec_bc7(block, rgba, BLOCK_PITCH);
		eac_encode_from_rgba_alpha(rgba, dst);
		etc2_encode_rgb(rgba, dst + 8, false);
		return 16;
	default: return 0;
	}
}
