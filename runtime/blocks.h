// Decoding of block-compressed (BCn) texture data to RGBA8, for formats the GPU cannot sample directly.
#ifndef RUNTIME_BLOCKS_H
#define RUNTIME_BLOCKS_H

#include <stddef.h>
#include <stdint.h>

// Decodes one linear, tightly packed level of `format` (an NVN format number) of width x height texels into
// RGBA8 rows of `pitch` bytes at dst. The source is ceil(width/4) x ceil(height/4) blocks, row after row, and
// must hold at least that many blocks (src_size); texels of edge blocks outside the level are not written.
// Returns 1 on success, 0 (nothing written) for an unsupported format, a zero size, a pitch below width * 4,
// or too little source.
//   65 RGB_DXT1, 69 RGB_DXT1_SRGB      BC1, alpha always 255
//   66 RGBA_DXT1, 70 RGBA_DXT1_SRGB    BC1, punch-through alpha
//   67 RGBA_DXT3, 71 RGBA_DXT3_SRGB    BC2
//   68 RGBA_DXT5, 72 RGBA_DXT5_SRGB    BC3
//   73 RGTC1_UNORM, 74 RGTC1_SNORM     BC4 -> (r, 0, 0, 255)
//   75 RGTC2_UNORM, 76 RGTC2_SNORM     BC5 -> (r, g, 0, 255)
//   77 BPTC_UNORM, 78 BPTC_UNORM_SRGB  BC7
//   79 BPTC_SFLOAT, 80 BPTC_UFLOAT     BC6H -> (r, g, b, 255), each clamped to [0, 1]
// Signed (SNORM, SFLOAT) values below zero become 0. sRGB formats keep their encoded bytes: the caller
// samples the result as sRGB.
int blocks_decode_rgba(uint8_t *dst, size_t pitch, const uint8_t *src, size_t src_size, unsigned width, unsigned height,
		unsigned format);

// Direct single-block decoders (4x4 texels written directly into `dst` with row stride `pitch` bytes).
// Caller guarantees `dst` holds 4 rows of `pitch` bytes (at least 4*channels bytes per row) and `block` holds
// one complete block of `format`.
void blocks_decode_block_rgba(const uint8_t *block, uint8_t *dst, size_t pitch, unsigned format);
void blocks_decode_block_r8(const uint8_t *block, uint8_t *dst, size_t pitch, unsigned format);
void blocks_decode_block_rg8(const uint8_t *block, uint8_t *dst, size_t pitch, unsigned format);

// Fast BCn -> ETC2/EAC single-block transcoder.
// Writes 8 bytes (RGB8_ETC2 / RGB8_PUNCHTHROUGH_ALPHA1_ETC2 / R11_EAC) or 16 bytes (RGBA8_ETC2_EAC / RG11_EAC)
// into `dst` and returns the number of bytes written (8 or 16), or 0 if `format` is not transcoded.
int blocks_transcode_etc2_block(const uint8_t *block, uint8_t *dst, unsigned format);

#endif
