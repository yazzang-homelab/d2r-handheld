// Texture storage layout and the copies between buffers and textures. Storage is laid out layer after layer
// (a 3D texture is one layer), in each the levels one after another, each level as rows of blocks, so a copy
// is a set of row copies and touches nothing outside the box it was given.
#include "nvn.h"
#include <string.h>

// Bytes in one block of texels and the block's size in texels, by format number. Zero bytes: not a format
// the runtime knows. The game's own table of bytes per block agrees with this one for every format it uses.
const NvnFormat nvn_formats[] = {
	{0, 0, 0}, {1, 1, 1}, {1, 1, 1}, {1, 1, 1}, {1, 1, 1}, {2, 1, 1}, {2, 1, 1}, {2, 1, 1}, {2, 1, 1}, {2, 1, 1}, {4, 1, 1}, {4, 1, 1},
	{4, 1, 1}, {2, 1, 1}, {2, 1, 1}, {2, 1, 1}, {2, 1, 1}, {4, 1, 1}, {4, 1, 1}, {4, 1, 1}, {4, 1, 1}, {4, 1, 1}, {8, 1, 1}, {8, 1, 1},
	{8, 1, 1}, {3, 1, 1}, {3, 1, 1}, {3, 1, 1}, {3, 1, 1}, {6, 1, 1}, {6, 1, 1}, {6, 1, 1}, {6, 1, 1}, {6, 1, 1}, {12, 1, 1}, {12, 1, 1},
	{12, 1, 1}, {4, 1, 1}, {4, 1, 1}, {4, 1, 1}, {4, 1, 1}, {8, 1, 1}, {8, 1, 1}, {8, 1, 1}, {8, 1, 1}, {8, 1, 1}, {16, 1, 1}, {16, 1, 1},
	{16, 1, 1}, {1, 1, 1}, {2, 1, 1}, {4, 1, 1}, {4, 1, 1}, {4, 1, 1}, {8, 1, 1}, {4, 1, 1}, {4, 1, 1}, {2, 1, 1}, {2, 1, 1}, {2, 1, 1},
	{2, 1, 1}, {4, 1, 1}, {4, 1, 1}, {4, 1, 1}, {4, 1, 1}, {8, 4, 4}, {8, 4, 4}, {16, 4, 4}, {16, 4, 4}, {8, 4, 4}, {8, 4, 4}, {16, 4, 4},
	{16, 4, 4}, {8, 4, 4}, {8, 4, 4}, {16, 4, 4}, {16, 4, 4}, {16, 4, 4}, {16, 4, 4}, {16, 4, 4}, {16, 4, 4}, {0, 0, 0}, {0, 0, 0}, {0, 0, 0},
	{0, 0, 0}, {0, 0, 0}, {0, 0, 0}, {0, 0, 0}, {0, 0, 0}, {0, 0, 0}, {0, 0, 0}, {0, 0, 0}, {0, 0, 0}, {0, 0, 0}, {0, 0, 0}, {0, 0, 0},
	{0, 0, 0}, {0, 0, 0}, {0, 0, 0}, {0, 0, 0}, {0, 0, 0}, {0, 0, 0}, {0, 0, 0}, {0, 0, 0}, {0, 0, 0}, {0, 0, 0}, {0, 0, 0}, {0, 0, 0},
	{0, 0, 0}, {0, 0, 0}, {0, 0, 0}, {0, 0, 0}, {0, 0, 0}, {0, 0, 0}, {0, 0, 0}, {0, 0, 0}, {0, 0, 0}, {0, 0, 0}, {0, 0, 0}, {0, 0, 0},
	{0, 0, 0}, {16, 4, 4}, {16, 5, 4}, {16, 5, 5}, {16, 6, 5}, {16, 6, 6}, {16, 8, 5}, {16, 8, 6}, {16, 8, 8}, {16, 10, 5}, {16, 10, 6}, {16, 10, 8},
	{16, 10, 10}, {16, 12, 10}, {16, 12, 12}, {16, 4, 4}, {16, 5, 4}, {16, 5, 5}, {16, 6, 5}, {16, 6, 6}, {16, 8, 5}, {16, 8, 6}, {16, 8, 8}, {16, 10, 5},
	{16, 10, 6}, {16, 10, 8}, {16, 10, 10}, {16, 12, 10}, {16, 12, 12}, {2, 1, 1}, {2, 1, 1}, {2, 1, 1}, {2, 1, 1}, {4, 1, 1}, {4, 1, 1}, {4, 1, 1},
	{4, 1, 1},
};
const int nvn_format_count = sizeof nvn_formats / sizeof nvn_formats[0];

