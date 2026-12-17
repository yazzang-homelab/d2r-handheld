// The renderer's textures; see gputex.h.
#include "gputex.h"
#include "blocks.h"
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#ifdef __aarch64__
#include <arm_neon.h>
#endif

// Mandatory GLES 3.0+ ETC2/EAC compressed internal formats.
#ifndef GL_COMPRESSED_R11_EAC
#define GL_COMPRESSED_R11_EAC 0x9270
#define GL_COMPRESSED_SIGNED_R11_EAC 0x9271
#define GL_COMPRESSED_RG11_EAC 0x9272
#define GL_COMPRESSED_SIGNED_RG11_EAC 0x9273
#define GL_COMPRESSED_RGB8_ETC2 0x9274
#define GL_COMPRESSED_SRGB8_ETC2 0x9275
#define GL_COMPRESSED_RGB8_PUNCHTHROUGH_ALPHA1_ETC2 0x9276
#define GL_COMPRESSED_SRGB8_PUNCHTHROUGH_ALPHA1_ETC2 0x9277
#define GL_COMPRESSED_RGBA8_ETC2_EAC 0x9278
#define GL_COMPRESSED_SRGB8_ALPHA8_ETC2_EAC 0x9279
#endif

// --- formats ---

enum { PLAIN, NORM16, SNORM16, BLOCKS }; // how texels in memory become what GL is given
enum { F_INT = 1, F_SIGNED = 2, F_SRGB = 4, F_DEPTH = 8, F_STENCIL = 16, F_COMPRESSED = 32 };

typedef struct {
	GLenum internal, format, type;
	uint8_t convert, flags, channels, texel_bytes; // channels and bytes of what GL is given, for conversions
} Format;

#define ASTC(i) [121 + i] = {0x93B0 + i, 0, 0, PLAIN, F_COMPRESSED, 0, 0}, [135 + i] = {0x93D0 + i, 0, 0, PLAIN, F_COMPRESSED | F_SRGB, 0, 0}
static const Format formats[] = {
	[1] = {GL_R8, GL_RED, GL_UNSIGNED_BYTE, PLAIN, 0, 1, 1},
	[2] = {GL_R8_SNORM, GL_RED, GL_BYTE, PLAIN, 0, 1, 1},
	[3] = {GL_R8UI, GL_RED_INTEGER, GL_UNSIGNED_BYTE, PLAIN, F_INT, 1, 1},
	[4] = {GL_R8I, GL_RED_INTEGER, GL_BYTE, PLAIN, F_INT | F_SIGNED, 1, 1},
	[5] = {GL_R16F, GL_RED, GL_HALF_FLOAT, PLAIN, 0, 1, 2},
	[6] = {GL_R16F, GL_RED, GL_HALF_FLOAT, NORM16, 0, 1, 2},
	[7] = {GL_R16F, GL_RED, GL_HALF_FLOAT, SNORM16, 0, 1, 2},
	[8] = {GL_R16UI, GL_RED_INTEGER, GL_UNSIGNED_SHORT, PLAIN, F_INT, 1, 2},
	[9] = {GL_R16I, GL_RED_INTEGER, GL_SHORT, PLAIN, F_INT | F_SIGNED, 1, 2},
	[10] = {GL_R32F, GL_RED, GL_FLOAT, PLAIN, 0, 1, 4},
	[11] = {GL_R32UI, GL_RED_INTEGER, GL_UNSIGNED_INT, PLAIN, F_INT, 1, 4},
	[12] = {GL_R32I, GL_RED_INTEGER, GL_INT, PLAIN, F_INT | F_SIGNED, 1, 4},
	[13] = {GL_RG8, GL_RG, GL_UNSIGNED_BYTE, PLAIN, 0, 2, 2},
	[14] = {GL_RG8_SNORM, GL_RG, GL_BYTE, PLAIN, 0, 2, 2},
	[15] = {GL_RG8UI, GL_RG_INTEGER, GL_UNSIGNED_BYTE, PLAIN, F_INT, 2, 2},
	[16] = {GL_RG8I, GL_RG_INTEGER, GL_BYTE, PLAIN, F_INT | F_SIGNED, 2, 2},
	[17] = {GL_RG16F, GL_RG, GL_HALF_FLOAT, PLAIN, 0, 2, 4},
	[18] = {GL_RG16F, GL_RG, GL_HALF_FLOAT, NORM16, 0, 2, 4},
	[19] = {GL_RG16F, GL_RG, GL_HALF_FLOAT, SNORM16, 0, 2, 4},
	[20] = {GL_RG16UI, GL_RG_INTEGER, GL_UNSIGNED_SHORT, PLAIN, F_INT, 2, 4},
	[21] = {GL_RG16I, GL_RG_INTEGER, GL_SHORT, PLAIN, F_INT | F_SIGNED, 2, 4},
	[22] = {GL_RG32F, GL_RG, GL_FLOAT, PLAIN, 0, 2, 8},
	[23] = {GL_RG32UI, GL_RG_INTEGER, GL_UNSIGNED_INT, PLAIN, F_INT, 2, 8},
	[24] = {GL_RG32I, GL_RG_INTEGER, GL_INT, PLAIN, F_INT | F_SIGNED, 2, 8},
	[25] = {GL_RGB8, GL_RGB, GL_UNSIGNED_BYTE, PLAIN, 0, 3, 3},
	[26] = {GL_RGB8_SNORM, GL_RGB, GL_BYTE, PLAIN, 0, 3, 3},
	[27] = {GL_RGB8UI, GL_RGB_INTEGER, GL_UNSIGNED_BYTE, PLAIN, F_INT, 3, 3},
	[28] = {GL_RGB8I, GL_RGB_INTEGER, GL_BYTE, PLAIN, F_INT | F_SIGNED, 3, 3},
	[29] = {GL_RGB16F, GL_RGB, GL_HALF_FLOAT, PLAIN, 0, 3, 6},
	[30] = {GL_RGB16F, GL_RGB, GL_HALF_FLOAT, NORM16, 0, 3, 6},
	[31] = {GL_RGB16F, GL_RGB, GL_HALF_FLOAT, SNORM16, 0, 3, 6},
	[32] = {GL_RGB16UI, GL_RGB_INTEGER, GL_UNSIGNED_SHORT, PLAIN, F_INT, 3, 6},
	[33] = {GL_RGB16I, GL_RGB_INTEGER, GL_SHORT, PLAIN, F_INT | F_SIGNED, 3, 6},
	[34] = {GL_RGB32F, GL_RGB, GL_FLOAT, PLAIN, 0, 3, 12},
	[35] = {GL_RGB32UI, GL_RGB_INTEGER, GL_UNSIGNED_INT, PLAIN, F_INT, 3, 12},
	[36] = {GL_RGB32I, GL_RGB_INTEGER, GL_INT, PLAIN, F_INT | F_SIGNED, 3, 12},
	[37] = {GL_RGBA8, GL_RGBA, GL_UNSIGNED_BYTE, PLAIN, 0, 4, 4},
	[38] = {GL_RGBA8_SNORM, GL_RGBA, GL_BYTE, PLAIN, 0, 4, 4},
	[39] = {GL_RGBA8UI, GL_RGBA_INTEGER, GL_UNSIGNED_BYTE, PLAIN, F_INT, 4, 4},
	[40] = {GL_RGBA8I, GL_RGBA_INTEGER, GL_BYTE, PLAIN, F_INT | F_SIGNED, 4, 4},
	[41] = {GL_RGBA16F, GL_RGBA, GL_HALF_FLOAT, PLAIN, 0, 4, 8},
	[42] = {GL_RGBA16F, GL_RGBA, GL_HALF_FLOAT, NORM16, 0, 4, 8},
	[43] = {GL_RGBA16F, GL_RGBA, GL_HALF_FLOAT, SNORM16, 0, 4, 8},
	[44] = {GL_RGBA16UI, GL_RGBA_INTEGER, GL_UNSIGNED_SHORT, PLAIN, F_INT, 4, 8},
	[45] = {GL_RGBA16I, GL_RGBA_INTEGER, GL_SHORT, PLAIN, F_INT | F_SIGNED, 4, 8},
	[46] = {GL_RGBA32F, GL_RGBA, GL_FLOAT, PLAIN, 0, 4, 16},
	[47] = {GL_RGBA32UI, GL_RGBA_INTEGER, GL_UNSIGNED_INT, PLAIN, F_INT, 4, 16},
	[48] = {GL_RGBA32I, GL_RGBA_INTEGER, GL_INT, PLAIN, F_INT | F_SIGNED, 4, 16},
	[49] = {GL_STENCIL_INDEX8, 0, 0, PLAIN, F_STENCIL, 0, 0},
	[50] = {GL_DEPTH_COMPONENT16, 0, 0, PLAIN, F_DEPTH, 0, 0},
	[51] = {GL_DEPTH_COMPONENT24, 0, 0, PLAIN, F_DEPTH, 0, 0},
	[52] = {GL_DEPTH_COMPONENT32F, 0, 0, PLAIN, F_DEPTH, 0, 0},
	[53] = {GL_DEPTH24_STENCIL8, 0, 0, PLAIN, F_DEPTH | F_STENCIL, 0, 0},
	[54] = {GL_DEPTH32F_STENCIL8, 0, 0, PLAIN, F_DEPTH | F_STENCIL, 0, 0},
	[55] = {GL_SRGB8_ALPHA8, GL_RGBA, GL_UNSIGNED_BYTE, PLAIN, F_SRGB, 4, 4},
	[56] = {GL_SRGB8_ALPHA8, GL_RGBA, GL_UNSIGNED_BYTE, PLAIN, F_SRGB, 4, 4},
	[57] = {GL_RGBA4, GL_RGBA, GL_UNSIGNED_SHORT_4_4_4_4, PLAIN, 0, 4, 2},
	[59] = {GL_RGB5_A1, GL_RGBA, GL_UNSIGNED_SHORT_5_5_5_1, PLAIN, 0, 4, 2},
	[60] = {GL_RGB565, GL_RGB, GL_UNSIGNED_SHORT_5_6_5, PLAIN, 0, 3, 2},
	[61] = {GL_RGB10_A2, GL_RGBA, GL_UNSIGNED_INT_2_10_10_10_REV, PLAIN, 0, 4, 4},
	[62] = {GL_RGB10_A2UI, GL_RGBA_INTEGER, GL_UNSIGNED_INT_2_10_10_10_REV, PLAIN, F_INT, 4, 4},
	[63] = {GL_R11F_G11F_B10F, GL_RGB, GL_UNSIGNED_INT_10F_11F_11F_REV, PLAIN, 0, 3, 4},
	[64] = {GL_RGB9_E5, GL_RGB, GL_UNSIGNED_INT_5_9_9_9_REV, PLAIN, 0, 3, 4},
	// Block compression the GPU does not have: transcoded to ETC2/EAC or decoded to bytes.
	[65] = {GL_RGBA8, GL_RGBA, GL_UNSIGNED_BYTE, BLOCKS, 0, 4, 4}, [66] = {GL_RGBA8, GL_RGBA, GL_UNSIGNED_BYTE, BLOCKS, 0, 4, 4},
	[67] = {GL_RGBA8, GL_RGBA, GL_UNSIGNED_BYTE, BLOCKS, 0, 4, 4}, [68] = {GL_RGBA8, GL_RGBA, GL_UNSIGNED_BYTE, BLOCKS, 0, 4, 4},
	[69] = {GL_SRGB8_ALPHA8, GL_RGBA, GL_UNSIGNED_BYTE, BLOCKS, F_SRGB, 4, 4}, [70] = {GL_SRGB8_ALPHA8, GL_RGBA, GL_UNSIGNED_BYTE, BLOCKS, F_SRGB, 4, 4},
	[71] = {GL_SRGB8_ALPHA8, GL_RGBA, GL_UNSIGNED_BYTE, BLOCKS, F_SRGB, 4, 4}, [72] = {GL_SRGB8_ALPHA8, GL_RGBA, GL_UNSIGNED_BYTE, BLOCKS, F_SRGB, 4, 4},
	[73] = {GL_R8, GL_RED, GL_UNSIGNED_BYTE, BLOCKS, 0, 1, 1}, [74] = {GL_R8, GL_RED, GL_UNSIGNED_BYTE, BLOCKS, 0, 1, 1},
	[75] = {GL_RG8, GL_RG, GL_UNSIGNED_BYTE, BLOCKS, 0, 2, 2}, [76] = {GL_RG8, GL_RG, GL_UNSIGNED_BYTE, BLOCKS, 0, 2, 2},
	[77] = {GL_RGBA8, GL_RGBA, GL_UNSIGNED_BYTE, BLOCKS, 0, 4, 4}, [78] = {GL_SRGB8_ALPHA8, GL_RGBA, GL_UNSIGNED_BYTE, BLOCKS, F_SRGB, 4, 4},
	[79] = {GL_RGBA8, GL_RGBA, GL_UNSIGNED_BYTE, BLOCKS, 0, 4, 4}, [80] = {GL_RGBA8, GL_RGBA, GL_UNSIGNED_BYTE, BLOCKS, 0, 4, 4},
	ASTC(0), ASTC(1), ASTC(2), ASTC(3), ASTC(4), ASTC(5), ASTC(6), ASTC(7), ASTC(8), ASTC(9), ASTC(10), ASTC(11), ASTC(12), ASTC(13),
};
enum { FORMATS = sizeof formats / sizeof formats[0] };

