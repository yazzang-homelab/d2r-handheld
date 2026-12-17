// Native 2D path for the measured UI pipelines. The game draws axis-aligned quads into an
// RGBA8 layer. Use the game's projection, texture coordinates, tint and clipping rectangle.
#include "nvn.h"
#include "blocks.h"
#include <math.h>
#include <string.h>

#define SOLID  UINT64_C(0x7e00a344a1249596)
#define GLYPH  UINT64_C(0x457d658fec890b13)
#define SPRITE UINT64_C(0x661771bbf872db1f)

typedef struct { float x, y, z, u, v; } Vertex;

typedef struct {
	const uint8_t *data;
	size_t bytes, pitch;
	int width, height, format;
	unsigned gob_height;
} Image;

static bool image(Image *out, const Texture *t, const TextureView *v) {
	if (!v || !t || !t->device || !t->pool || !t->pool->memory || t->shape.samples > 1) return false;
	int layer = v->set & VIEW_LAYERS ? v->base_layer : 0;
	int level = v->set & VIEW_LEVELS ? v->base_level : 0;
	const TextureShape *s = &t->shape;
	if (s->format <= 0 || s->format >= nvn_format_count || !nvn_formats[s->format].bytes) return false;
	if (s->width < 1 || s->width > TEXTURE_EXTENT_MAX || s->height < 1 || s->height > TEXTURE_EXTENT_MAX ||
		s->levels < 1 || s->levels > 15 || s->depth < 1) return false;
	if ((unsigned)level >= (unsigned)s->levels || (unsigned)layer >= (unsigned)nvn_layer_count(s)) return false;
	int format = v->set & VIEW_FORMAT ? v->format : s->format;
	if (format <= 0 || format >= nvn_format_count || !nvn_formats[format].bytes) return false;
	if (memcmp(nvn_formats + format, nvn_formats + s->format, sizeof(NvnFormat))) return false;
	if ((size_t)t->offset > t->pool->size || t->storage_size > t->pool->size - t->offset) return false;
	size_t offset = nvn_level_offset(s, layer, level);
	if (offset >= t->storage_size) return false;
	out->data = t->pool->memory + t->offset + offset;
	out->width = nvn_level_extent(s->width, level);
	out->height = nvn_level_extent(s->height, level);
	out->format = format;
	const NvnFormat *f = nvn_formats + format;
	size_t row_bytes = ((out->width + f->width - 1) / f->width) * f->bytes;
	out->pitch = nvn_shape_is_linear(s) ? (size_t)s->stride : row_bytes;
	if (out->pitch < row_bytes || out->pitch > TEXTURE_STRIDE_MAX) return false;
	out->bytes = t->storage_size - offset;
	out->gob_height = 0;
	if (s->packaged_layout) {
		// The packaged UI atlases are block-linear. The low byte encodes log2(GOBs per block).
		unsigned log = s->packaged_layout & 255;
		if (log > 5 || layer || level || f->width != 4) return false;
		out->gob_height = 1u << log;
		out->pitch = (out->pitch + 63) & ~(size_t)63;
		// The packaged file includes padding beyond the logical rows. Bound accesses by the
		// aligned physical footprint and the memory pool, never by the next logical mip.
		size_t rows = (out->height + 3) / 4, align = 8 * out->gob_height;
		out->bytes = out->pitch * ((rows + align - 1) & ~(align - 1));
		if (out->bytes > t->pool->size - t->offset) return false;
	}
	return out->pitch * ((out->height + f->height - 1) / f->height) <= out->bytes;
}

// One decoded block is reused for adjacent samples. The cache belongs to this draw only: the
// application recycles descriptors and can update the backing store on the next command.
typedef struct { const uint8_t *block; uint8_t rgba[4 * 4 * 4]; } Block;

static const uint8_t *sample(const Image *s, unsigned x, unsigned y, Block *cache) {
	if (s->format == 37 || s->format == 56) return s->data + y * s->pitch + 4 * x;
	const NvnFormat *f = nvn_formats + s->format;
	if (f->width != 4 || f->height != 4) return NULL;
	unsigned xb = x / 4 * f->bytes, row = y / 4;
	size_t pos = row * s->pitch + xb;
	if (s->gob_height) {
		unsigned bh = s->gob_height;
		pos = (row / (8 * bh)) * s->pitch * 8 * bh + (xb / 64) * 512 * bh + (row / 8 % bh) * 512;
		pos += (xb & 32) * 8 + (row & 6) * 32 + (xb & 16) * 2 + (row & 1) * 16 + (xb & 15);
	}
	if (pos + f->bytes > s->bytes) return NULL;
	if (cache->block != s->data + pos) {
		if (!blocks_decode_rgba(cache->rgba, 16, s->data + pos, f->bytes, 4, 4, s->format)) return NULL;
		cache->block = s->data + pos;
	}
	return cache->rgba + 4 * ((y & 3) * 4 + (x & 3));
}