bool nvn_shape_is_linear(const TextureShape *s) {
	return (s->flags & (TEXTURE_LINEAR | TEXTURE_LINEAR_RENDER_TARGET)) != 0 && s->stride > 0;
}

int nvn_level_extent(int extent, int level) {
	return extent >> level > 1 ? extent >> level : 1;
}

size_t nvn_packaged_pitch(const TextureShape *s) {
	if (s->format <= 0 || s->format >= nvn_format_count || !nvn_formats[s->format].bytes || s->width <= 0) return 0;
	const NvnFormat *f = &nvn_formats[s->format];
	return ((size_t)((s->width + f->width - 1) / f->width) * f->bytes + 63) & ~(size_t)63;
}

size_t nvn_packaged_bytes(const TextureShape *s) {
	unsigned log = (unsigned)(s->packaged_layout & 255); // log2 of the GOBs in a block's height
	size_t pitch = nvn_packaged_pitch(s);
	if (!pitch || log > 5 || s->height <= 0) return 0;
	size_t rows = (size_t)(s->height + nvn_formats[s->format].height - 1) / nvn_formats[s->format].height, align = (size_t)8 << log;
	return pitch * ((rows + align - 1) & ~(align - 1));
}

size_t nvn_packaged_level(const TextureShape *s, int level, size_t *pitch, unsigned *block_height) {
	unsigned log = (unsigned)(s->packaged_layout & 255);
	if (s->format <= 0 || s->format >= nvn_format_count || !nvn_formats[s->format].bytes || s->width <= 0 || s->height <= 0 || log > 5) return 0;
	const NvnFormat *f = &nvn_formats[s->format];
	size_t across = ((size_t)nvn_level_extent(s->width, level) + f->width - 1) / f->width;
	size_t down = ((size_t)nvn_level_extent(s->height, level) + f->height - 1) / f->height;
	// A level too short for a block of that many GOBs has blocks of fewer.
	unsigned gobs = 1u << log;
	while (gobs > 1 && down <= gobs * 8 / 2) gobs >>= 1;
	size_t row = (across * f->bytes + 63) & ~(size_t)63, align = (size_t)8 * gobs;
	if (pitch) *pitch = row;
	if (block_height) *block_height = gobs;
	return row * ((down + align - 1) & ~(align - 1));
}

size_t nvn_packaged_layer_bytes(const TextureShape *s) {
	size_t bytes = 0;
	unsigned gobs = 1;
	for (int level = 0; level < s->levels; level++) {
		unsigned level_gobs;
		size_t size = nvn_packaged_level(s, level, NULL, &level_gobs);
		if (!size) return 0;
		if (level == 0) gobs = level_gobs;
		bytes += size;
	}
	// Layers start on whole blocks of GOBs.
	size_t block = (size_t)512 * gobs;
	return nvn_layer_count(s) > 1 ? (bytes + block - 1) / block * block : bytes;
}