static const Format *format_of(int format) {
	static uint8_t said[256];
	if (format > 0 && format < FORMATS && format < nvn_format_count && formats[format].internal && nvn_formats[format].bytes) return &formats[format];
	if (!said[format & 255]) fprintf(stderr, "gputex: texture format %d has no OpenGL ES equivalent here\n", format);
	said[format & 255] = 1;
	return NULL;
}

static bool etc2_for_format(int format, GLenum *internal_out, uint8_t *block_bytes_out) {
	switch (format) {
	case 65: *internal_out = GL_COMPRESSED_RGB8_ETC2; *block_bytes_out = 8; return true;
	case 69: *internal_out = GL_COMPRESSED_SRGB8_ETC2; *block_bytes_out = 8; return true;
	case 66: *internal_out = GL_COMPRESSED_RGB8_PUNCHTHROUGH_ALPHA1_ETC2; *block_bytes_out = 8; return true;
	case 70: *internal_out = GL_COMPRESSED_SRGB8_PUNCHTHROUGH_ALPHA1_ETC2; *block_bytes_out = 8; return true;
	case 67:
	case 68:
	case 77: *internal_out = GL_COMPRESSED_RGBA8_ETC2_EAC; *block_bytes_out = 16; return true;
	case 71:
	case 72:
	case 78: *internal_out = GL_COMPRESSED_SRGB8_ALPHA8_ETC2_EAC; *block_bytes_out = 16; return true;
	case 73: *internal_out = GL_COMPRESSED_R11_EAC; *block_bytes_out = 8; return true;
	case 75: *internal_out = GL_COMPRESSED_RG11_EAC; *block_bytes_out = 16; return true;
	default: return false;
	}
}

static void drain_gl_errors(void) {
	if (!gl.GetError) return;
	for (int i = 0; i < 64 && gl.GetError() != GL_NO_ERROR; i++) {}
}

// --- configuration ---

static int etc2_mode = -1; // -1: check D2R_ETC2 env (default on), 0: off, 1: on
static const char *tex_cache_dir = NULL;
static bool tex_cache_env_checked = false;
static size_t vram_budget = 0;
static int tex_load_prof_mode = -1;
static GpuTexProfile tex_prof;

static bool gputex_load_profile_enabled(void) {
	if (tex_load_prof_mode < 0) {
		const char *e = getenv("D2R_LOAD_PROFILE");
		tex_load_prof_mode = (e && e[0] && atoi(e) != 0) ? 1 : 0;
	}
	return tex_load_prof_mode != 0;
}

static uint64_t gputex_now_us(void) {
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000000ull + (uint64_t)ts.tv_nsec / 1000ull;
}

void gputex_profile_snapshot(GpuTexProfile *out) {
	if (out) *out = tex_prof;
}

static bool etc2_active(void) {
	if (etc2_mode < 0) {
		const char *env = getenv("D2R_ETC2");
		etc2_mode = (env && env[0] == '0' && env[1] == '\0') ? 0 : 1;
	}
	return etc2_mode != 0;
}

static const char *cache_dir_active(void) {
	if (!tex_cache_env_checked) {
		tex_cache_env_checked = true;
		if (!tex_cache_dir) {
			const char *env = getenv("D2R_TEX_CACHE");
			if (env && env[0]) tex_cache_dir = env;
		}
	}
	return tex_cache_dir;
}

void gputex_set_etc2(bool enable) {
	etc2_mode = enable ? 1 : 0;
}

void gputex_set_cache_dir(const char *dir) {
	tex_cache_dir = (dir && dir[0]) ? dir : NULL;
	tex_cache_env_checked = true;
}

void gputex_set_vram_budget(size_t bytes) {
	vram_budget = bytes;
}

// --- the table ---

typedef struct Entry {
	GpuTexture g;
	// What the texture was when the GL storage was made; the game may have freed the Texture since.
	const MemoryPool *pool;
	size_t offset, storage_size;
	TextureShape shape;
	const Format *format;
	GLenum etc2_format;      // 0 if uncompressed / native ASTC; else GL_COMPRESSED_*_ETC2 / *_EAC
	uint8_t etc2_block_bytes; // 8 or 16 when etc2_format != 0
	bool cpu_reclaimed;      // true if MADV_DONTNEED was applied to backing pages
	bool evicted;            // true if GL storage was evicted by gputex_evict_lru()
	size_t gl_bytes;
	uint64_t last_frame;     // last frame passed to gputex_touch()
	int span_idx;            // index into spans[] (-1 if not in a per-pool list)
	size_t pool_pos;         // index into spans[span_idx].entries[]
	uint8_t *uploaded;       // a buffer texture: the bytes the GL buffer holds
	uint64_t buffer_epoch;   // a buffer texture: the memory epoch it was last compared in
} Entry;

static Entry **table;
static size_t table_room, table_count;
static int extent_limit;
static size_t total_bytes;

// Pools that have textures, with the part of each that textures occupy AND a compact list of entries
// belonging to that pool so gputex_memory_changed() avoids scanning the whole hash table.
typedef struct {
	const MemoryPool *pool;
	size_t low, high;
	Entry **entries;
	size_t count, cap;
} PoolSpan;
enum { POOL_SPANS = 64 };
static PoolSpan spans[POOL_SPANS];

static size_t slot_of(const Texture *texture) {
	size_t at = ((uintptr_t)texture >> 4) * 0x9e3779b97f4a7c15ull >> 24 & (table_room - 1);
	while (table[at] && table[at]->g.owner != texture) at = (at + 1) & (table_room - 1);
	return at;
}

static void grow(void) {
	size_t old_room = table_room;
	Entry **old = table;
	table_room = old_room ? old_room * 2 : 4096;
	table = calloc(table_room, sizeof *table);
	if (!table) rt_die("gputex: out of memory for %zu textures", table_room);
	for (size_t i = 0; i < old_room; i++)
		if (old[i]) table[slot_of(old[i]->g.owner)] = old[i];
	free(old);
}

void gputex_set_extent_limit(int texels) {
	extent_limit = texels;
}

size_t gputex_bytes(void) {
	return total_bytes;
}

void gputex_touch(GpuTexture *g, uint64_t frame) {
	if (!g) return;
	((Entry *)g)->last_frame = frame;
}

void gputex_list(FILE *out) {
	for (size_t i = 0; i < table_room; i++) {
		const Entry *e = table[i];
		if (!e) continue;
		fprintf(out, "texture format=%d target=%d %dx%dx%d levels=%d skipped=%d samples=%d bytes=%zu written=%d packaged=%d etc2=0x%04x evicted=%d\n",
				e->shape.format, e->shape.target, e->shape.width, e->shape.height, e->shape.depth, e->shape.levels, e->g.skipped_levels,
				e->shape.samples, e->evicted ? 0 : e->gl_bytes, e->g.gpu_written, e->shape.packaged_layout != 0, e->etc2_format, e->evicted);
	}
}

