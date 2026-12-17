// Host test of the BCn to RGBA8 decoding: hand-built blocks of known colours for each format family, partial
// edge blocks and the size checks. Build: cc -std=gnu11 -Wall -Wextra -O2 tests/blockcheck.c runtime/blocks.c
#include "../runtime/blocks.h"
#include <stdio.h>
#include <string.h>

#define CHECK(c) do { if (!(c)) { fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #c); return 1; } } while (0)

static uint8_t out[8 * 4 * 8];

// Decodes one 4x4 block into `out` (pitch 16).
static int decode(const uint8_t *block, size_t size, unsigned format) {
	memset(out, 0xee, sizeof out);
	return blocks_decode_rgba(out, 16, block, size, 4, 4, format);
}

static int texel(unsigned x, unsigned y, size_t pitch, int r, int g, int b, int a) {
	const uint8_t *p = out + y * pitch + x * 4;
	if (p[0] == r && p[1] == g && p[2] == b && p[3] == a) return 1;
	fprintf(stderr, "texel %u,%u is %d,%d,%d,%d, expected %d,%d,%d,%d\n", x, y, p[0], p[1], p[2], p[3], r, g, b, a);
	return 0;
}

int main(void) {
	// BC1: red (0xf800) and blue (0x001f), c0 > c1 so four colours; every row has indices 0, 1, 2, 3.
	static const uint8_t bc1[8] = {0x00, 0xf8, 0x1f, 0x00, 0xe4, 0xe4, 0xe4, 0xe4};
	for (unsigned format = 65; format <= 70; format += 1) {
		if (format == 67 || format == 68) continue;
		CHECK(decode(bc1, sizeof bc1, format));
		for (unsigned y = 0; y < 4; y++) {
			CHECK(texel(0, y, 16, 255, 0, 0, 255));
			CHECK(texel(1, y, 16, 0, 0, 255, 255));
			CHECK(texel(2, y, 16, 170, 0, 85, 255));
			CHECK(texel(3, y, 16, 85, 0, 170, 255));
		}
	}
	// BC1 with c0 <= c1: index 2 is the average, index 3 transparent black, opaque for the RGB formats.
	static const uint8_t bc1a[8] = {0x1f, 0x00, 0x00, 0xf8, 0xe4, 0xe4, 0xe4, 0xe4};
	CHECK(decode(bc1a, sizeof bc1a, 66));
	CHECK(texel(0, 0, 16, 0, 0, 255, 255) && texel(1, 0, 16, 255, 0, 0, 255));
	CHECK(texel(2, 3, 16, 128, 0, 128, 255) && texel(3, 3, 16, 0, 0, 0, 0));
	CHECK(decode(bc1a, sizeof bc1a, 70) && texel(3, 1, 16, 0, 0, 0, 0));
	CHECK(decode(bc1a, sizeof bc1a, 65) && texel(3, 2, 16, 0, 0, 0, 255));
	CHECK(decode(bc1a, sizeof bc1a, 69) && texel(3, 0, 16, 0, 0, 0, 255));

	// Interpolated 8-value endpoints 200 and 100 with texel i using index i % 8, as BC3 alpha and BC4 red.
	static const uint8_t ramp[8] = {200, 100, 0x88, 0xc6, 0xfa, 0x88, 0xc6, 0xfa};
	static const uint8_t ramp_values[8] = {200, 100, 185, 171, 157, 142, 128, 114};
	// BC3: that alpha over solid green (0x07e0).
	uint8_t bc3[16] = {0};
	memcpy(bc3, ramp, 8);
	bc3[8] = 0xe0, bc3[9] = 0x07;
	for (unsigned format = 68; format <= 72; format += 4) {
		CHECK(decode(bc3, sizeof bc3, format));
		for (unsigned i = 0; i < 16; i++) CHECK(texel(i % 4, i / 4, 16, 0, 255, 0, ramp_values[i % 8]));
	}
	// BC2: explicit 4-bit alpha, row y holding 0x0, 0x5, 0xa, 0xf, over the same green.
	uint8_t bc2[16] = {0x50, 0xfa, 0x50, 0xfa, 0x50, 0xfa, 0x50, 0xfa, 0xe0, 0x07};
	CHECK(decode(bc2, sizeof bc2, 67));
	CHECK(texel(0, 0, 16, 0, 255, 0, 0) && texel(1, 1, 16, 0, 255, 0, 85) && texel(2, 2, 16, 0, 255, 0, 170));
	CHECK(texel(3, 3, 16, 0, 255, 0, 255));

	// BC4 unsigned: red only.
	CHECK(decode(ramp, sizeof ramp, 73));
	for (unsigned i = 0; i < 16; i++) CHECK(texel(i % 4, i / 4, 16, ramp_values[i % 8], 0, 0, 255));
	// BC4 signed: endpoints 127 and -127, so index 0 is 1.0, index 1 -1.0 (to 0), 2 is 5/7, 4 is 1/7, 7 is -5/7.
	static const uint8_t snorm[8] = {0x7f, 0x81, 0x88, 0xc6, 0xfa, 0x88, 0xc6, 0xfa};
	CHECK(decode(snorm, sizeof snorm, 74));
	CHECK(texel(0, 0, 16, 255, 0, 0, 255) && texel(1, 0, 16, 0, 0, 0, 255) && texel(2, 0, 16, 182, 0, 0, 255));
	CHECK(texel(0, 1, 16, 36, 0, 0, 255) && texel(3, 1, 16, 0, 0, 0, 255) && texel(0, 2, 16, 255, 0, 0, 255));
	// BC5: red the unsigned ramp, green the signed block's top values.
	uint8_t bc5[16];
	memcpy(bc5, ramp, 8);
	memcpy(bc5 + 8, ramp, 8);
	bc5[8] = 100, bc5[9] = 200; // green endpoints swapped: 6-value mode, index 6 is 0 and 7 is 255
	CHECK(decode(bc5, sizeof bc5, 75));
	CHECK(texel(0, 0, 16, 200, 100, 0, 255) && texel(1, 0, 16, 100, 200, 0, 255) && texel(2, 0, 16, 185, 120, 0, 255));
	CHECK(texel(2, 1, 16, 128, 0, 0, 255) && texel(3, 1, 16, 114, 255, 0, 255));
	// Signed BC5: red the signed block above, green its endpoints swapped (-127, 127): 6-value mode, index 0
	// is -1.0 (to 0), 1 is 1.0, 4 is 1/5, 5 is 3/5.
	memcpy(bc5, snorm, 8);
	memcpy(bc5 + 8, snorm, 8);
	bc5[8] = 0x81, bc5[9] = 0x7f;
	CHECK(decode(bc5, sizeof bc5, 76));
	CHECK(texel(0, 0, 16, 255, 0, 0, 255) && texel(1, 0, 16, 0, 255, 0, 255) && texel(2, 0, 16, 182, 0, 0, 255));
	CHECK(texel(0, 1, 16, 36, 51, 0, 255) && texel(1, 1, 16, 0, 153, 0, 255) && texel(3, 1, 16, 0, 255, 0, 255));

	// BC7 mode 6: endpoints (127,0,0,127) and (0,127,0,127) with both p-bits 1, i.e. (255,1,1,255) and
	// (1,255,1,255); texel 1 uses index 15, every other texel index 0.
	static const uint8_t bc7[16] = {0xc0, 0x3f, 0x00, 0xf0, 0x07, 0x00, 0xfe, 0xff, 0xf1};
	for (unsigned format = 77; format <= 78; format++) {
		CHECK(decode(bc7, sizeof bc7, format));
		CHECK(texel(1, 0, 16, 1, 255, 1, 255));
		for (unsigned i = 0; i < 16; i++)
			if (i != 1) CHECK(texel(i % 4, i / 4, 16, 255, 1, 1, 255));
	}
	// A reserved BC7 mode (no mode bit set) decodes to transparent black.
	static const uint8_t bc7_reserved[16] = {0};
	CHECK(decode(bc7_reserved, sizeof bc7_reserved, 77) && texel(2, 3, 16, 0, 0, 0, 0));

	// BC6H mode 11 (10-bit endpoints, one subset); texel 1 uses index 15, every other texel index 0.
	// Unsigned: endpoint 0 (1023, 462, 0) = (65504, 0.5, 0), endpoint 1 (0, 495, 0) = (0, 1.0, 0).
	static const uint8_t bc6u[16] = {0xe3, 0x7f, 0xe7, 0x00, 0x00, 0xe0, 0x3d, 0x00, 0xf0};
	CHECK(decode(bc6u, sizeof bc6u, 80));
	CHECK(texel(0, 0, 16, 255, 128, 0, 255) && texel(1, 0, 16, 0, 255, 0, 255) && texel(3, 3, 16, 255, 128, 0, 255));
	// Signed: endpoint 0 (511, -1, 0) = (max, negative, 0), endpoint 1 (0, 0, 511).
	static const uint8_t bc6s[16] = {0xe3, 0xbf, 0xff, 0x01, 0x00, 0x00, 0x80, 0xff, 0xf0};
	CHECK(decode(bc6s, sizeof bc6s, 79));
	CHECK(texel(0, 0, 16, 255, 0, 0, 255) && texel(1, 0, 16, 0, 0, 255, 255) && texel(2, 1, 16, 255, 0, 0, 255));

	// A 6x5 BC1 level is 2x2 blocks: red, green / blue, white. Rows of 7 texels, 6 rows: the decode must
	// fill exactly the 6x5 corner.
	static const uint8_t level[32] = {
		0x00, 0xf8, 0, 0, 0, 0, 0, 0, 0xe0, 0x07, 0, 0, 0, 0, 0, 0,
		0x1f, 0x00, 0, 0, 0, 0, 0, 0, 0xff, 0xff, 0, 0, 0, 0, 0, 0,
	};
	const size_t pitch = 7 * 4;
	memset(out, 0xee, sizeof out);
	CHECK(blocks_decode_rgba(out, pitch, level, sizeof level, 6, 5, 66));
	for (unsigned y = 0; y < 6; y++)
		for (unsigned x = 0; x < 7; x++) {
			if (x >= 6 || y >= 5) {
				CHECK(texel(x, y, pitch, 0xee, 0xee, 0xee, 0xee));
				continue;
			}
			int right = x >= 4, bottom = y >= 4;
			if (!right && !bottom) CHECK(texel(x, y, pitch, 255, 0, 0, 255));
			if (right && !bottom) CHECK(texel(x, y, pitch, 0, 255, 0, 255));
			if (!right && bottom) CHECK(texel(x, y, pitch, 0, 0, 255, 255));
			if (right && bottom) CHECK(texel(x, y, pitch, 255, 255, 255, 255));
		}
	// Wider than four texels but under one block high, and source beyond the level is ignored.
	memset(out, 0xee, sizeof out);
	CHECK(blocks_decode_rgba(out, pitch, level, sizeof level, 5, 1, 66));
	CHECK(texel(3, 0, pitch, 255, 0, 0, 255) && texel(4, 0, pitch, 0, 255, 0, 255));
	CHECK(texel(5, 0, pitch, 0xee, 0xee, 0xee, 0xee) && texel(0, 1, pitch, 0xee, 0xee, 0xee, 0xee));

	// Refused, writing nothing: too little source, a short pitch, zero sizes, formats that are not BCn.
	memset(out, 0xee, sizeof out);
	CHECK(!blocks_decode_rgba(out, pitch, level, sizeof level - 1, 6, 5, 66));
	CHECK(!blocks_decode_rgba(out, pitch, level, sizeof level, 6, 5, 68)); // 16-byte blocks need 64
	CHECK(!blocks_decode_rgba(out, 6 * 4 - 1, level, sizeof level, 6, 5, 66));
	CHECK(!blocks_decode_rgba(out, pitch, level, sizeof level, 0, 5, 66));
	CHECK(!blocks_decode_rgba(out, pitch, level, sizeof level, 6, 0, 66));
	CHECK(!blocks_decode_rgba(out, pitch, NULL, sizeof level, 6, 5, 66));
	CHECK(!blocks_decode_rgba(NULL, pitch, level, sizeof level, 6, 5, 66));
	CHECK(!blocks_decode_rgba(out, pitch, level, sizeof level, 4, 4, 37)); // RGBA8
	CHECK(!blocks_decode_rgba(out, pitch, level, sizeof level, 4, 4, 64));
	CHECK(!blocks_decode_rgba(out, pitch, level, sizeof level, 4, 4, 81));
	CHECK(!blocks_decode_rgba(out, pitch, level, sizeof level, 4, 4, 121)); // ASTC
	CHECK(!blocks_decode_rgba(out, pitch, level, sizeof level, 0x10000000u, 4, 66));
	for (size_t i = 0; i < sizeof out; i++) CHECK(out[i] == 0xee);

	puts("blockcheck: ok");
	return 0;
}