size_t nvn_level_bytes(const TextureShape *s, int level) {
	if (nvn_shape_is_linear(s)) return (size_t)s->stride * (size_t)nvn_level_extent(s->height, level);
	size_t across = ((size_t)nvn_level_extent(s->width, level) + nvn_formats[s->format].width - 1) / nvn_formats[s->format].width;
	size_t down = ((size_t)nvn_level_extent(s->height, level) + nvn_formats[s->format].height - 1) / nvn_formats[s->format].height;
	size_t slices = s->target == TARGET_3D ? (size_t)nvn_level_extent(s->depth, level) : 1;
	return across * down * slices * nvn_formats[s->format].bytes * (s->samples > 1 ? (size_t)s->samples : 1);
}

int nvn_layer_count(const TextureShape *s) {
	return s->target == TARGET_3D ? 1 : s->depth;
}

// Bytes from the start of the storage to `level` of `layer`. One past the last level is the next layer.
size_t nvn_level_offset(const TextureShape *s, int layer, int level) {
	size_t layer_bytes = 0, before = 0;
	for (int l = 0; l < s->levels; l++) {
		if (l < level) before += nvn_level_bytes(s, l);
		layer_bytes += nvn_level_bytes(s, l);
	}
	return (size_t)layer * layer_bytes + before;
}

enum { COPY_BYTES_MAX = (size_t)1 << 30 }; // one copy never moves more than this

static size_t checked_mul(size_t a, size_t b, const char *what) {
	size_t r;
	if (__builtin_mul_overflow(a, b, &r)) rt_die("texture copy: %s overflows", what);
	return r;
}

static size_t checked_add(size_t a, size_t b, const char *what) {
	size_t r;
	if (__builtin_add_overflow(a, b, &r)) rt_die("texture copy: %s overflows", what);
	return r;
}