static void note_span(Entry *e) {
	e->span_idx = -1;
	if (!e->pool) return;
	int idx = 0;
	while (idx < POOL_SPANS - 1 && spans[idx].pool && spans[idx].pool != e->pool) idx++;
	PoolSpan *span = &spans[idx];
	// Beyond the table's room the last entry stands for every remaining pool: all of memory.
	if (span->pool && span->pool != e->pool) {
		span->pool = NULL;
		span->low = 0;
		span->high = SIZE_MAX;
		free(span->entries);
		span->entries = NULL;
		span->count = span->cap = 0;
		return;
	}
	if (!span->pool && span->high != SIZE_MAX) {
		span->pool = e->pool;
		span->low = e->offset;
		span->high = e->offset + e->storage_size;
	}
	if (span->high == SIZE_MAX && !span->pool) return;
	if (e->offset < span->low) span->low = e->offset;
	if (e->offset + e->storage_size > span->high) span->high = e->offset + e->storage_size;
	if (span->count == span->cap) {
		size_t ncap = span->cap ? span->cap * 2 : 64;
		Entry **ne = realloc(span->entries, ncap * sizeof *ne);
		if (!ne) rt_die("gputex: out of memory for pool list");
		span->entries = ne;
		span->cap = ncap;
	}
	e->span_idx = idx;
	e->pool_pos = span->count;
	span->entries[span->count++] = e;
}

static void unnote_span(Entry *e) {
	if (e->span_idx < 0 || e->span_idx >= POOL_SPANS) return;
	PoolSpan *span = &spans[e->span_idx];
	if (e->pool_pos < span->count && span->entries[e->pool_pos] == e) {
		Entry *last = span->entries[--span->count];
		if (e->pool_pos < span->count) {
			span->entries[e->pool_pos] = last;
			last->pool_pos = e->pool_pos;
		}
	}
	e->span_idx = -1;
}

static void destroy(Entry *e) {
	unnote_span(e);
	if (e->g.name) gl.DeleteTextures(1, &e->g.name);
	if (e->g.buffer) gl.DeleteBuffers(1, &e->g.buffer);
	if (!e->evicted) total_bytes -= e->gl_bytes;
	free(e->uploaded);
	free(e);
}

void gputex_forget(const Texture *texture) {
	if (!table_room) return;
	size_t at = slot_of(texture);
	if (!table[at]) return;
	destroy(table[at]);
	table[at] = NULL;
	table_count--;
	// Entries that were placed past this slot because it was taken move back to where a search finds them.
	for (size_t next = (at + 1) & (table_room - 1); table[next]; next = (next + 1) & (table_room - 1)) {
		Entry *moved = table[next];
		table[next] = NULL;
		table[slot_of(moved->g.owner)] = moved;
	}
}

static uint8_t *scratch;
static size_t scratch_room;
static GLuint read_fbo, depth_program, depth_target;
static int depth_target_w, depth_target_h;

void gputex_reset(void) {
	if (read_fbo) gl.DeleteFramebuffers(1, &read_fbo);
	if (depth_program) gl.DeleteProgram(depth_program);
	if (depth_target) gl.DeleteTextures(1, &depth_target);
	read_fbo = depth_program = depth_target = 0;
	depth_target_w = depth_target_h = 0;
	free(scratch);
	scratch = NULL;
	scratch_room = 0;
	for (size_t i = 0; i < table_room; i++)
		if (table[i]) destroy(table[i]);
	free(table);
	table = NULL;
	table_room = table_count = 0;
	for (int i = 0; i < POOL_SPANS; i++) free(spans[i].entries);
	memset(spans, 0, sizeof spans);
}

static GLenum target_of(const TextureShape *s) {
	switch (s->target) {
	case TARGET_1D:
	case TARGET_2D:
	case TARGET_RECTANGLE: return GL_TEXTURE_2D;
	case TARGET_1D_ARRAY:
	case TARGET_2D_ARRAY: return GL_TEXTURE_2D_ARRAY;
	case TARGET_3D: return GL_TEXTURE_3D;
	case TARGET_CUBEMAP: return GL_TEXTURE_CUBE_MAP;
	case TARGET_CUBEMAP_ARRAY: return GL_TEXTURE_CUBE_MAP_ARRAY;
	case TARGET_2D_MULTISAMPLE: return GL_TEXTURE_2D_MULTISAMPLE;
	case TARGET_BUFFER: return GL_TEXTURE_BUFFER;
	default: return 0;
	}
}

static bool allocate_gl_storage(Entry *e) {
	GpuTexture *g = &e->g;
	const TextureShape *s = &e->shape;
	GLenum target = g->target;
	drain_gl_errors();
	gl.GenTextures(1, &g->name);
	gl.BindTexture(target, g->name);
	if (target == GL_TEXTURE_BUFFER) {
		size_t bytes = (size_t)s->width * nvn_formats[s->format].bytes;
		g->height = g->depth = g->levels = 1;
		g->skipped_levels = 0;
		e->uploaded = calloc(1, bytes);
		if (!e->uploaded) rt_die("gputex: out of memory");
		gl.GenBuffers(1, &g->buffer);
		gl.BindBuffer(GL_TEXTURE_BUFFER, g->buffer);
		gl.BufferData(GL_TEXTURE_BUFFER, (GLsizeiptr)bytes, e->uploaded, GL_DYNAMIC_DRAW);
		gl.TexBuffer(GL_TEXTURE_BUFFER, g->internal_format, g->buffer);
	} else if (target == GL_TEXTURE_2D_MULTISAMPLE) {
		gl.TexStorage2DMultisample(target, g->samples > 1 ? g->samples : 1, g->internal_format, g->width, g->height, GL_TRUE);
	} else if (target == GL_TEXTURE_2D || target == GL_TEXTURE_CUBE_MAP) {
		gl.TexStorage2D(target, g->levels, g->internal_format, g->width, g->height);
	} else {
		gl.TexStorage3D(target, g->levels, g->internal_format, g->width, g->height, g->depth);
	}
	if (s->packaged_layout && s->target == TARGET_3D) gl.TexParameteri(target, GL_TEXTURE_MAX_LEVEL, 0);
	GLenum error = gl.GetError ? gl.GetError() : GL_NO_ERROR;
	if (error != GL_NO_ERROR) {
		fprintf(stderr, "gputex: GL error 0x%04x making a %dx%dx%d texture of format %d (internal 0x%04x), target 0x%04x, %d levels\n",
				error, g->width, g->height, g->depth, s->format, g->internal_format, target, g->levels);
		gl.DeleteTextures(1, &g->name);
		g->name = 0;
		if (g->buffer) {
			gl.DeleteBuffers(1, &g->buffer);
			g->buffer = 0;
		}
		free(e->uploaded);
		e->uploaded = NULL;
		return false;
	}
	return true;
}

static bool ensure_resident(Entry *e) {
	if (!e->evicted) return true;
	if (!allocate_gl_storage(e)) return false;
	e->evicted = false;
	e->g.dirty = true;
	total_bytes += e->gl_bytes;
	return true;
}

GpuTexture *gputex_find(const Texture *texture) {
	if (!texture || !table_room) return NULL;
	Entry *e = table[slot_of(texture)];
	bool same = e && e->pool == texture->pool && e->offset == (size_t)texture->offset && !memcmp(&e->shape, &texture->shape, sizeof e->shape);
	return same ? &e->g : NULL;
}