static int pixel(float x, int limit) {
	return !(x > 0) ? 0 : x >= limit ? limit : (int)(x + .5f);
}
static int texel(float x, int limit) {
	return !(x > 0) ? 0 : x >= limit ? limit - 1 : (int)x;
}

void nvn_draw_sprite(Queue *q, const Texture *source, const TextureView *view) {
	if (q->shader != SOLID && q->shader != GLYPH && q->shader != SPRITE) return;
	if (!q->vertices || q->stride != sizeof(Vertex) || q->vertex_bytes < 4 * sizeof(Vertex)) return;
	if (q->uniform_bytes[0] < 64 || q->uniform_bytes[1] < 32 || !q->uniforms[0] || !q->uniforms[1]) return;
	Image dst, src = {0};
	if (!image(&dst, q->colors[0], q->color_views) || (dst.format != 37 && dst.format != 56)) return;
	if (q->shader != SOLID && !image(&src, source, view)) return;
	if (q->shader == GLYPH && src.format != 1) return;
	if (q->shader == SPRITE && src.format != 37 && src.format != 56 && (src.format < 65 || src.format > 80)) return;
	Vertex v[4];
	float m[16], tint[8];
	memcpy(v, q->vertices, sizeof v);
	memcpy(m, q->uniforms[0], sizeof m);
	memcpy(tint, q->uniforms[1], sizeof tint);
	if (m[1] || m[4] || m[15] != 1 || v[0].y != v[1].y || v[0].x != v[2].x) return;
	float x0 = (v[0].x * m[0] + m[12] + 1) * dst.width * .5f;
	float x1 = (v[1].x * m[0] + m[12] + 1) * dst.width * .5f;
	float y0 = (v[0].y * m[5] + m[13] + 1) * dst.height * .5f;
	float y1 = (v[2].y * m[5] + m[13] + 1) * dst.height * .5f;
	int l = pixel(fminf(x0,x1),dst.width), r = pixel(fmaxf(x0,x1),dst.width);
	int t = pixel(fminf(y0,y1),dst.height), b = pixel(fmaxf(y0,y1),dst.height);
	if (q->has_scissor) {
		if (l < q->scissor[0]) l = q->scissor[0];
		if (t < q->scissor[1]) t = q->scissor[1];
		int64_t right = (int64_t)q->scissor[0] + q->scissor[2], bottom = (int64_t)q->scissor[1] + q->scissor[3];
		if (right <= l || bottom <= t) return;
		if (right < r) r = right;
		if (bottom < b) b = bottom;
	}
	if (l >= r || t >= b) return;
	q->ui_target = q->colors[0];
	q->sprites++;
	int color[4];
	for (int c = 0; c < 4; c++) color[c] = pixel(255 * tint[c], 255);
	if (!color[3]) return;
	float du = src.width * (v[1].u - v[0].u) / (x1 - x0);
	float dv = src.height * (v[2].v - v[0].v) / (y1 - y0);
	Block cache = {0};
	for (int y = t; y < b; y++) {
		uint8_t *out = (uint8_t *)dst.data + dst.pitch * y + 4 * l;
		int sy = texel(v[0].v * src.height + (y + .5f - y0) * dv, src.height);
		if (q->shader == SOLID && color[3] == 255 && !color[0] && !color[1] && !color[2]) {
			for (int x = l; x < r; x++, out += 4) memcpy(out, &(uint32_t){0xff000000}, 4);
			q->samples_passed += r - l;
			continue;
		}
		for (int x = l; x < r; x++, out += 4) {
			int sx = texel(v[0].u * src.width + (x + .5f - x0) * du, src.width);
			const uint8_t *rgba = NULL;
			int alpha = color[3];
			if (q->shader == GLYPH) alpha = alpha * src.data[sy * src.pitch + sx] / 255;
			if (q->shader == SPRITE) {
				rgba = sample(&src, sx, sy, &cache);
				if (!rgba) return;
				alpha = alpha * rgba[3] / 255;
			}
			if (!alpha) continue;
			for (int c = 0; c < 3; c++) {
				int value = rgba ? (rgba[c] * color[c] + 127) / 255 : color[c];
				out[c] = (value * alpha + out[c] * (255 - alpha) + 127) / 255;
			}
			out[3] = alpha + (out[3] * (255 - alpha) + 127) / 255;
			q->samples_passed++;
		}
	}
}