void nvn_copy_texels(const Texture *texture, const TextureView *view, const int32_t box[6], uint64_t buffer, ptrdiff_t stride,
					 uint32_t flags, bool upload) {
	const TextureShape *s = &texture->shape;
	if (flags != 0) rt_die("texture copy: flags 0x%x are not supported", flags);
	if (texture->device == NULL || texture->pool == NULL || texture->pool->memory == NULL)
		rt_die("texture copy: the texture has no storage to access");
	// POOL_CPU_NO_ACCESS constrains application mapping, not the transfer engine. Our backend
	// uses the host backing store even for GPU-only textures.
	if (s->samples > 1) rt_die("texture copy: multisample textures are not supported");
	if (s->target == TARGET_BUFFER) rt_die("texture copy: buffer textures are not supported");
	if (buffer == 0) rt_die("texture copy: no buffer address");
	if (stride < 0 || stride > TEXTURE_STRIDE_MAX) rt_die("texture copy: row stride %td", stride);

	uint8_t set = view != NULL ? view->set : 0;
	int level = set & VIEW_LEVELS ? view->base_level : 0, base_layer = set & VIEW_LAYERS ? view->base_layer : 0;
	if (set & VIEW_FORMAT) {
		if (view->format <= 0 || view->format >= nvn_format_count) rt_die("texture copy: view format %d", view->format);
		const NvnFormat *v = &nvn_formats[view->format], *t = &nvn_formats[s->format];
		if (v->bytes != t->bytes || v->width != t->width || v->height != t->height)
			rt_die("texture copy: view format %d has different blocks than the texture's %d", view->format, s->format);
	}
	int layers = nvn_layer_count(s);
	if (level < 0 || level >= s->levels || base_layer < 0 || base_layer >= layers)
		rt_die("texture copy: level %d of layer %d is not in the texture", level, base_layer);

	const NvnFormat *f = &nvn_formats[s->format];
	int64_t x = box[0], y = box[1], z = box[2], w = box[3], h = box[4], d = box[5];
	int64_t lw = nvn_level_extent(s->width, level), lh = nvn_level_extent(s->height, level);
	bool volume = s->target == TARGET_3D;
	int64_t depth_limit = volume ? nvn_level_extent(s->depth, level) : layers - base_layer;
	if (x < 0 || y < 0 || z < 0 || w < 1 || h < 1 || d < 1 || x + w > lw || y + h > lh || z + d > depth_limit)
		rt_die("texture copy: box %lldx%lldx%lld at %lld,%lld,%lld is not inside level %d of %lldx%lld with %lld layers or slices",
			   (long long)w, (long long)h, (long long)d, (long long)x, (long long)y, (long long)z, level, (long long)lw,
			   (long long)lh, (long long)depth_limit);
	// A block is copied whole: the box starts on a block, and ends on one or at the edge of the level.
	if (x % f->width || y % f->height || (w % f->width && x + w != lw) || (h % f->height && y + h != lh))
		rt_die("texture copy: box %lldx%lld at %lld,%lld is not on %dx%d texel blocks", (long long)w, (long long)h, (long long)x,
			   (long long)y, f->width, f->height);

	size_t bx = (size_t)x / f->width, by = (size_t)y / f->height;
	size_t block_cols = ((size_t)w + f->width - 1) / f->width, block_rows = ((size_t)h + f->height - 1) / f->height;
	size_t level_cols = ((size_t)lw + f->width - 1) / f->width, level_rows = ((size_t)lh + f->height - 1) / f->height;
	size_t row_bytes = checked_mul(block_cols, f->bytes, "row"), texel_pitch = checked_mul(level_cols, f->bytes, "row");
	size_t slice_pitch = checked_mul(texel_pitch, level_rows, "slice");
	if (nvn_shape_is_linear(s)) {
		texel_pitch = (size_t)s->stride;
		if (texel_pitch < checked_mul(level_cols, f->bytes, "row")) rt_die("texture copy: stride %td is shorter than a row", s->stride);
		slice_pitch = checked_mul(texel_pitch, level_rows, "slice");
	}
	size_t buffer_pitch = stride != 0 ? (size_t)stride : row_bytes;
	if (buffer_pitch < row_bytes) rt_die("texture copy: row stride %td is shorter than %zu bytes of a row", stride, row_bytes);
	size_t buffer_slice = checked_mul(buffer_pitch, block_rows, "slice");
	size_t buffer_total = checked_mul(buffer_slice, (size_t)d, "buffer");
	if (checked_mul(row_bytes, checked_mul(block_rows, (size_t)d, "copy"), "copy") > COPY_BYTES_MAX)
		rt_die("texture copy: more than 0x%zx bytes", (size_t)COPY_BYTES_MAX);
	if (buffer_total - (buffer_pitch - row_bytes) > UINT64_MAX - buffer) rt_die("texture copy: buffer address wraps");

	uint8_t *storage = texture->pool->memory + texture->offset;
	for (int64_t i = 0; i < d; i++) {
		int layer = volume ? 0 : base_layer + (int)(z + i);
		size_t slice = volume ? (size_t)(z + i) : 0;
		size_t slice_start = checked_add(nvn_level_offset(s, layer, level), checked_mul(slice, slice_pitch, "slice"), "offset");
		// Last byte of the slice's rows that the copy reaches, to check against the storage and pool.
		size_t last = checked_add(
			slice_start,
			checked_add(checked_mul(by + block_rows - 1, texel_pitch, "offset"), checked_mul(bx + block_cols, f->bytes, "offset"), "offset"),
			"offset");
		if (last > texture->storage_size || (size_t)texture->offset > texture->pool->size ||
			last > texture->pool->size - (size_t)texture->offset)
			rt_die("texture copy: reaches 0x%zx bytes into storage of 0x%zx bytes", last, texture->storage_size);
		for (size_t r = 0; r < block_rows; r++) {
			uint8_t *texels = storage + slice_start + (by + r) * texel_pitch + bx * f->bytes;
			uint8_t *memory = (uint8_t *)(uintptr_t)buffer + (size_t)i * buffer_slice + r * buffer_pitch;
			if (upload) memcpy(texels, memory, row_bytes);
			else memcpy(memory, texels, row_bytes);
		}
	}
}