GpuTexture *gputex_get(const Texture *texture) {
	if (!texture) return NULL;
	if ((table_count + 1) * 2 > table_room) grow();
	size_t at = slot_of(texture);
	Entry *e = table[at];
	if (e && e->pool == texture->pool && e->offset == (size_t)texture->offset && !memcmp(&e->shape, &texture->shape, sizeof e->shape)) {
		if (e->evicted && !ensure_resident(e)) return NULL;
		return &e->g;
	}
	if (e) {
		gputex_forget(texture);
		at = slot_of(texture);
	}
	const TextureShape *s = &texture->shape;
	const Format *f = format_of(s->format);
	GLenum target = target_of(s);
	if (!f) return NULL;
	if (!target || s->width < 1 || s->height < 1 || s->depth < 1 || s->levels < 1) {
		static bool said;
		if (!said) fprintf(stderr, "gputex: texture target %d (%dx%dx%d, %d levels) is not supported\n", s->target, s->width, s->height, s->depth, s->levels);
		said = true;
		return NULL;
	}
	e = calloc(1, sizeof *e);
	if (!e) rt_die("gputex: out of memory");
	e->pool = texture->pool;
	e->offset = (size_t)texture->offset;
	e->storage_size = texture->storage_size;
	e->shape = *s;
	e->format = f;
	e->span_idx = -1;
	GpuTexture *g = &e->g;
	int skip = 0;
	// Only packaged assets can lose their top mips. Dynamic targets and copy destinations
	// must keep the dimensions and level indices used by their commands.
	bool reducible = extent_limit > 0 && s->packaged_layout && s->target != TARGET_3D && target != GL_TEXTURE_2D_MULTISAMPLE && !(f->flags & (F_DEPTH | F_STENCIL));
	int avail_levels = s->levels;
	if (reducible && e->storage_size > 0) {
		// Never skip past levels that actually exist in storage_size.
		size_t offset_at = 0;
		avail_levels = 0;
		for (int l = 0; l < s->levels; l++) {
			size_t bytes = nvn_packaged_level(s, l, NULL, NULL);
			if (!bytes) break;
			if (l > 0 && offset_at + bytes > e->storage_size) break;
			offset_at += bytes;
			avail_levels = l + 1;
		}
		if (avail_levels < 1) avail_levels = 1;
	}
	while (reducible && skip + 1 < avail_levels && (nvn_level_extent(s->width, skip) > extent_limit || nvn_level_extent(s->height, skip) > extent_limit)) skip++;
	int gw = nvn_level_extent(s->width, skip);
	int gh = nvn_level_extent(s->height, skip);
	int gd = target == GL_TEXTURE_3D ? nvn_level_extent(s->depth, skip) : s->depth;
	if (target == GL_TEXTURE_2D || target == GL_TEXTURE_CUBE_MAP) gd = target == GL_TEXTURE_CUBE_MAP ? 6 : 1;
	int glevels = s->levels - skip;
	// Clamp levels to GL's legal maximum floor(log2(max_dim)) + 1 to prevent GL_INVALID_VALUE.
	int max_dim = gw > gh ? gw : gh;
	if (target == GL_TEXTURE_3D && gd > max_dim) max_dim = gd;
	int max_levels = 1;
	for (int d = max_dim; d > 1; d >>= 1) max_levels++;
	if (glevels > max_levels) glevels = max_levels;

	GLenum internal_fmt = f->internal;
	GLenum etc_fmt = 0;
	uint8_t etc_bpb = 0;
	if (etc2_active() && s->packaged_layout && f->convert == BLOCKS && gw >= 4 && gh >= 4 &&
		(target == GL_TEXTURE_2D || target == GL_TEXTURE_2D_ARRAY || target == GL_TEXTURE_CUBE_MAP || target == GL_TEXTURE_CUBE_MAP_ARRAY) &&
		etc2_for_format(s->format, &etc_fmt, &etc_bpb)) {
		e->etc2_format = etc_fmt;
		e->etc2_block_bytes = etc_bpb;
		internal_fmt = etc_fmt;
	}

	*g = (GpuTexture){.owner = texture, .target = target, .internal_format = internal_fmt, .format = s->format, .skipped_levels = skip,
					  .width = gw, .height = gh, .depth = gd, .levels = glevels,
					  .samples = s->samples > 4 ? 4 : s->samples, .integer = f->flags & F_INT, .is_signed = (f->flags & F_SIGNED) != 0,
					  .srgb = (f->flags & F_SRGB) != 0, .dirty = true};
	g->attachment = (f->flags & (F_DEPTH | F_STENCIL)) == (F_DEPTH | F_STENCIL) ? GL_DEPTH_STENCIL_ATTACHMENT
					: f->flags & F_DEPTH ? GL_DEPTH_ATTACHMENT : f->flags & F_STENCIL ? GL_STENCIL_ATTACHMENT : GL_COLOR_ATTACHMENT0;

	if (!allocate_gl_storage(e)) {
		// If ETC2 storage failed on an unusual driver/target, retry with uncompressed RGBA8/R8/RG8 fallback.
		if (e->etc2_format) {
			e->etc2_format = 0;
			e->etc2_block_bytes = 0;
			g->internal_format = f->internal;
			if (!allocate_gl_storage(e)) {
				free(e);
				return NULL;
			}
		} else {
			free(e);
			return NULL;
		}
	}

	// A size for reports: what the texels take, whatever the driver adds.
	size_t texel = f->texel_bytes ? f->texel_bytes : nvn_formats[s->format].bytes;
	for (int level = 0; level < g->levels; level++) {
		size_t w = (size_t)nvn_level_extent(g->width, level), h = (size_t)nvn_level_extent(g->height, level);
		size_t d = target == GL_TEXTURE_3D ? (size_t)nvn_level_extent(g->depth, level) : (size_t)g->depth;
		if (e->etc2_format) e->gl_bytes += ((w + 3) / 4) * ((h + 3) / 4) * e->etc2_block_bytes * d;
		else if (f->flags & F_COMPRESSED) e->gl_bytes += ((w + 3) / 4) * ((h + 3) / 4) * 16 * d;
		else e->gl_bytes += w * h * d * texel;
	}
	total_bytes += e->gl_bytes;
	table[at] = e;
	table_count++;
	note_span(e);
	return g;
}

typedef struct {
	Entry *e;
	uint64_t frame;
} EvictCand;

static int cmp_evict_cand(const void *a, const void *b) {
	uint64_t fa = ((const EvictCand *)a)->frame, fb = ((const EvictCand *)b)->frame;
	return fa < fb ? -1 : (fa > fb ? 1 : 0);
}

static size_t evict_high_water;
static uint64_t evict_next_frame;

size_t gputex_evict_lru(uint64_t current_frame, uint64_t min_age) {
	if (!vram_budget || total_bytes <= vram_budget || !table_count) return 0;
	if (evict_high_water && total_bytes <= evict_high_water && current_frame < evict_next_frame) return 0;
	EvictCand *cands = malloc(table_count * sizeof *cands);
	if (!cands) return 0;
	size_t n = 0;
	for (size_t i = 0; i < table_room; i++) {
		Entry *e = table[i];
		if (!e || e->evicted || e->g.gpu_written || e->cpu_reclaimed || !e->shape.packaged_layout || !e->g.name) continue;
		if (current_frame < e->last_frame || current_frame - e->last_frame < min_age) continue;
		cands[n++] = (EvictCand){e, e->last_frame};
	}
	if (!n) {
		free(cands);
		evict_high_water = total_bytes;
		evict_next_frame = current_frame + 60;
		return 0;
	}
	qsort(cands, n, sizeof *cands, cmp_evict_cand);
	size_t reclaimed = 0;
	for (size_t i = 0; i < n && total_bytes > vram_budget; i++) {
		Entry *e = cands[i].e;
		gl.DeleteTextures(1, &e->g.name);
		e->g.name = 0;
		e->evicted = true;
		e->g.dirty = true;
		total_bytes -= e->gl_bytes;
		reclaimed += e->gl_bytes;
	}
	free(cands);
	if (!reclaimed) {
		evict_high_water = total_bytes;
		evict_next_frame = current_frame + 60;
	} else {
		evict_high_water = 0;
	}
	return reclaimed;
}

// --- texels from memory ---

static uint8_t *scratch_for(size_t bytes) {
	if (bytes > scratch_room) {
		free(scratch);
		scratch_room = bytes + bytes / 2;
		scratch = malloc(scratch_room);
		if (!scratch) rt_die("gputex: out of memory for %zu bytes of texels", scratch_room);
	}
	return scratch;
}

// A 16-bit normalised value as the half float nearest to it.
static inline uint16_t half_of(float value) {
	_Float16 half = (_Float16)value;
	uint16_t bits;
	memcpy(&bits, &half, sizeof bits);
	return bits;
}

static void norm16_row(uint16_t *out, const uint8_t *in, size_t values, bool is_signed) {
	size_t i = 0;
#ifdef __aarch64__
	if (is_signed) {
		float32x4_t scale = vdupq_n_f32(1.0f / 32767.0f);
		float32x4_t lo = vdupq_n_f32(-1.0f);
		for (; i + 4 <= values; i += 4) {
			int16x4_t raw = vld1_s16((const int16_t *)(const void *)(in + 2 * i));
			float32x4_t f = vmulq_f32(vcvtq_f32_s32(vmovl_s16(raw)), scale);
			f = vmaxq_f32(f, lo);
			float16x4_t h = vcvt_f16_f32(f);
			vst1_u16(out + i, vreinterpret_u16_f16(h));
		}
	} else {
		float32x4_t scale = vdupq_n_f32(1.0f / 65535.0f);
		for (; i + 4 <= values; i += 4) {
			uint16x4_t raw = vld1_u16((const uint16_t *)(const void *)(in + 2 * i));
			float32x4_t f = vmulq_f32(vcvtq_f32_u32(vmovl_u16(raw)), scale);
			float16x4_t h = vcvt_f16_f32(f);
			vst1_u16(out + i, vreinterpret_u16_f16(h));
		}
	}
#endif
	for (; i < values; i++) {
		uint16_t raw;
		memcpy(&raw, in + 2 * i, 2);
		float value = is_signed ? (float)(int16_t)raw / 32767.0f : (float)raw / 65535.0f;
		out[i] = half_of(value < -1 ? -1 : value);
	}
}

// Fast power-of-2 shift/mask block-linear addressing. `block_height` is always a power of 2 (1..32).
static inline size_t swizzle_y(size_t y, size_t pitch, unsigned bh_shift, unsigned bh_mask) {
	unsigned y_shift = 3u + bh_shift;
	return ((y >> y_shift) * (pitch << y_shift)) + (((y >> 3) & bh_mask) << 9) + ((y & 6) << 5) + ((y & 1) << 4);
}

static inline size_t swizzle_x(size_t x, unsigned x_gob_shift) {
	return ((x >> 6) << x_gob_shift) + ((x & 32) << 3) + ((x & 16) << 1) + (x & 15);
}

// Where the byte at (x bytes across, row y) of a block-linear level is; `block_height` in GOBs, `pitch` the
// bytes of a row of GOBs side by side (a multiple of 64).
static inline size_t swizzled(size_t x, size_t y, size_t pitch, unsigned block_height) {
	unsigned bh_shift = (unsigned)__builtin_ctz(block_height);
	return swizzle_y(y, pitch, bh_shift, block_height - 1u) + swizzle_x(x, 9u + bh_shift);
}

// Where one box of a level's texels comes from.
typedef struct {
	const uint8_t *data;
	size_t bytes;		   // that may be read from `data`
	size_t pitch;		   // bytes from one row of blocks to the next
	unsigned block_height; // of block-linear storage; 0: rows follow one another
} Source;

// --- lightweight pthread worker pool for large strip decodes/transcodes ---

typedef struct {
	const uint8_t *src_data;
	size_t src_bytes, src_pitch;
	unsigned block_height;
	size_t first_block_row, cols, rows;
	int w, h;
	unsigned nvn_format;
	uint8_t nf_bytes, channels;
	bool use_etc2;
	uint8_t etc2_block_bytes;
	uint8_t *out;
	_Atomic bool failed;
} StripJob;