// One side of a texture-to-texture copy: the level and layers the view selects and the box in them.
typedef struct {
	const Texture *texture;
	const NvnFormat *format;
	int level, base_layer;
	bool volume;
	int64_t x, y, z, w, h, d, level_width, level_height;
	size_t pitch, slice_pitch;
	uintptr_t first, end; // addresses of the copy's first byte and one past its last
} CopySide;

static void copy_side(CopySide *c, const Texture *texture, const TextureView *view, const int32_t box[6], const char *which) {
	if (texture == NULL) rt_die("texture copy: no %s texture", which);
	const TextureShape *s = &texture->shape;
	if (texture->device == NULL || texture->pool == NULL || texture->pool->memory == NULL)
		rt_die("texture copy: the %s texture has no storage to access", which);
	if (s->format <= 0 || s->format >= nvn_format_count || nvn_formats[s->format].bytes == 0)
		rt_die("texture copy: %s format %d", which, s->format);
	if (s->samples > 1) rt_die("texture copy: multisample %s textures are not supported", which);
	if (s->target == TARGET_BUFFER) rt_die("texture copy: %s buffer textures are not supported", which);
	uint8_t set = view != NULL ? view->set : 0;
	*c = (CopySide){.texture = texture, .format = &nvn_formats[s->format], .volume = s->target == TARGET_3D};
	c->level = set & VIEW_LEVELS ? view->base_level : 0;
	c->base_layer = set & VIEW_LAYERS ? view->base_layer : 0;
	if (set & VIEW_FORMAT) {
		if (view->format <= 0 || view->format >= nvn_format_count) rt_die("texture copy: %s view format %d", which, view->format);
		const NvnFormat *v = &nvn_formats[view->format];
		if (v->bytes != c->format->bytes || v->width != c->format->width || v->height != c->format->height)
			rt_die("texture copy: %s view format %d has different blocks than the texture's %d", which, view->format, s->format);
	}
	int layers = nvn_layer_count(s);
	if (c->level < 0 || c->level >= s->levels || c->base_layer < 0 || c->base_layer >= layers)
		rt_die("texture copy: %s level %d of layer %d is not in the texture", which, c->level, c->base_layer);
	c->x = box[0], c->y = box[1], c->z = box[2], c->w = box[3], c->h = box[4], c->d = box[5];
	c->level_width = nvn_level_extent(s->width, c->level), c->level_height = nvn_level_extent(s->height, c->level);
	int64_t depth_limit = c->volume ? nvn_level_extent(s->depth, c->level) : layers - c->base_layer;
	if (c->x < 0 || c->y < 0 || c->z < 0 || c->w < 1 || c->h < 1 || c->d < 1 || c->x + c->w > c->level_width ||
		c->y + c->h > c->level_height || c->z + c->d > depth_limit)
		rt_die("texture copy: %s box %lldx%lldx%lld at %lld,%lld,%lld is not inside level %d of %lldx%lld with %lld layers or slices",
			   which, (long long)c->w, (long long)c->h, (long long)c->d, (long long)c->x, (long long)c->y, (long long)c->z,
			   c->level, (long long)c->level_width, (long long)c->level_height, (long long)depth_limit);
	const NvnFormat *f = c->format;
	if (c->x % f->width || c->y % f->height)
		rt_die("texture copy: %s box at %lld,%lld is not on %dx%d texel blocks", which, (long long)c->x, (long long)c->y, f->width,
			   f->height);
	size_t level_cols = ((size_t)c->level_width + f->width - 1) / f->width;
	size_t level_rows = ((size_t)c->level_height + f->height - 1) / f->height;
	c->pitch = checked_mul(level_cols, f->bytes, "row");
	if (nvn_shape_is_linear(s)) {
		if ((size_t)s->stride < c->pitch) rt_die("texture copy: %s stride %td is shorter than a row", which, s->stride);
		c->pitch = (size_t)s->stride;
	}
	c->slice_pitch = checked_mul(c->pitch, level_rows, "slice");
}