static void strip_worker_range(StripJob *j, size_t by_begin, size_t by_end) {
	const unsigned bh = j->block_height;
	const unsigned bh_shift = bh ? (unsigned)__builtin_ctz(bh) : 0;
	const unsigned bh_mask = bh ? bh - 1u : 0;
	const unsigned x_gob_shift = 9u + bh_shift;
	const size_t nf_bytes = j->nf_bytes;

	if (j->use_etc2) {
		const size_t out_bpb = j->etc2_block_bytes;
		for (size_t by = by_begin; by < by_end; by++) {
			size_t row = j->first_block_row + by;
			size_t y_base = bh ? swizzle_y(row, j->src_pitch, bh_shift, bh_mask) : row * j->src_pitch;
			uint8_t *dst_row = j->out + by * j->cols * out_bpb;
			for (size_t bx = 0; bx < j->cols; bx++) {
				size_t x_off = bx * nf_bytes;
				size_t at = bh ? y_base + swizzle_x(x_off, x_gob_shift) : y_base + x_off;
				if (at + nf_bytes > j->src_bytes || !blocks_transcode_etc2_block(j->src_data + at, dst_row + bx * out_bpb, j->nvn_format)) {
					atomic_store_explicit(&j->failed, true, memory_order_relaxed);
					return;
				}
			}
		}
		return;
	}

	const size_t ch = j->channels;
	const size_t dst_pitch = (size_t)j->w * ch;
	const size_t full_x = (size_t)j->w / 4;
	const size_t full_y = (size_t)j->h / 4;
	_Alignas(16) uint8_t edge_buf[64];

	for (size_t by = by_begin; by < by_end; by++) {
		size_t row = j->first_block_row + by;
		size_t y_base = bh ? swizzle_y(row, j->src_pitch, bh_shift, bh_mask) : row * j->src_pitch;
		bool full_row = by < full_y;
		size_t ty_lim = full_row ? 4 : (size_t)j->h - by * 4;
		uint8_t *dst_row = j->out + by * 4 * dst_pitch;

		for (size_t bx = 0; bx < j->cols; bx++) {
			size_t x_off = bx * nf_bytes;
			size_t at = bh ? y_base + swizzle_x(x_off, x_gob_shift) : y_base + x_off;
			if (at + nf_bytes > j->src_bytes) {
				atomic_store_explicit(&j->failed, true, memory_order_relaxed);
				return;
			}
			const uint8_t *blk = j->src_data + at;
			if (full_row && bx < full_x) {
				uint8_t *dst = dst_row + bx * 4 * ch;
				if (ch == 4) blocks_decode_block_rgba(blk, dst, dst_pitch, j->nvn_format);
				else if (ch == 1) blocks_decode_block_r8(blk, dst, dst_pitch, j->nvn_format);
				else blocks_decode_block_rg8(blk, dst, dst_pitch, j->nvn_format);
			} else {
				size_t tx_lim = bx < full_x ? 4 : (size_t)j->w - bx * 4;
				if (ch == 4) {
					blocks_decode_block_rgba(blk, edge_buf, 16, j->nvn_format);
					for (size_t ty = 0; ty < ty_lim; ty++)
						memcpy(dst_row + ty * dst_pitch + bx * 16, edge_buf + ty * 16, tx_lim * 4);
				} else if (ch == 1) {
					blocks_decode_block_r8(blk, edge_buf, 4, j->nvn_format);
					for (size_t ty = 0; ty < ty_lim; ty++)
						memcpy(dst_row + ty * dst_pitch + bx * 4, edge_buf + ty * 4, tx_lim);
				} else {
					blocks_decode_block_rg8(blk, edge_buf, 8, j->nvn_format);
					for (size_t ty = 0; ty < ty_lim; ty++)
						memcpy(dst_row + ty * dst_pitch + bx * 8, edge_buf + ty * 8, tx_lim * 2);
				}
			}
		}
	}
}

enum { TEX_POOL_MAX_WORKERS = 7 };

typedef struct {
	pthread_mutex_t lock;
	pthread_cond_t start_cv, done_cv;
	pthread_t threads[TEX_POOL_MAX_WORKERS];
	int num_workers; // background threads (total threads = num_workers + 1)
	bool initialized;
	uint64_t gen;
	int pending;
	StripJob *job;
} TexPool;

static TexPool tex_pool = {
	.lock = PTHREAD_MUTEX_INITIALIZER,
	.start_cv = PTHREAD_COND_INITIALIZER,
	.done_cv = PTHREAD_COND_INITIALIZER,
};

typedef struct {
	int id; // 1 .. num_workers
} WorkerArg;

static WorkerArg worker_args[TEX_POOL_MAX_WORKERS];

static void *tex_worker_main(void *arg) {
	int id = ((WorkerArg *)arg)->id;
	uint64_t seen = 0;
	pthread_mutex_lock(&tex_pool.lock);
	for (;;) {
		while (tex_pool.gen == seen) pthread_cond_wait(&tex_pool.start_cv, &tex_pool.lock);
		seen = tex_pool.gen;
		StripJob *j = tex_pool.job;
		int total_threads = tex_pool.num_workers + 1;
		pthread_mutex_unlock(&tex_pool.lock);

		size_t begin = (j->rows * (size_t)id) / (size_t)total_threads;
		size_t end = (j->rows * (size_t)(id + 1)) / (size_t)total_threads;
		if (begin < end) strip_worker_range(j, begin, end);

		pthread_mutex_lock(&tex_pool.lock);
		if (--tex_pool.pending == 0) pthread_cond_signal(&tex_pool.done_cv);
	}
	return NULL;
}

static void tex_pool_init(void) {
	if (tex_pool.initialized) return;
	tex_pool.initialized = true;
	int desired = 4; // 4 threads total (calling + 3 workers) for 4-core Cortex-A53
	const char *env = getenv("D2R_TEX_THREADS");
	if (env && env[0]) {
		int v = atoi(env);
		if (v >= 1 && v <= TEX_POOL_MAX_WORKERS + 1) desired = v;
	}
	int workers = desired - 1;
	for (int i = 0; i < workers; i++) {
		worker_args[i].id = i + 1;
		if (pthread_create(&tex_pool.threads[i], NULL, tex_worker_main, &worker_args[i]) == 0) {
			pthread_detach(tex_pool.threads[i]);
			tex_pool.num_workers++;
		} else {
			break;
		}
	}
}

static bool run_strip_job(StripJob *j) {
	atomic_init(&j->failed, false);
	size_t work_bytes = j->use_etc2 ? j->cols * j->rows * j->etc2_block_bytes * 4 : (size_t)j->w * (size_t)j->h * j->channels;
	if (work_bytes >= 65536 && j->rows >= 8) {
		tex_pool_init();
		if (tex_pool.num_workers > 0) {
			int total_threads = tex_pool.num_workers + 1;
			pthread_mutex_lock(&tex_pool.lock);
			tex_pool.job = j;
			tex_pool.pending = tex_pool.num_workers;
			tex_pool.gen++;
			pthread_cond_broadcast(&tex_pool.start_cv);
			pthread_mutex_unlock(&tex_pool.lock);

			size_t end0 = j->rows / (size_t)total_threads;
			if (end0 > 0) strip_worker_range(j, 0, end0);

			pthread_mutex_lock(&tex_pool.lock);
			while (tex_pool.pending > 0) pthread_cond_wait(&tex_pool.done_cv, &tex_pool.lock);
			pthread_mutex_unlock(&tex_pool.lock);
			return !atomic_load_explicit(&j->failed, memory_order_relaxed);
		}
	}
	strip_worker_range(j, 0, j->rows);
	return !atomic_load_explicit(&j->failed, memory_order_relaxed);
}

// Gives GL the texels of a box whose rows of blocks are in `src`. `layer` is the z offset for array, cube and
// 3D targets.
static bool put_strip(const Entry *e, int level, int x, int y, int layer, int w, int h, const Source *src, size_t first_block_row) {
	const Format *f = e->format;
	const NvnFormat *nf = &nvn_formats[e->shape.format];
	const GpuTexture *g = &e->g;
	size_t cols = ((size_t)w + nf->width - 1) / nf->width, rows = ((size_t)h + nf->height - 1) / nf->height;
	size_t row_bytes = cols * nf->bytes;
	if (!src->block_height && (rows - 1) * src->pitch + row_bytes > src->bytes) return false;
	const uint8_t *pixels = src->data;
	GLint row_length = 0;
	GLsizei image_size = 0;
	bool compressed = (f->flags & F_COMPRESSED) != 0 || e->etc2_format != 0;
	GLenum upload_internal = e->etc2_format ? e->etc2_format : f->internal;

	bool prof = gputex_load_profile_enabled();
	if (f->convert == BLOCKS) {
		size_t out_bytes = e->etc2_format ? cols * rows * e->etc2_block_bytes : (size_t)w * (size_t)h * f->channels;
		uint8_t *out = scratch_for(out_bytes);
		StripJob job = {
			.src_data = src->data,
			.src_bytes = src->bytes,
			.src_pitch = src->pitch,
			.block_height = src->block_height,
			.first_block_row = first_block_row,
			.cols = cols,
			.rows = rows,
			.w = w,
			.h = h,
			.nvn_format = (unsigned)e->shape.format,
			.nf_bytes = nf->bytes,
			.channels = f->channels,
			.use_etc2 = e->etc2_format != 0,
			.etc2_block_bytes = e->etc2_block_bytes,
			.out = out,
		};
		uint64_t t_enc = prof ? gputex_now_us() : 0;
		if (!run_strip_job(&job)) return false;
		if (prof) {
			tex_prof.etc2_cnt++;
			tex_prof.etc2_us += gputex_now_us() - t_enc;
		}
		pixels = out;
		if (e->etc2_format) image_size = (GLsizei)out_bytes;
	} else if (src->block_height) {
		uint8_t *out = scratch_for(rows * row_bytes);
		unsigned bh_shift = (unsigned)__builtin_ctz(src->block_height);
		unsigned bh_mask = src->block_height - 1u;
		unsigned x_gob_shift = 9u + bh_shift;
		for (size_t by = 0; by < rows; by++) {
			size_t y_base = swizzle_y(by, src->pitch, bh_shift, bh_mask);
			for (size_t bx = 0; bx < row_bytes; bx += 16) {
				size_t n = row_bytes - bx < 16 ? row_bytes - bx : 16;
				size_t at = y_base + swizzle_x(bx, x_gob_shift);
				if (at + n > src->bytes) return false;
				uint8_t *dst = out + by * row_bytes + bx;
				if (f->convert == NORM16 || f->convert == SNORM16)
					norm16_row((uint16_t *)(void *)dst, src->data + at, n / 2, f->convert == SNORM16);
				else memcpy(dst, src->data + at, n);
			}
		}
		pixels = out;
		image_size = (GLsizei)(rows * row_bytes);
	} else if (f->convert == NORM16 || f->convert == SNORM16) {
		uint16_t *out = (uint16_t *)(void *)scratch_for(rows * row_bytes);
		for (size_t r = 0; r < rows; r++) norm16_row(out + r * (size_t)w * f->channels, src->data + r * src->pitch, (size_t)w * f->channels, f->convert == SNORM16);
		pixels = (const uint8_t *)out;
	} else if (f->flags & F_COMPRESSED) {
		if (src->pitch != row_bytes) {
			uint8_t *out = scratch_for(rows * row_bytes);
			for (size_t r = 0; r < rows; r++) memcpy(out + r * row_bytes, src->data + r * src->pitch, row_bytes);
			pixels = out;
		}
		image_size = (GLsizei)(rows * row_bytes);
	} else if (src->pitch != row_bytes) {
		if (src->pitch % nf->bytes) {
			uint8_t *out = scratch_for(rows * row_bytes);
			for (size_t r = 0; r < rows; r++) memcpy(out + r * row_bytes, src->data + r * src->pitch, row_bytes);
			pixels = out;
		} else row_length = (GLint)(src->pitch / nf->bytes);
	}
	uint64_t t_gl = prof ? gputex_now_us() : 0;
	gl.PixelStorei(GL_UNPACK_ALIGNMENT, 1);
	gl.PixelStorei(GL_UNPACK_ROW_LENGTH, row_length);
	if (g->target == GL_TEXTURE_2D || g->target == GL_TEXTURE_CUBE_MAP) {
		GLenum face = g->target == GL_TEXTURE_2D ? GL_TEXTURE_2D : GL_TEXTURE_CUBE_MAP_POSITIVE_X + (GLenum)layer;
		if (compressed) gl.CompressedTexSubImage2D(face, level, x, y, w, h, upload_internal, image_size, pixels);
		else gl.TexSubImage2D(face, level, x, y, w, h, f->format, f->type, pixels);
	} else if (compressed) gl.CompressedTexSubImage3D(g->target, level, x, y, layer, w, h, 1, upload_internal, image_size, pixels);
	else gl.TexSubImage3D(g->target, level, x, y, layer, w, h, 1, f->format, f->type, pixels);
	gl.PixelStorei(GL_UNPACK_ALIGNMENT, 4);
	gl.PixelStorei(GL_UNPACK_ROW_LENGTH, 0);
	if (prof) tex_prof.gl_upload_us += gputex_now_us() - t_gl;
	return true;
}

static bool put_box(const Entry *e, int level, int x, int y, int layer, int w, int h, const Source *src) {
	if (w <= 0 || h <= 0) return false;
	if (e->format->convert != BLOCKS) return put_strip(e, level, x, y, layer, w, h, src, 0);
	// Keep the swizzle origin fixed. Only the final strip may end inside a BC block.
	const NvnFormat *nf = &nvn_formats[e->shape.format];
	size_t last = (size_t)(h - 1) / 4, end = ((size_t)w + 3) / 4 * nf->bytes;
	if (src->block_height) end = swizzled(end - nf->bytes, last, src->pitch, src->block_height) + nf->bytes;
	if (end > src->bytes || (!src->block_height && last && src->pitch > (src->bytes - end) / last)) return false;
	if (e->etc2_format) {
		// ETC2 is 4x-8x smaller than RGBA8: upload whole level in one compressed call (and never split 1x1/2x2).
		return put_strip(e, level, x, y, layer, w, h, src, 0);
	}
	int step = (int)((512 * 1024) / ((size_t)w * e->format->channels)) & ~3;
	if (!step) step = 4;
	for (int top = 0; top < h;) {
		int count = h - top < step ? h - top : step;
		if (!put_strip(e, level, x, y + top, layer, w, count, src, (size_t)top / 4)) return false;
		top += count;
	}
	return true;
}

// --- optional content-addressed ETC2 disk cache ---

typedef struct {
	uint32_t magic;
	uint32_t format;
	uint32_t width, height, depth, levels;
	uint32_t etc2_format;
	uint32_t payload_bytes;
} CacheHeader;

enum { ETC2_CACHE_MAGIC = 0x32435445u }; // "ETC2"

static uint64_t tex_fnv1a(uint64_t h, const uint8_t *bytes, size_t size) {
	size_t i = 0;
	for (; i + 8 <= size; i += 8) {
		uint64_t w;
		memcpy(&w, bytes + i, 8);
		h ^= w;
		h *= 0x9e3779b97f4a7c15ull;
		h ^= h >> 33;
	}
	for (; i < size; i++) {
		h ^= bytes[i];
		h *= 0x100000001b3ull;
	}
	return h;
}

static uint64_t etc2_cache_key(const Entry *e, const uint8_t *storage, size_t hash_bytes) {
	uint64_t h = NVN_FNV_SEED;
	uint32_t meta[7] = {(uint32_t)e->shape.format, (uint32_t)e->g.width, (uint32_t)e->g.height, (uint32_t)e->g.depth,
						(uint32_t)e->g.levels, (uint32_t)e->g.skipped_levels, (uint32_t)e->etc2_format};
	h = tex_fnv1a(h, (const uint8_t *)meta, sizeof meta);
	h = tex_fnv1a(h, storage, hash_bytes);
	return h;
}

static bool try_upload_from_cache(const Entry *e, const char *dir, uint64_t key, int max_levels) {
	char path[512];
	int n = snprintf(path, sizeof path, "%s/%016llx.etc2", dir, (unsigned long long)key);
	if (n < 0 || (size_t)n >= sizeof path) return false;
	FILE *fp = fopen(path, "rb");
	if (!fp) return false;
	CacheHeader hdr;
	if (fread(&hdr, sizeof hdr, 1, fp) != 1 || hdr.magic != ETC2_CACHE_MAGIC || hdr.format != (uint32_t)e->shape.format ||
		hdr.width != (uint32_t)e->g.width || hdr.height != (uint32_t)e->g.height || hdr.depth != (uint32_t)e->g.depth ||
		hdr.levels != (uint32_t)max_levels || hdr.etc2_format != (uint32_t)e->etc2_format || hdr.payload_bytes == 0) {
		fclose(fp);
		return false;
	}
	uint8_t *buf = malloc(hdr.payload_bytes);
	if (!buf) {
		fclose(fp);
		return false;
	}
	if (fread(buf, 1, hdr.payload_bytes, fp) != hdr.payload_bytes) {
		free(buf);
		fclose(fp);
		return false;
	}
	fclose(fp);

	const GpuTexture *g = &e->g;
	size_t pos = 0;
	gl.PixelStorei(GL_UNPACK_ALIGNMENT, 1);
	gl.PixelStorei(GL_UNPACK_ROW_LENGTH, 0);
	for (int layer = 0; layer < g->depth; layer++) {
		for (int lvl = 0; lvl < max_levels; lvl++) {
			int w = nvn_level_extent(g->width, lvl), h = nvn_level_extent(g->height, lvl);
			size_t sz = ((size_t)(w + 3) / 4) * ((size_t)(h + 3) / 4) * e->etc2_block_bytes;
			if (pos + sz > hdr.payload_bytes) {
				free(buf);
				return false;
			}
			if (g->target == GL_TEXTURE_2D || g->target == GL_TEXTURE_CUBE_MAP) {
				GLenum face = g->target == GL_TEXTURE_2D ? GL_TEXTURE_2D : GL_TEXTURE_CUBE_MAP_POSITIVE_X + (GLenum)layer;
				gl.CompressedTexSubImage2D(face, lvl, 0, 0, w, h, e->etc2_format, (GLsizei)sz, buf + pos);
			} else {
				gl.CompressedTexSubImage3D(g->target, lvl, 0, 0, layer, w, h, 1, e->etc2_format, (GLsizei)sz, buf + pos);
			}
			pos += sz;
		}
	}
	gl.PixelStorei(GL_UNPACK_ALIGNMENT, 4);
	free(buf);
	return true;
}

static void write_cache_file(const Entry *e, const char *dir, uint64_t key, int max_levels, const uint8_t *payload, size_t payload_bytes) {
	mkdir(dir, 0755);
	char tmp[544], dst[512];
	int n1 = snprintf(dst, sizeof dst, "%s/%016llx.etc2", dir, (unsigned long long)key);
	int n2 = snprintf(tmp, sizeof tmp, "%s/%016llx.tmp.%d", dir, (unsigned long long)key, (int)getpid());
	if (n1 < 0 || (size_t)n1 >= sizeof dst || n2 < 0 || (size_t)n2 >= sizeof tmp) return;
	FILE *fp = fopen(tmp, "wb");
	if (!fp) return;
	CacheHeader hdr = {ETC2_CACHE_MAGIC, (uint32_t)e->shape.format, (uint32_t)e->g.width, (uint32_t)e->g.height,
					   (uint32_t)e->g.depth, (uint32_t)max_levels, (uint32_t)e->etc2_format, (uint32_t)payload_bytes};
	bool ok = fwrite(&hdr, sizeof hdr, 1, fp) == 1 && fwrite(payload, 1, payload_bytes, fp) == payload_bytes;
	if (fclose(fp) != 0) ok = false;
	if (ok) rename(tmp, dst);
	else unlink(tmp);
}

static bool uploadable(const Entry *e) {
	return !(e->format->flags & (F_DEPTH | F_STENCIL)) && e->g.target != GL_TEXTURE_2D_MULTISAMPLE && e->g.target != GL_TEXTURE_BUFFER;
}

static void complain(const Entry *e, const char *what) {
	fprintf(stderr, "gputex: %s: texture of format %d, %dx%dx%d, %d levels, 0x%zx bytes at 0x%zx of a pool of 0x%zx\n", what, e->shape.format,
			e->shape.width, e->shape.height, e->shape.depth, e->shape.levels, e->storage_size, e->offset, e->pool ? e->pool->size : 0);
}

static uint64_t memory_epoch = 1;

void gputex_memory_epoch(uint64_t epoch) {
	memory_epoch = epoch;
}