// An extent the two sides share, in texels from `at` in a level `limit` texels across: it has to end on a
// block, or at the level's edge on either side. Where only the other side ends at its edge inside a block,
// this side's whole block takes the partial one. Returns the extent to give this side's copies.
static int64_t copy_extent(int64_t at, int64_t size, int64_t limit, int block, bool other_at_edge, const char *what) {
	int64_t whole = (size + block - 1) / block * block;
	if (size % block == 0 || at + size == limit) return size;
	if (!other_at_edge || at + whole > limit)
		rt_die("texture copy: %s %lld at %lld does not end on a block of %d or at the level's edge", what, (long long)size,
			   (long long)at, block);
	return whole;
}

static void copy_span(CopySide *c, size_t cols, size_t rows, const char *which) {
	const Texture *t = c->texture;
	const TextureShape *s = &t->shape;
	const NvnFormat *f = c->format;
	size_t bx = (size_t)c->x / f->width, by = (size_t)c->y / f->height;
	int64_t last = c->z + c->d - 1;
	size_t first = checked_add(nvn_level_offset(s, c->volume ? 0 : c->base_layer + (int)c->z, c->level),
							   checked_add(checked_mul(c->volume ? (size_t)c->z : 0, c->slice_pitch, "slice"),
										   checked_add(checked_mul(by, c->pitch, "offset"), bx * f->bytes, "offset"), "offset"),
							   "offset");
	size_t end = checked_add(nvn_level_offset(s, c->volume ? 0 : c->base_layer + (int)last, c->level),
							 checked_add(checked_mul(c->volume ? (size_t)last : 0, c->slice_pitch, "slice"),
										 checked_add(checked_mul(by + rows - 1, c->pitch, "offset"),
													 checked_mul(bx + cols, f->bytes, "offset"), "offset"),
										 "offset"),
							 "offset");
	if (end > t->storage_size || t->offset < 0 || (size_t)t->offset > t->pool->size || end > t->pool->size - (size_t)t->offset)
		rt_die("texture copy: %s reaches 0x%zx bytes into storage of 0x%zx bytes", which, end, t->storage_size);
	c->first = (uintptr_t)(t->pool->memory + t->offset) + first;
	c->end = (uintptr_t)(t->pool->memory + t->offset) + end;
}

static bool same_layout(const Texture *a, const Texture *b) {
	const TextureShape *s = &a->shape, *t = &b->shape;
	return a->pool->memory + a->offset == b->pool->memory + b->offset && s->stride == t->stride &&
		   nvn_shape_is_linear(s) == nvn_shape_is_linear(t) && s->target == t->target && s->width == t->width &&
		   s->height == t->height && s->depth == t->depth && s->levels == t->levels && s->samples == t->samples &&
		   s->packaged_layout == t->packaged_layout && nvn_formats[s->format].bytes == nvn_formats[t->format].bytes &&
		   nvn_formats[s->format].width == nvn_formats[t->format].width &&
		   nvn_formats[s->format].height == nvn_formats[t->format].height;
}

static bool ranges_meet(int64_t a, int64_t an, int64_t b, int64_t bn) {
	return a < b + bn && b < a + an;
}

enum { COPY_TILE_BYTES = 8192 }; // the copy goes through this much stack, a tile at a time