static void sync_buffer(Entry *e) {
	// Memory stays as it is within an epoch: one comparison serves every draw of it.
	if (e->buffer_epoch == memory_epoch) return;
	e->buffer_epoch = memory_epoch;
	size_t bytes = (size_t)e->shape.width * nvn_formats[e->shape.format].bytes;
	if (!e->pool || !e->pool->memory || e->offset > e->pool->size || bytes > e->pool->size - e->offset) return;
	const uint8_t *storage = e->pool->memory + e->offset;
	if (!memcmp(e->uploaded, storage, bytes)) return;
	memcpy(e->uploaded, storage, bytes);
	gl.BindBuffer(GL_TEXTURE_BUFFER, e->g.buffer);
	gl.BufferSubData(GL_TEXTURE_BUFFER, 0, (GLsizeiptr)bytes, e->uploaded);
}

static void reclaim_cpu_pages(Entry *e) {
	if (vram_budget != 0 || e->cpu_reclaimed || e->g.copied_levels || !e->pool || !e->pool->memory) return;
	if (!(e->pool->flags & POOL_CPU_NO_ACCESS)) return;
	if (e->storage_size < 8192) return;
	uintptr_t start = (uintptr_t)(e->pool->memory + e->offset);
	uintptr_t end = start + e->storage_size;
	uintptr_t p_start = (start + 4095u) & ~(uintptr_t)4095u;
	uintptr_t p_end = end & ~(uintptr_t)4095u;
	if (p_end > p_start) {
		if (madvise((void *)p_start, p_end - p_start, MADV_DONTNEED) == 0) {
			e->cpu_reclaimed = true;
			if (gputex_load_profile_enabled()) {
				tex_prof.reclaim_cnt++;
				tex_prof.reclaim_bytes += (uint64_t)(p_end - p_start);
			}
		}
	}
}

static bool gputex_hitch_enabled(void) {
	static int on = -1;
	if (on < 0) {
		const char *e = getenv("D2R_HITCH_MS");
		on = (e && e[0] && atoi(e) > 0) ? 1 : 0;
	}
	return on != 0;
}

static double gputex_now_ms(void) {
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (double)ts.tv_sec * 1000.0 + (double)ts.tv_nsec / 1e6;
}

static void gputex_sync_inner(GpuTexture *g);

void gputex_sync(GpuTexture *g) {
	bool hitch = gputex_hitch_enabled();
	bool prof = gputex_load_profile_enabled();
	if (!hitch && !prof) {
		gputex_sync_inner(g);
		return;
	}
	Entry *e = (Entry *)g;
	bool was_dirty = g->dirty && !g->gpu_written;
	uint64_t t0_us = (prof && was_dirty) ? gputex_now_us() : 0;
	double t0 = (hitch && was_dirty) ? gputex_now_ms() : 0.0;
	gputex_sync_inner(g);
	if (was_dirty) {
		if (prof) {
			tex_prof.sync_cnt++;
			tex_prof.sync_us += gputex_now_us() - t0_us;
		}
		if (hitch) {
			double dt = gputex_now_ms() - t0;
			if (dt >= 10.0) {
				fprintf(stderr, "HITCH_TEX %dx%d fmt=%d layers=%d etc2=0x%x ms=%.1f\n",
						e->shape.width, e->shape.height, e->shape.format, nvn_layer_count(&e->shape), e->etc2_format, dt);
			}
		}
	}
}

static void gputex_sync_inner(GpuTexture *g) {
	Entry *e = (Entry *)g; // `g` is the first member
	if (g->target == GL_TEXTURE_BUFFER) {
		sync_buffer(e);
		return;
	}
	if (e->evicted && !ensure_resident(e)) return;
	if (!g->dirty || g->gpu_written) return;
	g->dirty = false;
	if (!uploadable(e)) return;
	const TextureShape *s = &e->shape;
	if (!e->pool || !e->pool->memory || e->offset > e->pool->size || e->storage_size > e->pool->size - e->offset) {
		complain(e, "storage is not inside its memory pool");
		return;
	}
	const NvnFormat *nf = &nvn_formats[s->format];
	const uint8_t *storage = e->pool->memory + e->offset;
	drain_gl_errors();
	gl.BindTexture(g->target, g->name);
	if (s->packaged_layout && s->target != TARGET_3D) {
		// Block-linear, as the game's texture files have it: every layer has its levels one after another.
		size_t layer_bytes = nvn_packaged_layer_bytes(s), room = e->pool->size - e->offset;
		int layers = nvn_layer_count(s);

		// Optional content-addressed ETC2 disk cache fast-path for complete packaged textures.
		const char *cdir = (e->etc2_format && !g->copied_levels) ? cache_dir_active() : NULL;
		uint64_t ckey = 0;
		uint8_t *cache_buf = NULL;
		size_t cache_pos = 0, cache_total = 0;
		int upload_levels = g->levels;
		if (cdir && e->storage_size > 0 && e->storage_size <= room) {
			// Compute how many levels fit in storage_size.
			size_t at0 = 0;
			int avail = 0;
			for (int l = 0; l < s->levels; l++) {
				size_t b = nvn_packaged_level(s, l, NULL, NULL);
				if (!b) break;
				if (l > 0 && at0 + b > e->storage_size) break;
				at0 += b;
				avail = l + 1;
			}
			int up_lvls = avail - g->skipped_levels;
			if (up_lvls > 0) {
				if (up_lvls > g->levels) up_lvls = g->levels;
				upload_levels = up_lvls;
				ckey = etc2_cache_key(e, storage, e->storage_size);
				if (try_upload_from_cache(e, cdir, ckey, upload_levels)) {
					if (gputex_load_profile_enabled()) tex_prof.cache_hits++;
					if (upload_levels < g->levels) gl.TexParameteri(g->target, GL_TEXTURE_MAX_LEVEL, upload_levels - 1);
					GLenum error = gl.GetError ? gl.GetError() : GL_NO_ERROR;
					if (error == GL_NO_ERROR) {
						reclaim_cpu_pages(e);
						return;
					}
					drain_gl_errors();
				} else if (gputex_load_profile_enabled()) {
					tex_prof.cache_misses++;
				}
				for (int lvl = 0; lvl < upload_levels; lvl++) {
					int lw = nvn_level_extent(g->width, lvl), lh = nvn_level_extent(g->height, lvl);
					cache_total += ((size_t)(lw + 3) / 4) * ((size_t)(lh + 3) / 4) * e->etc2_block_bytes;
				}
				cache_total *= (size_t)layers;
				if (cache_total > 0 && cache_total <= (size_t)32 * 1024 * 1024) cache_buf = malloc(cache_total);
			}
		}

		for (int layer = 0; layer < layers; layer++) {
			size_t at = (size_t)layer * layer_bytes;
			for (int level = 0; level < s->levels; level++) {
				size_t pitch;
				unsigned gobs;
				size_t bytes = nvn_packaged_level(s, level, &pitch, &gobs);
				if (!layer_bytes || !bytes || at > room || bytes > room - at) {
					free(cache_buf);
					complain(e, "block-linear storage ends early");
					return;
				}
				if (level > 0 && at + bytes > e->storage_size) {
					// Storage made for less than the layout takes: what is there is all there is.
					int max_lvl = level - 1 > g->skipped_levels ? level - 1 - g->skipped_levels : 0;
					if (max_lvl >= g->levels) max_lvl = g->levels - 1;
					gl.TexParameteri(g->target, GL_TEXTURE_MAX_LEVEL, max_lvl);
					break;
				}
				int gl_level = level - g->skipped_levels;
				if (gl_level >= 0 && (!g->levels || gl_level < g->levels) && !(level < 32 && (g->copied_levels & (1u << level)))) {
					int lw = nvn_level_extent(s->width, level), lh = nvn_level_extent(s->height, level);
					if (!put_box(e, gl_level, 0, 0, layer, lw, lh, &(Source){storage + at, bytes, pitch, gobs})) {
						free(cache_buf);
						complain(e, "a block-linear level does not fit");
						return;
					}
					if (cache_buf) {
						size_t sz = ((size_t)(lw + 3) / 4) * ((size_t)(lh + 3) / 4) * e->etc2_block_bytes;
						if (cache_pos + sz <= cache_total) {
							memcpy(cache_buf + cache_pos, scratch, sz);
							cache_pos += sz;
						}
					}
				}
				at += bytes;
			}
		}
		if (cache_buf) {
			if (cache_pos == cache_total && cdir) write_cache_file(e, cdir, ckey, upload_levels, cache_buf, cache_total);
			free(cache_buf);
		}
		if (g->copied_levels) {
			g->copied_levels = 0;
			g->gpu_written = true;
		}
		GLenum error = gl.GetError ? gl.GetError() : GL_NO_ERROR;
		if (error != GL_NO_ERROR) {
			fprintf(stderr, "gputex: GL error 0x%04x while uploading; ", error);
			complain(e, "upload failed");
		} else {
			reclaim_cpu_pages(e);
		}
		return;
	}
	if (s->packaged_layout) {
		// A volume: only the first level of the first slice is read.
		unsigned log = (unsigned)(s->packaged_layout & 255);
		size_t pitch = nvn_packaged_pitch(s), bytes = nvn_packaged_bytes(s); // more than storage_size: the pool bounds it
		if (!bytes || bytes > e->pool->size - e->offset || !put_box(e, 0, 0, 0, 0, s->width, s->height, &(Source){storage, bytes, pitch, 1u << log}))
			complain(e, "block-linear storage ends early");
		return;
	}
	bool volume = s->target == TARGET_3D;
	int layers = volume ? 1 : nvn_layer_count(s);
	for (int layer = 0; layer < layers; layer++)
		for (int level = g->skipped_levels; level < s->levels && level - g->skipped_levels < g->levels; level++) {
			int w = nvn_level_extent(s->width, level), h = nvn_level_extent(s->height, level), slices = volume ? nvn_level_extent(s->depth, level) : 1;
			size_t offset = nvn_level_offset(s, layer, level), bytes = nvn_level_bytes(s, level);
			if (offset > e->storage_size || bytes > e->storage_size - offset) {
				complain(e, "a level is outside the storage");
				return;
			}
			size_t rows = ((size_t)h + nf->height - 1) / nf->height;
			size_t pitch = nvn_shape_is_linear(s) ? (size_t)s->stride : (size_t)((w + nf->width - 1) / nf->width) * nf->bytes;
			for (int slice = 0; slice < slices; slice++) {
				Source src = {storage + offset + (size_t)slice * pitch * rows, bytes - (size_t)slice * pitch * rows, pitch, 0};
				if (!put_box(e, level - g->skipped_levels, 0, 0, volume ? slice : layer, w, h, &src)) {
					complain(e, "a level's rows are outside the storage");
					return;
				}
			}
		}
	GLenum error = gl.GetError ? gl.GetError() : GL_NO_ERROR;
	if (error != GL_NO_ERROR) {
		fprintf(stderr, "gputex: GL error 0x%04x while uploading; ", error);
		complain(e, "upload failed");
	}
}

bool gputex_copy_in(GpuTexture *g, const TextureView *view, const int32_t box[6], const void *data, ptrdiff_t stride) {
	Entry *e = (Entry *)g;
	if (!uploadable(e) || !data || stride < 0) return false;
	if (e->evicted && !ensure_resident(e)) return false;
	const TextureShape *s = &e->shape;
	const NvnFormat *nf = &nvn_formats[s->format];
	int level = view && view->set & VIEW_LEVELS ? view->base_level : 0, base_layer = view && view->set & VIEW_LAYERS ? view->base_layer : 0;
	if (level < 0 || level >= s->levels || box[3] < 1 || box[4] < 1 || box[5] < 1) return false;
	if (level < g->skipped_levels) return true;
	int gl_level = level - g->skipped_levels;
	if (gl_level >= g->levels) return true;
	int lw = nvn_level_extent(s->width, level), lh = nvn_level_extent(s->height, level);
	if (box[0] < 0 || box[1] < 0 || box[2] < 0 || box[0] + box[3] > lw || box[1] + box[4] > lh || box[0] % nf->width || box[1] % nf->height) return false;
	int limit = s->target == TARGET_3D ? nvn_level_extent(s->depth, level) : nvn_layer_count(s) - base_layer;
	if (box[2] + box[5] > limit) return false;
	size_t cols = ((size_t)box[3] + nf->width - 1) / nf->width, rows = ((size_t)box[4] + nf->height - 1) / nf->height;
	size_t pitch = stride ? (size_t)stride : cols * nf->bytes;
	if (pitch < cols * nf->bytes) return false;
	bool prof = gputex_load_profile_enabled();
	uint64_t t0 = prof ? gputex_now_us() : 0;
	drain_gl_errors();
	gl.BindTexture(g->target, g->name);
	for (int i = 0; i < box[5]; i++) {
		Source src = {(const uint8_t *)data + (size_t)i * pitch * rows, pitch * rows, pitch, 0};
		int z = s->target == TARGET_3D ? box[2] + i : base_layer + box[2] + i;
		if (!put_box(e, gl_level, box[0], box[1], z, box[3], box[4], &src)) {
			if (prof) {
				tex_prof.copy_in_cnt++;
				tex_prof.copy_in_us += gputex_now_us() - t0;
			}
			return false;
		}
	}
	bool ok = (gl.GetError ? gl.GetError() : GL_NO_ERROR) == GL_NO_ERROR;
	if (prof) {
		tex_prof.copy_in_cnt++;
		tex_prof.copy_in_us += gputex_now_us() - t0;
	}
	return ok;
}

void gputex_memory_changed(const MemoryPool *pool, size_t offset, size_t size) {
	if (size == 0) return;
	const PoolSpan *span = spans;
	while (span < spans + POOL_SPANS && span->pool != pool && !(span->pool == NULL && span->high == SIZE_MAX)) {
		if (!span->pool) return;
		span++;
	}
	if (span == spans + POOL_SPANS || offset >= span->high || offset + size <= span->low) return;
	if (span->pool == pool) {
		for (size_t i = 0; i < span->count; i++) {
			Entry *e = span->entries[i];
			if (!e->g.gpu_written && offset < e->offset + e->storage_size && e->offset < offset + size) {
				e->g.dirty = true;
				e->cpu_reclaimed = false;
			}
		}
		return;
	}
	// Overflow fallback (more than POOL_SPANS-1 distinct pools).
	for (size_t i = 0; i < table_room; i++) {
		Entry *e = table[i];
		if (e && e->pool == pool && !e->g.gpu_written && offset < e->offset + e->storage_size && e->offset < offset + size) {
			e->g.dirty = true;
			e->cpu_reclaimed = false;
		}
	}
}

// --- reading back ---

static GLuint depth_reader(void) {
	if (depth_program) return depth_program;
	static const char *const sources[2] = {
		"#version 320 es\nvoid main(){ vec2 p=vec2(float((gl_VertexID<<1)&2),float(gl_VertexID&2)); gl_Position=vec4(p*2.0-1.0,0.0,1.0); }\n",
		"#version 320 es\nprecision highp float;\nuniform highp sampler2D t; uniform int level; out vec4 o;\n"
		"void main(){ o=vec4(vec3(texelFetch(t,ivec2(gl_FragCoord.xy),level).r),1.0); }\n"};
	depth_program = gl.CreateProgram();
	for (int i = 0; i < 2; i++) {
		GLuint shader = gl.CreateShader(i ? GL_FRAGMENT_SHADER : GL_VERTEX_SHADER);
		gl.ShaderSource(shader, 1, &sources[i], NULL);
		gl.CompileShader(shader);
		gl.AttachShader(depth_program, shader);
		gl.DeleteShader(shader);
	}
	gl.LinkProgram(depth_program);
	return depth_program;
}

bool gputex_read_rgba(GpuTexture *g, int level, int layer, uint8_t *rgba) {
	Entry *e = (Entry *)g;
	if (e->evicted || level < 0 || level >= g->levels || layer < 0 || layer >= g->depth || g->target == GL_TEXTURE_2D_MULTISAMPLE ||
		(e->format->flags & F_COMPRESSED) || e->etc2_format != 0)
		return false;
	int w = nvn_level_extent(g->width, level), h = nvn_level_extent(g->height, level);
	size_t pixels = (size_t)w * h;
	GLint previous = 0;
	gl.GetIntegerv(GL_FRAMEBUFFER_BINDING, &previous);
	if (!read_fbo) gl.GenFramebuffers(1, &read_fbo);
	gl.BindFramebuffer(GL_FRAMEBUFFER, read_fbo);
	gl.PixelStorei(GL_PACK_ALIGNMENT, 1);
	bool ok = true;
	if (e->format->flags & (F_DEPTH | F_STENCIL)) {
		// Depth cannot be read back directly: it is drawn as gray into a color texture and read from there.
		// The caller's program, viewport and enables are not restored; this is for captures between frames.
		if (!(e->format->flags & F_DEPTH) || g->target != GL_TEXTURE_2D) ok = false;
		else {
			if (depth_target_w != w || depth_target_h != h) {
				if (depth_target) gl.DeleteTextures(1, &depth_target);
				gl.GenTextures(1, &depth_target);
				gl.BindTexture(GL_TEXTURE_2D, depth_target);
				gl.TexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA8, w, h);
				depth_target_w = w, depth_target_h = h;
			}
			gl.FramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, depth_target, 0);
			gl.DrawBuffers(1, (GLenum[]){GL_COLOR_ATTACHMENT0});
			gl.UseProgram(depth_reader());
			gl.Uniform1i(gl.GetUniformLocation(depth_program, "level"), level);
			gl.Uniform1i(gl.GetUniformLocation(depth_program, "t"), 0);
			gl.ActiveTexture(GL_TEXTURE0);
			gl.BindTexture(GL_TEXTURE_2D, g->name);
			gl.BindSampler(0, 0);
			gl.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
			gl.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
			gl.Disable(GL_DEPTH_TEST), gl.Disable(GL_STENCIL_TEST), gl.Disable(GL_SCISSOR_TEST), gl.Disable(GL_CULL_FACE), gl.Disablei(GL_BLEND, 0);
			gl.ColorMaski(0, 1, 1, 1, 1);
			gl.Viewport(0, 0, w, h);
			gl.DrawArrays(GL_TRIANGLES, 0, 3);
			gl.ReadPixels(0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, rgba);
		}
	} else {
		if (g->target == GL_TEXTURE_2D) gl.FramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, g->name, level);
		else if (g->target == GL_TEXTURE_CUBE_MAP) gl.FramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_CUBE_MAP_POSITIVE_X + (GLenum)layer, g->name, level);
		else gl.FramebufferTextureLayer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, g->name, level, layer);
		gl.ReadBuffer(GL_COLOR_ATTACHMENT0);
		if (gl.CheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) ok = false;
		else if (g->integer) {
			uint32_t *wide = malloc(pixels * 16);
			if (!wide) rt_die("gputex: out of memory reading a texture back");
			gl.ReadPixels(0, 0, w, h, GL_RGBA_INTEGER, g->is_signed ? GL_INT : GL_UNSIGNED_INT, wide);
			for (size_t i = 0; i < pixels * 4; i++) rgba[i] = (uint8_t)wide[i];
			free(wide);
		} else if (e->format->type == GL_UNSIGNED_BYTE && e->format->convert != NORM16) gl.ReadPixels(0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, rgba);
		else {
			float *wide = malloc(pixels * 16);
			if (!wide) rt_die("gputex: out of memory reading a texture back");
			gl.ReadPixels(0, 0, w, h, GL_RGBA, GL_FLOAT, wide);
			for (size_t i = 0; i < pixels * 4; i++) rgba[i] = !(wide[i] > 0) ? 0 : wide[i] >= 1 ? 255 : (uint8_t)(wide[i] * 255 + 0.5f);
			free(wide);
		}
	}
	if (gl.GetError && gl.GetError() != GL_NO_ERROR) ok = false;
	gl.PixelStorei(GL_PACK_ALIGNMENT, 4);
	gl.BindFramebuffer(GL_FRAMEBUFFER, (GLuint)previous);
	return ok;
}