void nvn_copy_texture(const Texture *src, const TextureView *sv, const int32_t sb[6], const Texture *dst, const TextureView *dv,
					  const int32_t db[6], uint32_t flags) {
	if (flags != 0) rt_die("texture copy: flags 0x%x are not supported", flags);
	if (sb == NULL || db == NULL) rt_die("texture copy: no box");
	CopySide s, d;
	copy_side(&s, src, sv, sb, "source");
	copy_side(&d, dst, dv, db, "destination");
	const NvnFormat *f = s.format;
	if (f->bytes != d.format->bytes || f->width != d.format->width || f->height != d.format->height)
		rt_die("texture copy: formats %d and %d have different blocks", src->shape.format, dst->shape.format);
	if (s.w != d.w || s.h != d.h || s.d != d.d)
		rt_die("texture copy: scaling %lldx%lldx%lld to %lldx%lldx%lld is not supported", (long long)s.w, (long long)s.h,
			   (long long)s.d, (long long)d.w, (long long)d.h, (long long)d.d);
	bool s_right = s.x + s.w == s.level_width, d_right = d.x + d.w == d.level_width;
	bool s_bottom = s.y + s.h == s.level_height, d_bottom = d.y + d.h == d.level_height;
	int64_t sw = copy_extent(s.x, s.w, s.level_width, f->width, d_right, "source width");
	int64_t dw = copy_extent(d.x, d.w, d.level_width, f->width, s_right, "destination width");
	int64_t sh = copy_extent(s.y, s.h, s.level_height, f->height, d_bottom, "source height");
	int64_t dh = copy_extent(d.y, d.h, d.level_height, f->height, s_bottom, "destination height");
	size_t cols = ((size_t)s.w + f->width - 1) / f->width, rows = ((size_t)s.h + f->height - 1) / f->height;
	if (checked_mul(checked_mul(cols, f->bytes, "row"), checked_mul(rows, (size_t)s.d, "copy"), "copy") > COPY_BYTES_MAX)
		rt_die("texture copy: more than 0x%zx bytes", (size_t)COPY_BYTES_MAX);
	copy_span(&s, cols, rows, "source");
	copy_span(&d, cols, rows, "destination");

	// Tiles are read whole before they are written, so only bytes both sides touch can go wrong.
	if (s.first < d.end && d.first < s.end) {
		if (!same_layout(src, dst)) rt_die("texture copy: source and destination storage overlap");
		int64_t sz = s.volume ? s.z : s.base_layer + s.z, dz = d.volume ? d.z : d.base_layer + d.z;
		int64_t bw = f->width, bh = f->height;
		if (s.level == d.level && ranges_meet(sz, s.d, dz, d.d) && ranges_meet(s.x / bw, (int64_t)cols, d.x / bw, (int64_t)cols) &&
			ranges_meet(s.y / bh, (int64_t)rows, d.y / bh, (int64_t)rows))
			rt_die("texture copy: source and destination regions overlap");
	}

	uint8_t tile[COPY_TILE_BYTES];
	size_t tile_cols = cols < COPY_TILE_BYTES / f->bytes ? cols : COPY_TILE_BYTES / f->bytes;
	size_t tile_rows = COPY_TILE_BYTES / (tile_cols * f->bytes);
	if (tile_rows > rows) tile_rows = rows;
	int64_t step_x = (int64_t)tile_cols * f->width, step_y = (int64_t)tile_rows * f->height;
	for (int64_t i = 0; i < s.d; i++)
		for (int64_t y = 0; y < sh; y += step_y)
			for (int64_t x = 0; x < sw; x += step_x) {
				int32_t from[6] = {(int32_t)(s.x + x), (int32_t)(s.y + y), (int32_t)(s.z + i),
								   (int32_t)(sw - x < step_x ? sw - x : step_x), (int32_t)(sh - y < step_y ? sh - y : step_y), 1};
				int32_t to[6] = {(int32_t)(d.x + x), (int32_t)(d.y + y), (int32_t)(d.z + i),
								 (int32_t)(dw - x < step_x ? dw - x : step_x), (int32_t)(dh - y < step_y ? dh - y : step_y), 1};
				nvn_copy_texels(src, sv, from, (uint64_t)(uintptr_t)tile, 0, 0, false);
				nvn_copy_texels(dst, dv, to, (uint64_t)(uintptr_t)tile, 0, 0, true);
			}
}
