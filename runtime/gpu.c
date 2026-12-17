// The renderer; see gpu.h.
//
// The game's commands are a state machine like OpenGL's own: bindings accumulate and a draw uses what is
// bound. Commands that bind only update `S`; a draw resolves that state into GL objects:
//
//   shaders    translated off-line (tools/shader), <id>.glsl by nvn_shader_id. A draw whose shaders have no
//              translation is skipped and counted. A linked program exists per combination of stages and of
//              the types the draw needs (integer vertex attributes, render targets and textures), which the
//              translated source leaves to #defines.
//   buffers    vertex, index and uniform data is copied from the game's memory into two persistently mapped
//              rings at each draw: the game writes its memory without telling anyone, and its commands refer
//              to it by address.
//   textures   gputex.c. Render targets live only in GL.
//
// Coordinates: the game runs the console's API with the window origin at the upper left and depth from 0
// to 1. EXT_clip_control gives GL the same rules, so row 0 of every texture is the top row for both.
#define _GNU_SOURCE
#include "gpu.h"
#include "gl.h"
#include "glctx.h"
#include "gputex.h"
#include "nvncmd.h"
#include <errno.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <time.h>
#if defined(__aarch64__) && defined(__ARM_FEATURE_CRC32)
#include <arm_acle.h>
#endif

enum { STAGES = 6, VERTEX = 0, FRAGMENT = 1, COMPUTE = 5 };
enum { UNIFORM_SLOTS = 16, STORAGE_SLOTS = 16, TEXTURE_SLOTS = 128, SAMPLER_SLOTS = 32, IMAGE_SLOTS = 8, ATTRIBS = 16, STREAMS = 16, TARGETS = 8 };
enum { NO_TEXTURE = 0xfffff, TEXTURE_ID_BITS = 20 };
// The first uniform buffer the game binds is the shaders' constant buffer 3; 0 to 2 are the driver's.
enum { FIRST_GAME_CBUF = 3 };

#ifndef GL_MAP_PERSISTENT_BIT_EXT
#define GL_MAP_PERSISTENT_BIT_EXT 0x0040
#define GL_MAP_COHERENT_BIT_EXT 0x0080
#endif
#define GL_TEXTURE_SRGB_DECODE_EXT_ 0x8A48
#define GL_SKIP_DECODE_EXT_ 0x8A4A

// --- what the game has bound ---

static struct {
	const Program *program;
	BlendState blend[TARGETS];
	uint32_t channel_masks;
	ColorState color;
	DepthStencilState depth_stencil;
	MultisampleState multisample;
	PolygonState polygon;
	VertexAttribState attribs[ATTRIBS];
	unsigned attrib_count;
	VertexStreamState streams[STREAMS];
	unsigned stream_count;
	BufferRange vertex_buffers[STREAMS];
	BufferRange uniforms[STAGES][UNIFORM_SLOTS];
	BufferRange storage[STAGES][STORAGE_SLOTS];
	uint32_t textures[STAGES][TEXTURE_SLOTS], samplers[STAGES][SAMPLER_SLOTS], images[STAGES][IMAGE_SLOTS];
	const Texture *colors[TARGETS], *depth;
	TextureView color_views[TARGETS], depth_view;
	unsigned color_count;
	float viewport[4], depth_range[2], blend_color[4], polygon_offset[3];
	int32_t scissor[4];
	bool has_scissor;
	uint32_t stencil_mask[2], stencil_ref[2], stencil_value_mask[2]; // front, back
	const Queue *queue; // of the command being carried out: it knows the texture and sampler pools
} S;

static struct {
	bool active, debug, check_errors, anisotropy;
	char shader_dir[1024];
	char cache_dir[1024];
	bool use_program_cache;
	uint64_t cache_driver_hash;
	bool tell_uniforms;
	int width, height; // of the default framebuffer
	GLuint vao, blit_program, blit_sampler, blit_sampler_nearest, read_fbo;
	GLint blit_crop;
	GLuint copy_program_2d, copy_program_2da, copy_sampler, copy_sampler_srgb, copy_fbo;
	GLint copy_2d_crop, copy_2da_crop, copy_2da_layer;
	GLuint dummy_2d, zero_ubo;
	GLint ssbo_align, ubo_align;
	uint64_t submit; // the submission the upload caches belong to
	uint64_t gputex_epoch;
	unsigned long draws, gl_draws, skipped, untranslated, unsupported, clears, copies, dispatches;
	unsigned long unseen; // draws, clears and copies left out: nothing looks at what they write
	bool keep_unseen;	  // D2R_GPU_KEEP_UNSEEN: a debugging aid, nothing is left out
	uint64_t skip_compute; // D2R_GPU_SKIP_COMPUTE=<shader id>: a measuring aid, that compute shader is never run
	size_t uploaded;
	const char *dump_dir; // D2R_GPU_DUMP: the first colour target is saved there after every draw
	unsigned dump_count, dump_first, dump_last; // D2R_GPU_DUMP_RANGE=<first>-<last>: only those draws
	unsigned long presented, dump_frame;		 // D2R_GPU_DUMP_AFTER=<n>: only after n pictures were presented
	bool tbdr_invalidate, compile_log, batch_stats, draw_batch;
	long hitch_ms;
	unsigned compiled_progs;
} G;

static void batch_flush(void);

// --- differential GL state shadow ---

enum {
	DIRTY_TARGETS  = 1u << 0,
	DIRTY_BLEND    = 1u << 1,
	DIRTY_MASK     = 1u << 2,
	DIRTY_DEPTH    = 1u << 3,
	DIRTY_STENCIL  = 1u << 4,
	DIRTY_POLYGON  = 1u << 5,
	DIRTY_VIEWPORT = 1u << 6,
	DIRTY_SCISSOR  = 1u << 7,
	DIRTY_MS       = 1u << 8,
	DIRTY_ALL      = 0x1ffu,
};
static uint32_t dirty_state = DIRTY_ALL;

typedef struct {
	GLuint buffer;
	const void *pointer;
	GLsizei stride;
	GLenum type;
	uint8_t size, type_class;
	bool normalized;
	unsigned divisor;
	bool valid;
} AttribShadow;

typedef struct {
	GLuint buffer;
	size_t offset, size;
} BufferBind;

enum { TEX_UNITS = 64, UBO_BIND_SLOTS = 32, SSBO_BIND_SLOTS = 32 };
static struct {
	bool valid;
	bool cap_depth, cap_stencil, cap_cull, cap_poly_offset, cap_alpha_to_cov, cap_scissor;
	uint8_t color_mask[TARGETS];
	uint8_t blend_on;
	BlendState blend[TARGETS];
	float blend_color[4];
	GLenum depth_func;
	bool depth_mask;
	GLenum stencil_func[2];
	GLint stencil_ref[2];
	uint32_t stencil_vmask[2], stencil_wmask[2];
	uint16_t stencil_ops[2];
	GLenum cull_face, front_face;
	float poly_factor, poly_units;
	GLint vp[4], sc[4];
	float dr[2];
	GLuint active_unit;
	GLuint tex[TEX_UNITS];
	GLenum tex_target[TEX_UNITS];
	GLuint sampler[TEX_UNITS];
	GLuint vbo, ebo;
	AttribShadow attribs[ATTRIBS];
	BufferBind ubo[UBO_BIND_SLOTS];
	BufferBind ssbo[SSBO_BIND_SLOTS];
} GL;

static void shadow_invalidate_all(void) {
	GL.valid = false;
	dirty_state = DIRTY_ALL;
	GL.active_unit = ~0u;
	GL.vbo = ~0u;
	GL.ebo = ~0u;
	for (unsigned i = 0; i < TEX_UNITS; i++) GL.tex[i] = ~0u, GL.tex_target[i] = 0, GL.sampler[i] = ~0u;
	for (unsigned i = 0; i < ATTRIBS; i++) GL.attribs[i].valid = false;
	for (unsigned i = 0; i < UBO_BIND_SLOTS; i++) GL.ubo[i].buffer = ~0u;
	for (unsigned i = 0; i < SSBO_BIND_SLOTS; i++) GL.ssbo[i].buffer = ~0u;
}

static inline void shadow_invalidate_active_tex(void) {
	if (GL.active_unit < TEX_UNITS) GL.tex[GL.active_unit] = ~0u;
}

static inline void gl_bind_vbo(GLuint buf) {
	if (GL.vbo != buf) {
		gl.BindBuffer(GL_ARRAY_BUFFER, buf);
		GL.vbo = buf;
	}
}

static inline void gl_bind_ebo(GLuint buf) {
	if (GL.ebo != buf) {
		gl.BindBuffer(GL_ELEMENT_ARRAY_BUFFER, buf);
		GL.ebo = buf;
	}
}

static inline void gl_bind_ubo_range(GLuint slot, GLuint buf, size_t offset, size_t size) {
	if (slot < UBO_BIND_SLOTS && GL.ubo[slot].buffer == buf && GL.ubo[slot].offset == offset && GL.ubo[slot].size == size) return;
	gl.BindBufferRange(GL_UNIFORM_BUFFER, slot, buf, (GLintptr)offset, (GLsizeiptr)size);
	if (slot < UBO_BIND_SLOTS) GL.ubo[slot] = (BufferBind){buf, offset, size};
}

static inline void gl_bind_ssbo_range(GLuint slot, GLuint buf, size_t offset, size_t size) {
	if (slot < SSBO_BIND_SLOTS && GL.ssbo[slot].buffer == buf && GL.ssbo[slot].offset == offset && GL.ssbo[slot].size == size) return;
	gl.BindBufferRange(GL_SHADER_STORAGE_BUFFER, slot, buf, (GLintptr)offset, (GLsizeiptr)size);
	if (slot < SSBO_BIND_SLOTS) GL.ssbo[slot] = (BufferBind){buf, offset, size};
}

static void complain_once(bool *said, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void complain_once(bool *said, const char *fmt, ...) {
	if (*said) return;
	*said = true;
	va_list args;
	va_start(args, fmt);
	fputs("gpu: ", stderr);
	vfprintf(stderr, fmt, args);
	fputc('\n', stderr);
	va_end(args);
}

static void check(const char *what) {
	if (!G.check_errors) return;
	for (GLenum error; (error = gl.GetError()) != GL_NO_ERROR;) fprintf(stderr, "gpu: GL error 0x%04x after %s\n", error, what);
}

// --- profiling ---
// D2R_GPU_PROFILE=cpu|pass|draw prints, for each picture, the wall-clock time of the renderer's own steps.
// "pass" also waits for the GPU whenever the render targets change, and "draw" after every draw: that is
// how GPU time gets a pass or a pair of shaders to its name, at the price of the waits themselves.
enum { P_TARGETS, P_TEXTURES, P_PIPELINE, P_STATE, P_UNIFORMS, P_STORAGE, P_VERTEX, P_DRAW, P_DISPATCH, P_COPY, P_CLEAR, P_WAIT, P_PRESENT, P_BUCKETS };
static const char *const profile_names[P_BUCKETS] = {"targets", "textures", "pipeline", "state", "uniforms", "storage", "vertex", "draw", "dispatch", "copy", "clear", "wait", "present"};
typedef struct {
	uint64_t vertex, fragment;
	double ms;
	unsigned draws;
	int width, height;
} ProfileRow;
enum { PROFILE_OFF, PROFILE_CPU, PROFILE_PASS, PROFILE_DRAW, PROFILE_ROWS = 512, WAIT_SITES = 8 };
static struct {
	int mode;
	double ms[P_BUCKETS];
	ProfileRow rows[PROFILE_ROWS], pass;
	size_t bytes[4], takes[4]; // uploaded: vertex ring, uniform ring, storage ring, storage outside the ring
	struct {
		int line; // of this file: who had to wait for the GPU
		unsigned times;
		double ms;
	} waits[WAIT_SITES];
	int row_count;
	const void *framebuffer; // of the pass being drawn
} prof;

static double profile_now(void) {
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return (double)t.tv_sec * 1e3 + (double)t.tv_nsec / 1e6;
}

static inline double profile_begin(void) {
	return prof.mode ? profile_now() : 0;
}

static inline void profile_end(int bucket, double began) {
	if (prof.mode) prof.ms[bucket] += profile_now() - began;
}

// A wait for the GPU that the renderer could not do without, and the line that asked for it.
static void profile_waited(double began, int line) {
	if (!prof.mode) return;
	double ms = profile_now() - began;
	prof.ms[P_WAIT] += ms;
	int i = 0;
	while (i < WAIT_SITES - 1 && prof.waits[i].times && prof.waits[i].line != line) i++; // the last takes the rest
	prof.waits[i].line = line, prof.waits[i].times++, prof.waits[i].ms += ms;
}

// Waits for everything issued so far and returns how long that took.
static double profile_wait(void) {
	double began = profile_now();
	gl.Finish();
	double ms = profile_now() - began;
	prof.ms[P_WAIT] += ms;
	return ms;
}

// Ends the pass being drawn: what the GPU still owes for it is its time.
static void profile_close_pass(void) {
	batch_flush();
	if (prof.mode != PROFILE_PASS || !prof.framebuffer) return;
	prof.pass.ms += profile_wait();
	if (prof.row_count < PROFILE_ROWS) prof.rows[prof.row_count++] = prof.pass;
	prof.framebuffer = NULL;
}

static void profile_drawn(const void *framebuffer, uint64_t vertex, uint64_t fragment, int width, int height) {
	if (prof.mode == PROFILE_PASS) {
		if (prof.framebuffer != framebuffer) {
			profile_close_pass();
			prof.pass = (ProfileRow){vertex, fragment, 0, 0, width, height};
			prof.framebuffer = framebuffer;
		}
		prof.pass.draws++;
	} else if (prof.mode == PROFILE_DRAW) {
		double ms = profile_wait();
		ProfileRow *row = prof.rows;
		for (; row < prof.rows + prof.row_count; row++)
			if (row->vertex == vertex && row->fragment == fragment && row->width == width && row->height == height) break;
		if (row == prof.rows + PROFILE_ROWS) row--; // the table is full: the last row takes the rest
		else if (row == prof.rows + prof.row_count) *row = (ProfileRow){vertex, fragment, 0, 0, width, height}, prof.row_count++;
		row->ms += ms;
		row->draws++;
	}
}

static int profile_order(const void *a, const void *b) {
	double x = ((const ProfileRow *)a)->ms, y = ((const ProfileRow *)b)->ms;
	return x < y ? 1 : x > y ? -1 : 0;
}

static void profile_report(void) {
	if (!prof.mode) return;
	profile_close_pass();
	double total = 0;
	fprintf(stderr, "PROFILE %lu", G.presented);
	for (int i = 0; i < P_BUCKETS; i++) {
		fprintf(stderr, " %s=%.1f", profile_names[i], prof.ms[i]);
		total += prof.ms[i];
	}
	fprintf(stderr, " total=%.1f uploaded=%zu\n", total, G.uploaded);
	fprintf(stderr, "PROFILE bytes vertex=%zu/%zu uniform=%zu/%zu storage=%zu/%zu large=%zu/%zu\n", prof.bytes[0], prof.takes[0], prof.bytes[1], prof.takes[1],
			prof.bytes[2], prof.takes[2], prof.bytes[3], prof.takes[3]);
	if (prof.waits[0].times) {
		fprintf(stderr, "PROFILE waits");
		for (int i = 0; i < WAIT_SITES && prof.waits[i].times; i++) fprintf(stderr, " %d:%.1f/%u", prof.waits[i].line, prof.waits[i].ms, prof.waits[i].times);
		fprintf(stderr, "\n");
		memset(prof.waits, 0, sizeof prof.waits);
	}
	memset(prof.bytes, 0, sizeof prof.bytes);
	memset(prof.takes, 0, sizeof prof.takes);
	if (prof.mode == PROFILE_DRAW) qsort(prof.rows, (size_t)prof.row_count, sizeof *prof.rows, profile_order);
	for (int i = 0; i < prof.row_count && (prof.mode == PROFILE_PASS || i < 40); i++) {
		const ProfileRow *row = &prof.rows[i];
		fprintf(stderr, "PROFILE %s %2d ms=%.1f draws=%u %dx%d vs=%016llx fs=%016llx\n", prof.mode == PROFILE_PASS ? "pass" : "pair", i, row->ms,
				row->draws, row->width, row->height, (unsigned long long)row->vertex, (unsigned long long)row->fragment);
	}
	memset(prof.ms, 0, sizeof prof.ms);
	prof.row_count = 0;
}

// --- notifications from other threads ---
// The game frees textures and flushes memory on threads that have no context. They are kept here until the
// thread that draws next looks.

typedef struct {
	const MemoryPool *pool; // NULL: `gone` is a texture to forget
	size_t offset, size;
	const Texture *gone;
} Notice;

static pthread_mutex_t notice_lock = PTHREAD_MUTEX_INITIALIZER;
static Notice *notices;
static size_t notice_count, notice_room;

static void notice_add(Notice notice) {
	pthread_mutex_lock(&notice_lock);
	if (notice_count == notice_room) {
		notice_room = notice_room ? notice_room * 2 : 256;
		notices = realloc(notices, notice_room * sizeof *notices);
		if (!notices) rt_die("gpu: out of memory for %zu notices", notice_room);
	}
	notices[notice_count++] = notice;
	pthread_mutex_unlock(&notice_lock);
}

void gpu_memory_changed(const MemoryPool *pool, size_t offset, size_t size) {
	if (G.active && size) notice_add((Notice){pool, offset, size, NULL});
}

void gpu_texture_gone(const Texture *texture) {
	if (G.active) notice_add((Notice){NULL, 0, 0, texture});
}

void gpu_program_gone(const Program *program) {
	// Programs are known by their stages' contents, not by address: nothing refers to the object.
	(void)program;
}

// --- framebuffers ---

typedef struct {
	GLuint name[TARGETS + 1]; // GL textures; the last is the depth target
	const Texture *owner[TARGETS + 1];
	int level[TARGETS + 1], layer[TARGETS + 1];
	GLuint fbo;
	int width, height;
	uint64_t used;
} Framebuffer;

enum { FRAMEBUFFERS = 128 };
static Framebuffer framebuffers[FRAMEBUFFERS];
static uint64_t framebuffer_clock;
static Framebuffer *current_framebuffer;
static GpuTexture *current_targets[TARGETS + 1];

static void drop_framebuffers_of(const Texture *texture) {
	for (Framebuffer *f = framebuffers; f < framebuffers + FRAMEBUFFERS; f++) {
		if (!f->fbo) continue;
		for (int i = 0; i <= TARGETS; i++)
			if (f->owner[i] == texture) {
				gl.DeleteFramebuffers(1, &f->fbo);
				if (current_framebuffer == f) {
					current_framebuffer = NULL;
					dirty_state |= DIRTY_TARGETS;
				}
				*f = (Framebuffer){0};
				break;
			}
	}
}

static void drawn_gone(const Texture *texture);
static unsigned find_drawn_owner(const Texture *owner);
static void invalidate_current_depth(void);
static void note_depth_bound(const Texture *owner);
static void invalidate_upload_range(uint64_t address, size_t size);
static bool drop_gpu_written_range(uint64_t address, size_t size, bool flush_partial);
static void flush_gpu_written_ring(void);
static bool flush_gpu_written_range_from(uint64_t address, size_t size, int line);
#define flush_gpu_written_range(address, size) flush_gpu_written_range_from(address, size, __LINE__)

static void take_notices(void) {
	batch_flush();
	pthread_mutex_lock(&notice_lock);
	for (size_t i = 0; i < notice_count; i++) {
		if (notices[i].pool) {
			gputex_memory_changed(notices[i].pool, notices[i].offset, notices[i].size);
			if (notices[i].pool->memory) {
				uint64_t addr = (uint64_t)(uintptr_t)(notices[i].pool->memory + notices[i].offset);
				drop_gpu_written_range(addr, notices[i].size, false);
				invalidate_upload_range(addr, notices[i].size);
			}
		} else {
			drawn_gone(notices[i].gone);
			drop_framebuffers_of(notices[i].gone);
			gputex_forget(notices[i].gone);
			for (unsigned u = 0; u < TEX_UNITS; u++) GL.tex[u] = ~0u;
		}
	}
	notice_count = 0;
	pthread_mutex_unlock(&notice_lock);
}

static int view_level(const GpuTexture *g, const TextureView *view) {
	int level = (view->set & VIEW_LEVELS ? view->base_level : 0) - g->skipped_levels;
	return level < 0 ? 0 : level >= g->levels ? g->levels - 1 : level;
}

static void attach(GLenum point, const GpuTexture *g, int level, int layer) {
	switch (g->target) {
	case GL_TEXTURE_2D:
	case GL_TEXTURE_2D_MULTISAMPLE:
		gl.FramebufferTexture2D(GL_FRAMEBUFFER, point, g->target, g->name, level);
		break;
	case GL_TEXTURE_CUBE_MAP:
		gl.FramebufferTexture2D(GL_FRAMEBUFFER, point, GL_TEXTURE_CUBE_MAP_POSITIVE_X + (GLenum)layer, g->name, level);
		break;
	default:
		gl.FramebufferTextureLayer(GL_FRAMEBUFFER, point, g->name, level, layer);
	}
}

static void set(GLenum what, bool on);

// Binds the framebuffer of the bound render targets. False when there are none it can draw into.
static bool bind_targets(void) {
	if (!(dirty_state & DIRTY_TARGETS) && current_framebuffer) return true;
	batch_flush();
	Framebuffer want = {0};
	bool any = false;
	uint32_t fresh = 0; // targets drawn into for the first time
	for (unsigned i = 0; i <= TARGETS; i++) {
		const Texture *texture = i == TARGETS ? S.depth : i < S.color_count ? S.colors[i] : NULL;
		const TextureView *view = i == TARGETS ? &S.depth_view : &S.color_views[i];
		current_targets[i] = texture ? gputex_get(texture) : NULL;
		GpuTexture *g = current_targets[i];
		if (!g) continue;
		shadow_invalidate_active_tex();
		if (!g->drawn) {
			unsigned p = find_drawn_owner(texture);
			if (p) g->drawn = (uint16_t)p;
		}
		want.name[i] = g->name;
		want.owner[i] = texture;
		want.level[i] = view_level(g, view);
		want.layer[i] = view->set & VIEW_LAYERS ? view->base_layer : 0;
		int w = g->width >> want.level[i], h = g->height >> want.level[i];
		if (!any || w < want.width) want.width = w ? w : 1;
		if (!any || h < want.height) want.height = h ? h : 1;
		any = true;
		// What the texture's memory holds is what a draw that does not cover the whole target leaves around it.
		// Memory the game cannot write holds nothing yet: the target is cleared instead, which costs the driver
		// no copy of the texels.
		if (!g->gpu_written) {
			if (texture->pool && (texture->pool->flags & POOL_CPU_NO_ACCESS) && !texture->shape.packaged_layout) fresh |= 1u << i;
			else {
				if (texture->pool && texture->pool->memory)
					flush_gpu_written_range((uint64_t)(uintptr_t)(texture->pool->memory + texture->offset), texture->storage_size);
				gputex_sync(g);
				shadow_invalidate_active_tex();
			}
		}
		g->gpu_written = true;
		g->dirty = false;
	}
	if (!any) return false;
	Framebuffer *f = NULL, *oldest = framebuffers;
	for (Framebuffer *at = framebuffers; at < framebuffers + FRAMEBUFFERS; at++) {
		if (at->fbo && !memcmp(at->name, want.name, sizeof want.name) && !memcmp(at->owner, want.owner, sizeof want.owner) &&
			!memcmp(at->level, want.level, sizeof want.level) && !memcmp(at->layer, want.layer, sizeof want.layer)) {
			f = at;
			break;
		}
		if (at->used < oldest->used) oldest = at;
	}
	if (current_framebuffer && current_framebuffer != f) invalidate_current_depth();
	if (f) {
		if (f != current_framebuffer) gl.BindFramebuffer(GL_FRAMEBUFFER, f->fbo);
	} else {
		f = oldest;
		if (f->fbo) gl.DeleteFramebuffers(1, &f->fbo);
		*f = want;
		gl.GenFramebuffers(1, &f->fbo);
		gl.BindFramebuffer(GL_FRAMEBUFFER, f->fbo);
		GLenum buffers[TARGETS];
		GLsizei slots = 1; // depth-only uses a single GL_NONE, not eight inactive outputs
		for (int i = 0; i < TARGETS; i++) {
			buffers[i] = current_targets[i] ? GL_COLOR_ATTACHMENT0 + (GLenum)i : GL_NONE;
			if (current_targets[i]) slots = i + 1;
			if (current_targets[i]) attach(buffers[i], current_targets[i], f->level[i], f->layer[i]);
		}
		if (current_targets[TARGETS]) attach(current_targets[TARGETS]->attachment, current_targets[TARGETS], f->level[TARGETS], f->layer[TARGETS]);
		gl.DrawBuffers(slots, buffers);
		GLenum status = gl.CheckFramebufferStatus(GL_FRAMEBUFFER);
		if (status != GL_FRAMEBUFFER_COMPLETE) {
			static bool said;
			complain_once(&said, "framebuffer incomplete (0x%04x): color format %d, depth format %d", status,
						  current_targets[0] ? current_targets[0]->format : 0, current_targets[TARGETS] ? current_targets[TARGETS]->format : 0);
		}
	}
	f->used = ++framebuffer_clock;
	if (current_framebuffer != f && f->owner[TARGETS]) note_depth_bound(f->owner[TARGETS]);
	current_framebuffer = f;
	dirty_state &= ~DIRTY_TARGETS;
	dirty_state |= DIRTY_BLEND | DIRTY_MASK;
	if (fresh) {
		// The draw or clear that follows sets the masks and the scissor it wants.
		set(GL_SCISSOR_TEST, false);
		GL.cap_scissor = false;
		for (unsigned i = 0; i < TARGETS; i++) {
			if (!(fresh >> i & 1)) continue;
			gl.ColorMaski(i, 1, 1, 1, 1);
			GL.color_mask[i] = 15;
			if (!current_targets[i]->integer) gl.ClearBufferfv(GL_COLOR, (GLint)i, (GLfloat[4]){0});
			else if (current_targets[i]->is_signed) gl.ClearBufferiv(GL_COLOR, (GLint)i, (GLint[4]){0});
			else gl.ClearBufferuiv(GL_COLOR, (GLint)i, (GLuint[4]){0});
		}
		if (fresh >> TARGETS & 1) {
			GLenum attachment = current_targets[TARGETS]->attachment;
			if (attachment != GL_STENCIL_ATTACHMENT) {
				gl.DepthMask(GL_TRUE);
				GL.depth_mask = true;
				gl.ClearBufferfv(GL_DEPTH, 0, (GLfloat[1]){0});
			}
			if (attachment != GL_DEPTH_ATTACHMENT) {
				gl.StencilMaskSeparate(GL_FRONT_AND_BACK, 0xff);
				GL.stencil_wmask[0] = GL.stencil_wmask[1] = 0xff;
				gl.ClearBufferiv(GL_STENCIL, 0, (GLint[1]){0});
			}
		}
		dirty_state |= DIRTY_SCISSOR | DIRTY_MASK | DIRTY_DEPTH | DIRTY_STENCIL;
	}
	return true;
}

static int gpu_load_prof_mode = -1;
static GpuLoadProfile gpu_load_prof;

static bool gpu_load_prof_enabled(void) {
	if (gpu_load_prof_mode < 0) {
		const char *e = getenv("D2R_LOAD_PROFILE");
		gpu_load_prof_mode = (e && e[0] && atoi(e) != 0) ? 1 : 0;
	}
	return gpu_load_prof_mode != 0;
}

static uint64_t gpu_now_us(void) {
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000000ull + (uint64_t)ts.tv_nsec / 1000ull;
}

void gpu_profile_load_snapshot(GpuLoadProfile *out) {
	if (out) *out = gpu_load_prof;
}

// --- buffers ---
// A ring is one buffer the driver keeps mapped. Data goes in at the cursor; a draw refers to what it put there
// by offset. The cursor wraps, so a ring must hold more than what the frames still being drawn use.

enum { RING_SEGS = 4 };
typedef struct {
	GLuint buffer;
	GLenum target;
	uint8_t *map;
	size_t size, at;
	uint64_t generation;
	bool readable; // what shaders write there is read back through the mapping
	GLsync seg_fence[RING_SEGS];
	uint64_t seg_fence_gen[RING_SEGS];
	bool seg_dirty[RING_SEGS];
	uint64_t seg_dirty_gen[RING_SEGS];
} Ring;

static Ring vertex_ring = {.target = GL_ARRAY_BUFFER, .size = 8u << 20}, uniform_ring = {.target = GL_UNIFORM_BUFFER, .size = 4u << 20},
			storage_ring = {.target = GL_SHADER_STORAGE_BUFFER, .size = 4u << 20, .readable = true};

static bool ring_can_fence(void) {
	return gl.FenceSync != NULL && gl.ClientWaitSync != NULL && gl.DeleteSync != NULL;
}

static void ring_clear_fences(Ring *ring) {
	for (unsigned s = 0; s < RING_SEGS; s++) {
		if (ring->seg_fence[s] && gl.DeleteSync) gl.DeleteSync(ring->seg_fence[s]);
		ring->seg_fence[s] = NULL;
		ring->seg_fence_gen[s] = 0;
		ring->seg_dirty[s] = false;
		ring->seg_dirty_gen[s] = 0;
	}
}

static void ring_touch_range(Ring *ring, size_t start, size_t end) {
	if (!ring_can_fence() || ring->size < RING_SEGS || end <= start) return;
	size_t seg_sz = ring->size / RING_SEGS;
	unsigned s0 = (unsigned)(start / seg_sz);
	if (s0 >= RING_SEGS) s0 = RING_SEGS - 1;
	unsigned s1 = (unsigned)((end - 1) / seg_sz);
	if (s1 >= RING_SEGS) s1 = RING_SEGS - 1;
	for (unsigned s = s0; s <= s1; s++) {
		ring->seg_dirty[s] = true;
		ring->seg_dirty_gen[s] = ring->generation;
	}
}

static void ring_acquire_range(Ring *ring, size_t start, size_t end) {
	if (!ring_can_fence() || ring->size < RING_SEGS || end <= start) return;
	size_t seg_sz = ring->size / RING_SEGS;
	unsigned s0 = (unsigned)(start / seg_sz);
	if (s0 >= RING_SEGS) s0 = RING_SEGS - 1;
	unsigned s1 = (unsigned)((end - 1) / seg_sz);
	if (s1 >= RING_SEGS) s1 = RING_SEGS - 1;
	for (unsigned s = s0; s <= s1; s++) {
		if (ring->seg_dirty[s] && ring->seg_dirty_gen[s] < ring->generation) {
			double began = profile_begin();
			gl.Finish();
			profile_waited(began, __LINE__);
			if (gpu_load_prof_enabled()) gpu_load_prof.ring_finish_fallbacks++;
			ring_clear_fences(ring);
			break;
		}
		if (ring->seg_fence[s] != NULL && ring->seg_fence_gen[s] < ring->generation) {
			GLenum st = gl.ClientWaitSync(ring->seg_fence[s], 0, 0);
			if (st == GL_ALREADY_SIGNALED || st == GL_CONDITION_SATISFIED) {
				if (gpu_load_prof_enabled()) gpu_load_prof.ring_fence_hits++;
			} else {
				double began = profile_begin();
				uint64_t tw = gpu_load_prof_enabled() ? gpu_now_us() : 0;
				gl.ClientWaitSync(ring->seg_fence[s], GL_SYNC_FLUSH_COMMANDS_BIT, 2000000000ull);
				profile_waited(began, __LINE__);
				if (gpu_load_prof_enabled()) {
					gpu_load_prof.ring_fence_waits++;
					gpu_load_prof.ring_fence_wait_us += gpu_now_us() - tw;
				}
			}
			gl.DeleteSync(ring->seg_fence[s]);
			ring->seg_fence[s] = NULL;
			ring->seg_fence_gen[s] = 0;
		}
	}
	for (unsigned s = s0; s <= s1; s++) {
		ring->seg_dirty[s] = true;
		ring->seg_dirty_gen[s] = ring->generation;
	}
}

static void ring_end_frame(Ring *ring) {
	if (!ring_can_fence()) return;
	for (unsigned s = 0; s < RING_SEGS; s++) {
		if (!ring->seg_dirty[s]) continue;
		if (ring->seg_fence[s]) gl.DeleteSync(ring->seg_fence[s]);
		ring->seg_fence[s] = gl.FenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
		ring->seg_fence_gen[s] = ring->seg_dirty_gen[s];
		ring->seg_dirty[s] = false;
	}
}

static void ring_open(Ring *ring) {
	ring_clear_fences(ring);
	GLbitfield flags = GL_MAP_WRITE_BIT | GL_MAP_PERSISTENT_BIT_EXT | GL_MAP_COHERENT_BIT_EXT | (ring->readable ? GL_MAP_READ_BIT : 0);
	gl.GenBuffers(1, &ring->buffer);
	gl.BindBuffer(ring->target, ring->buffer);
	gl.BufferStorageEXT(ring->target, (GLsizeiptr)ring->size, NULL, flags);
	ring->map = gl.MapBufferRange(ring->target, 0, (GLsizeiptr)ring->size, flags);
	if (!ring->map) rt_die("gpu: cannot map target 0x%x size %zu (GL error 0x%04x)", ring->target, ring->size, gl.GetError());
	ring->at = 0;
	ring->generation++;
}

// Fast 128-bit content hash for cross-submission cache verification (4-way ILP).
typedef struct {
	uint64_t h0, h1;
} BufHash;

static BufHash shader_cache_hash(const void *data, size_t size) {
	const uint8_t *p = (const uint8_t *)data;
	uint64_t a = 0x9e3779b97f4a7c15ull ^ size;
	uint64_t b = 0xc2b2ae3d27d4eb4full ^ (size * 0x517cc1b727220a95ull);
	uint64_t c = 0x165667b19e3779f9ull;
	uint64_t d = 0x85ebca77c2b2ae63ull;
	size_t n = size;
	while (n >= 32) {
		uint64_t w0, w1, w2, w3;
		memcpy(&w0, p, 8);
		memcpy(&w1, p + 8, 8);
		memcpy(&w2, p + 16, 8);
		memcpy(&w3, p + 24, 8);
		a = (a ^ w0) * 0xff51afd7ed558ccdull;
		b = (b ^ w1) * 0xc4ceb9fe1a85ec53ull;
		c = (c ^ w2) * 0x9e3779b97f4a7c15ull;
		d = (d ^ w3) * 0xbf58476d1ce4e5b9ull;
		p += 32;
		n -= 32;
	}
	while (n >= 8) {
		uint64_t w;
		memcpy(&w, p, 8);
		a = (a ^ w) * 0xff51afd7ed558ccdull;
		p += 8;
		n -= 8;
	}
	if (n) {
		uint64_t tail = 0;
		memcpy(&tail, p, n);
		b = (b ^ tail) * 0xc4ceb9fe1a85ec53ull;
	}
	a ^= c >> 29;
	b ^= d >> 31;
	a *= 0xff51afd7ed558ccdull;
	b *= 0xc4ceb9fe1a85ec53ull;
	return (BufHash){a ^ (a >> 33) ^ c, b ^ (b >> 33) ^ d};
}

static BufHash buf_hash(const void *data, size_t size) {
#if defined(__aarch64__) && defined(__ARM_FEATURE_CRC32)
	const uint8_t *p = (const uint8_t *)data;
	uint32_t c0 = (uint32_t)size;
	uint32_t c1 = (uint32_t)(size >> 32) ^ 0x9e3779b9u;
	uint32_t c2 = 0x85ebca6bu;
	uint32_t c3 = 0xc2b2ae35u;
	size_t n = size;
	while (n >= 32) {
		uint64_t w0, w1, w2, w3;
		memcpy(&w0, p, 8);
		memcpy(&w1, p + 8, 8);
		memcpy(&w2, p + 16, 8);
		memcpy(&w3, p + 24, 8);
		c0 = __crc32cd(c0, w0);
		c1 = __crc32cd(c1, w1);
		c2 = __crc32cd(c2, w2);
		c3 = __crc32cd(c3, w3);
		p += 32;
		n -= 32;
	}
	while (n >= 8) {
		uint64_t w;
		memcpy(&w, p, 8);
		c0 = __crc32cd(c0, w);
		c2 = __crc32cd(c2, w ^ 0x9e3779b97f4a7c15ull);
		p += 8;
		n -= 8;
	}
	while (n--) {
		uint8_t b = *p++;
		c1 = __crc32cb(c1, b);
		c3 = __crc32cb(c3, (uint8_t)(b ^ 0x5au));
	}
	uint64_t h0 = ((uint64_t)c0 << 32) | c1;
	uint64_t h1 = ((uint64_t)c2 << 32) | c3;
	h0 ^= h1 >> 29;
	h1 ^= h0 >> 31;
	h0 *= 0xff51afd7ed558ccdull;
	h1 *= 0xc4ceb9fe1a85ec53ull;
	return (BufHash){h0 ^ (h0 >> 33), h1 ^ (h1 >> 33)};
#else
	return shader_cache_hash(data, size);
#endif
}

// --- async GPU-written SSBO tracking ---
typedef struct {
	uint64_t address;
	size_t size;
	GLuint buffer;
	size_t offset;
	uint64_t generation, submit;
	BufHash ram_hash;
	bool in_ring;
	bool valid;
	GLsync done;  // signaled once the GPU has written the bytes
	bool awaited; // a copy the game asked for: its memory gets the bytes as soon as the GPU has written them
	uint64_t asked; // the submission that asked
} GpuWritten;

enum { GPU_WRITTEN_MAX = 64 };
static GpuWritten gpu_written[GPU_WRITTEN_MAX];
static unsigned gpu_written_count, gpu_written_awaited;

// The memory holds what counts from here on.
static void forget_gpu_written(GpuWritten *gw) {
	if (gw->done) gl.DeleteSync(gw->done);
	gw->done = NULL;
	if (gw->awaited) gpu_written_awaited--;
	gw->awaited = false;
	gw->valid = false;
	gpu_written_count--;
}

// Waits until the GPU has written an entry's bytes: for the shader that writes them, not for the whole frame
// (glFinish), which costs the frame it is called in. `line` names who could not do without.
static void wait_gpu_written(const GpuWritten *gw, int line) {
	double began = profile_begin();
	GLenum state = gw->done ? gl.ClientWaitSync(gw->done, GL_SYNC_FLUSH_COMMANDS_BIT, 2000000000ull) : GL_WAIT_FAILED;
	if (state != GL_ALREADY_SIGNALED && state != GL_CONDITION_SATISFIED) gl.Finish();
	profile_waited(began, line);
}

static void gpu_written_readback_entry(GpuWritten *gw) {
	void *dst = (void *)(uintptr_t)gw->address;
	if (gw->in_ring) {
		memcpy(dst, storage_ring.map + gw->offset, gw->size);
	} else {
		gl.BindBuffer(GL_COPY_READ_BUFFER, gw->buffer);
		void *mapped = gl.MapBufferRange(GL_COPY_READ_BUFFER, (GLintptr)gw->offset, (GLsizeiptr)gw->size, GL_MAP_READ_BIT);
		check("compute read mapping");
		if (!mapped) rt_die("gpu: storage readback mapping failed");
		memcpy(dst, mapped, gw->size);
		if (!gl.UnmapBuffer(GL_COPY_READ_BUFFER)) rt_die("gpu: storage readback was lost");
		gl.BindBuffer(GL_COPY_READ_BUFFER, 0);
	}
}

static void flush_gpu_written_ring(void) {
	if (!gpu_written_count) return;
	for (unsigned i = 0; i < GPU_WRITTEN_MAX; i++) {
		if (!gpu_written[i].valid || !gpu_written[i].in_ring) continue;
		gpu_written_readback_entry(&gpu_written[i]);
		forget_gpu_written(&gpu_written[i]);
	}
}

static bool flush_gpu_written_range_from(uint64_t address, size_t size, int line) {
	if (!gpu_written_count || !size) return false;
	uint64_t end = address + size;
	bool any = false;
	for (unsigned i = 0; i < GPU_WRITTEN_MAX; i++) {
		GpuWritten *gw = &gpu_written[i];
		if (!gw->valid) continue;
		if (address < gw->address + gw->size && gw->address < end) {
			wait_gpu_written(gw, line);
			any = true;
			gpu_written_readback_entry(gw);
			forget_gpu_written(gw);
		}
	}
	return any;
}

static void flush_gpu_written_buffer(GLuint buffer) {
	if (!gpu_written_count || !buffer) return;
	for (unsigned i = 0; i < GPU_WRITTEN_MAX; i++) {
		GpuWritten *gw = &gpu_written[i];
		if (!gw->valid || gw->buffer != buffer) continue;
		wait_gpu_written(gw, __LINE__);
		gpu_written_readback_entry(gw);
		forget_gpu_written(gw);
	}
}

static bool drop_gpu_written_range(uint64_t address, size_t size, bool flush_partial) {
	if (!gpu_written_count || !size) return false;
	uint64_t end = address + size;
	bool waited = false;
	for (unsigned i = 0; i < GPU_WRITTEN_MAX; i++) {
		GpuWritten *gw = &gpu_written[i];
		if (!gw->valid) continue;
		if (address < gw->address + gw->size && gw->address < end) {
			bool fully_covered = address <= gw->address && end >= gw->address + gw->size;
			if (!fully_covered && flush_partial) {
				wait_gpu_written(gw, __LINE__);
				waited = true;
				gpu_written_readback_entry(gw);
			}
			forget_gpu_written(gw);
		}
	}
	return waited;
}

static GpuWritten *find_gpu_written_covering(uint64_t address, size_t size) {
	if (!gpu_written_count || !size) return NULL;
	uint64_t end = address + size;
	for (unsigned i = 0; i < GPU_WRITTEN_MAX; i++) {
		GpuWritten *gw = &gpu_written[i];
		if (!gw->valid) continue;
		if (address >= gw->address && end <= gw->address + gw->size) {
			if (gw->submit != G.submit) {
				BufHash h = buf_hash((const void *)(uintptr_t)gw->address, gw->size);
				if (h.h0 != gw->ram_hash.h0 || h.h1 != gw->ram_hash.h1) {
					forget_gpu_written(gw);
					continue;
				}
				gw->submit = G.submit;
			}
			return gw;
		}
	}
	return NULL;
}

static GpuWritten *record_gpu_written(uint64_t address, size_t size, GLuint buffer, size_t offset, uint64_t generation, bool in_ring) {
	BufHash rh = buf_hash((const void *)(uintptr_t)address, size);
	// If any existing entry overlaps, flush or replace it.
	GpuWritten *slot = NULL;
	uint64_t end = address + size;
	for (unsigned i = 0; i < GPU_WRITTEN_MAX; i++) {
		GpuWritten *gw = &gpu_written[i];
		if (!gw->valid) {
			if (!slot) slot = gw;
			continue;
		}
		if (gw->address == address && gw->size == size) {
			forget_gpu_written(gw);
			slot = gw;
			break;
		}
		if (address < gw->address + gw->size && gw->address < end) {
			// Overlapping different range: flush old entry first if not fully covered
			if (!(address <= gw->address && end >= gw->address + gw->size)) {
				wait_gpu_written(gw, __LINE__);
				gpu_written_readback_entry(gw);
			}
			forget_gpu_written(gw);
			if (!slot) slot = gw;
		}
	}
	if (!slot) {
		// Table full: flush oldest slot 0
		wait_gpu_written(&gpu_written[0], __LINE__);
		gpu_written_readback_entry(&gpu_written[0]);
		forget_gpu_written(&gpu_written[0]);
		slot = &gpu_written[0];
	}
	*slot = (GpuWritten){address, size, buffer, offset, generation, G.submit, rh, in_ring, true, gl.FenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0), false, 0};
	gpu_written_count++;
	return slot;
}

// The game copies what a shader wrote into memory of its own, to read it there some frames later, and does so
// every frame. Nothing is waited for: the destination becomes an entry for the same bytes, and they reach the
// game's memory once the GPU has written them (settle_gpu_written). Until then a command that reads the
// destination waits as for any entry, and one that writes it lets go of the copy.
static bool copy_gpu_written_later(uint64_t from, uint64_t to, size_t size) {
	const GpuWritten *gw = size ? find_gpu_written_covering(from, size) : NULL;
	if (!gw || (to < gw->address + gw->size && gw->address < to + size)) return false;
	GpuWritten *copy = record_gpu_written(to, size, gw->buffer, gw->offset + (size_t)(from - gw->address), gw->generation, gw->in_ring);
	copy->awaited = true;
	copy->asked = G.submit;
	gpu_written_awaited++;
	return true;
}

// The copies the game asked for whose bytes the GPU has written by now reach its memory. With `due`, those of
// earlier submissions are waited for: a shader is about to write where their bytes are.
static void settle_gpu_written(bool due) {
	if (!gpu_written_awaited) return;
	for (unsigned i = 0; i < GPU_WRITTEN_MAX; i++) {
		GpuWritten *gw = &gpu_written[i];
		if (!gw->valid || !gw->awaited) continue;
		GLenum state = gw->done ? gl.ClientWaitSync(gw->done, 0, 0) : GL_WAIT_FAILED;
		if (state == GL_TIMEOUT_EXPIRED && (!due || gw->asked == G.submit)) continue;
		if (state != GL_ALREADY_SIGNALED && state != GL_CONDITION_SATISFIED) wait_gpu_written(gw, __LINE__);
		BufHash h = buf_hash((const void *)(uintptr_t)gw->address, gw->size);
		if (h.h0 == gw->ram_hash.h0 && h.h1 == gw->ram_hash.h1) gpu_written_readback_entry(gw); // else the game has written there since
		forget_gpu_written(gw);
	}
}

static void ring_ensure(Ring *ring, size_t need) {
	if (need > ring->size / 2) need = ring->size / 2;
	if (ring->at + need <= ring->size) return;
	if (!ring_can_fence()) {
		double began = profile_begin();
		gl.Finish();
		profile_waited(began, __LINE__);
	}
	if (ring == &storage_ring && gpu_written_count) flush_gpu_written_ring();
	ring->generation++;
	ring->at = 0;
	if (ring_can_fence()) ring_acquire_range(ring, 0, need);
}

// Room for `size` bytes at a multiple of `align`; returns the offset.
static size_t ring_take(Ring *ring, size_t size, size_t align) {
	size_t at = (ring->at + align - 1) & ~(align - 1);
	if (size > ring->size / 2) rt_die("gpu: %zu bytes for one draw do not fit a ring of %zu", size, ring->size);
	if (at + size > ring->size) {
		// A swap does not guarantee that earlier GPU reads from a persistent mapping have finished.
		if (!ring_can_fence()) {
			double began = profile_begin();
			gl.Finish();
			profile_waited(began, __LINE__);
		}
		if (ring == &storage_ring && gpu_written_count) flush_gpu_written_ring();
		ring->generation++;
		at = 0;
	}
	if (ring_can_fence()) ring_acquire_range(ring, at, at + size);
	ring->at = at + size;
	G.uploaded += size;
	if (prof.mode) {
		int which = ring->target == GL_ARRAY_BUFFER ? 0 : ring->target == GL_UNIFORM_BUFFER ? 1 : 2;
		prof.bytes[which] += size;
		prof.takes[which]++;
	}
	return at;
}

// Uploads the game does again reuse the cached copy: within a submission O(1), across submissions verified by content hash.
typedef struct {
	uint64_t address, size, offset, submit, generation, padded, epoch;
	BufHash hash;
	bool has_hash;
} Upload;
enum { UPLOADS = 1024 };
static Upload vertex_uploads[UPLOADS], uniform_uploads[UPLOADS], storage_uploads[UPLOADS];
static uint64_t upload_used[3][UPLOADS / 64];
static uint64_t upload_epoch = 1;

static size_t upload(Ring *ring, Upload *cache, uint64_t address, size_t size, size_t padded, size_t align) {
	unsigned idx = (unsigned)((address ^ address >> 9 ^ size * 0x9e3779b1u) % UPLOADS);
	int cid = cache == vertex_uploads ? 0 : cache == uniform_uploads ? 1 : 2;
	Upload *slot = &cache[idx];
	if (slot->epoch == upload_epoch && slot->generation == ring->generation && slot->address == address &&
		slot->size == size && slot->padded >= padded && !(slot->offset & (align - 1))) {
		if (slot->submit == G.submit) {
			ring_touch_range(ring, slot->offset, slot->offset + slot->padded);
			return slot->offset;
		}
		BufHash h = buf_hash((const void *)(uintptr_t)address, size);
		if (slot->has_hash && slot->hash.h0 == h.h0 && slot->hash.h1 == h.h1) {
			slot->submit = G.submit;
			ring_touch_range(ring, slot->offset, slot->offset + slot->padded);
			return slot->offset;
		}
		size_t at = ring_take(ring, padded, align);
		memcpy(ring->map + at, (const void *)(uintptr_t)address, size);
		if (padded > size) memset(ring->map + at + size, 0, padded - size);
		*slot = (Upload){address, size, at, G.submit, ring->generation, padded, upload_epoch, h, true};
		upload_used[cid][idx / 64] |= UINT64_C(1) << (idx % 64);
		return at;
	}
	BufHash h = G.active ? buf_hash((const void *)(uintptr_t)address, size) : (BufHash){0, 0};
	size_t at = ring_take(ring, padded, align);
	memcpy(ring->map + at, (const void *)(uintptr_t)address, size);
	if (padded > size) memset(ring->map + at + size, 0, padded - size);
	*slot = (Upload){address, size, at, G.submit, ring->generation, padded, upload_epoch, h, G.active};
	upload_used[cid][idx / 64] |= UINT64_C(1) << (idx % 64);
	return at;
}

// --- static GL buffer cache (for >=4KB vertex/index buffers & oversized draws) ---
typedef struct {
	uint64_t address;
	size_t size;
	GLuint buffer;
	uint64_t submit, epoch, used;
	BufHash hash;
} StaticBuf;
enum { STATIC_BUFS = 512, STATIC_BUF_THRESHOLD = 4096 };
static StaticBuf static_bufs[STATIC_BUFS];
static uint64_t static_buf_used[STATIC_BUFS / 64];
static size_t static_buf_bytes;
static uint64_t static_buf_clock;

static void static_buf_evict_one(void) {
	StaticBuf *oldest = NULL;
	for (unsigned i = 0; i < STATIC_BUFS; i++) {
		if (!static_bufs[i].buffer) continue;
		if (!oldest || static_bufs[i].used < oldest->used) oldest = &static_bufs[i];
	}
	if (!oldest) return;
	if (GL.vbo == oldest->buffer) GL.vbo = ~0u;
	if (GL.ebo == oldest->buffer) GL.ebo = ~0u;
	for (unsigned b = 0; b < UBO_BIND_SLOTS; b++)
		if (GL.ubo[b].buffer == oldest->buffer) GL.ubo[b].buffer = ~0u;
	for (unsigned b = 0; b < SSBO_BIND_SLOTS; b++)
		if (GL.ssbo[b].buffer == oldest->buffer) GL.ssbo[b].buffer = ~0u;
	for (unsigned n = 0; n < ATTRIBS; n++)
		if (GL.attribs[n].valid && GL.attribs[n].buffer == oldest->buffer) GL.attribs[n].valid = false;
	gl.DeleteBuffers(1, &oldest->buffer);
	static_buf_bytes -= oldest->size;
	unsigned idx = (unsigned)(oldest - static_bufs);
	static_buf_used[idx / 64] &= ~(UINT64_C(1) << (idx % 64));
	*oldest = (StaticBuf){0};
}

static void static_buf_clear_all(void) {
	for (unsigned i = 0; i < STATIC_BUFS; i++) {
		if (static_bufs[i].buffer) gl.DeleteBuffers(1, &static_bufs[i].buffer);
		static_bufs[i] = (StaticBuf){0};
	}
	memset(static_buf_used, 0, sizeof static_buf_used);
	static_buf_bytes = 0;
}

static GLuint static_buf_get(GLenum target, uint64_t address, size_t size, const BufHash *prehash) {
	uint64_t hkey = (address ^ (address >> 11) ^ size * 0x9e3779b1u);
	unsigned start = (unsigned)(hkey % STATIC_BUFS);
	StaticBuf *empty = NULL;
	for (unsigned p = 0; p < 16; p++) {
		StaticBuf *e = &static_bufs[(start + p) % STATIC_BUFS];
		if (!e->buffer) {
			if (!empty) empty = e;
			continue;
		}
		if (e->address == address && e->size == size) {
			e->used = ++static_buf_clock;
			if (e->epoch == upload_epoch && e->submit == G.submit) return e->buffer;
			BufHash h = prehash ? *prehash : buf_hash((const void *)(uintptr_t)address, size);
			if (e->epoch == upload_epoch && e->hash.h0 == h.h0 && e->hash.h1 == h.h1) {
				e->submit = G.submit;
				return e->buffer;
			}
			// Content changed: orphan and re-upload.
			if (target == GL_ARRAY_BUFFER) gl_bind_vbo(e->buffer);
			else if (target == GL_ELEMENT_ARRAY_BUFFER) gl_bind_ebo(e->buffer);
			else gl.BindBuffer(target, e->buffer);
			gl.BufferData(target, (GLsizeiptr)size, (const void *)(uintptr_t)address, GL_DYNAMIC_DRAW);
			e->hash = h;
			e->submit = G.submit;
			e->epoch = upload_epoch;
			{
				unsigned idx = (unsigned)(e - static_bufs);
				static_buf_used[idx / 64] |= UINT64_C(1) << (idx % 64);
			}
			G.uploaded += size;
			if (prof.mode) {
				int which = target == GL_UNIFORM_BUFFER ? 1 : 0;
				prof.bytes[which] += size;
				prof.takes[which]++;
			}
			return e->buffer;
		}
	}
	while (static_buf_bytes + size > (48u << 20) && static_buf_bytes > 0) static_buf_evict_one();
	if (!empty) {
		static_buf_evict_one();
		for (unsigned i = 0; i < STATIC_BUFS; i++)
			if (!static_bufs[i].buffer) {
				empty = &static_bufs[i];
				break;
			}
	}
	BufHash h = prehash ? *prehash : buf_hash((const void *)(uintptr_t)address, size);
	gl.GenBuffers(1, &empty->buffer);
	if (target == GL_ARRAY_BUFFER) gl_bind_vbo(empty->buffer);
	else if (target == GL_ELEMENT_ARRAY_BUFFER) gl_bind_ebo(empty->buffer);
	else gl.BindBuffer(target, empty->buffer);
	gl.BufferData(target, (GLsizeiptr)size, (const void *)(uintptr_t)address, GL_STATIC_DRAW);
	empty->address = address;
	empty->size = size;
	empty->submit = G.submit;
	empty->epoch = upload_epoch;
	empty->used = ++static_buf_clock;
	empty->hash = h;
	{
		unsigned idx = (unsigned)(empty - static_bufs);
		static_buf_used[idx / 64] |= UINT64_C(1) << (idx % 64);
	}
	static_buf_bytes += size;
	G.uploaded += size;
	if (prof.mode) {
		int which = target == GL_UNIFORM_BUFFER ? 1 : 0;
		prof.bytes[which] += size;
		prof.takes[which]++;
	}
	return empty->buffer;
}

// --- index min/max cache ---
typedef struct {
	uint64_t address;
	uint32_t count;
	uint8_t index_type;
	uint32_t min, max;
	uint64_t submit, epoch;
	BufHash hash;
} IndexMinMax;
enum { INDEX_CACHE = 512 };
static IndexMinMax index_cache[INDEX_CACHE];
static uint64_t index_cache_used[INDEX_CACHE / 64];

static void index_minmax_scan(const uint8_t *indices, unsigned count, unsigned bytes, unsigned *out_min, unsigned *out_max) {
	unsigned mn0 = ~0u, mx0 = 0, mn1 = ~0u, mx1 = 0, mn2 = ~0u, mx2 = 0, mn3 = ~0u, mx3 = 0;
	unsigned i = 0;
	if (bytes == 2) {
		const uint16_t *p = (const uint16_t *)(const void *)indices;
		for (; i + 4 <= count; i += 4) {
			unsigned a = p[i], b = p[i + 1], c = p[i + 2], d = p[i + 3];
			if (a < mn0) mn0 = a;
			if (a > mx0) mx0 = a;
			if (b < mn1) mn1 = b;
			if (b > mx1) mx1 = b;
			if (c < mn2) mn2 = c;
			if (c > mx2) mx2 = c;
			if (d < mn3) mn3 = d;
			if (d > mx3) mx3 = d;
		}
		for (; i < count; i++) {
			unsigned a = p[i];
			if (a < mn0) mn0 = a;
			if (a > mx0) mx0 = a;
		}
	} else if (bytes == 4) {
		const uint32_t *p = (const uint32_t *)(const void *)indices;
		for (; i + 4 <= count; i += 4) {
			unsigned a = p[i], b = p[i + 1], c = p[i + 2], d = p[i + 3];
			if (a < mn0) mn0 = a;
			if (a > mx0) mx0 = a;
			if (b < mn1) mn1 = b;
			if (b > mx1) mx1 = b;
			if (c < mn2) mn2 = c;
			if (c > mx2) mx2 = c;
			if (d < mn3) mn3 = d;
			if (d > mx3) mx3 = d;
		}
		for (; i < count; i++) {
			unsigned a = p[i];
			if (a < mn0) mn0 = a;
			if (a > mx0) mx0 = a;
		}
	} else {
		for (; i < count; i++) {
			unsigned a = indices[i];
			if (a < mn0) mn0 = a;
			if (a > mx0) mx0 = a;
		}
	}
	if (mn1 < mn0) mn0 = mn1;
	if (mn2 < mn0) mn0 = mn2;
	if (mn3 < mn0) mn0 = mn3;
	if (mx1 > mx0) mx0 = mx1;
	if (mx2 > mx0) mx0 = mx2;
	if (mx3 > mx0) mx0 = mx3;
	*out_min = mn0;
	*out_max = mx0;
}

static bool index_minmax_get(uint64_t address, unsigned count, unsigned index_type, unsigned bytes, unsigned *out_min, unsigned *out_max, BufHash *out_hash) {
	size_t byte_size = (size_t)count * bytes;
	unsigned slot_idx = (unsigned)((address ^ (address >> 9) ^ (uint64_t)count * 0x9e3779b1u ^ index_type) % INDEX_CACHE);
	IndexMinMax *slot = &index_cache[slot_idx];
	if (slot->epoch == upload_epoch && slot->address == address && slot->count == count && slot->index_type == index_type) {
		if (slot->submit == G.submit) {
			*out_min = slot->min;
			*out_max = slot->max;
			*out_hash = slot->hash;
			return true;
		}
		BufHash h = buf_hash((const void *)(uintptr_t)address, byte_size);
		if (slot->hash.h0 == h.h0 && slot->hash.h1 == h.h1) {
			slot->submit = G.submit;
			*out_min = slot->min;
			*out_max = slot->max;
			*out_hash = h;
			return true;
		}
		index_minmax_scan((const uint8_t *)(uintptr_t)address, count, bytes, out_min, out_max);
		*slot = (IndexMinMax){address, count, (uint8_t)index_type, *out_min, *out_max, G.submit, upload_epoch, h};
		index_cache_used[slot_idx / 64] |= UINT64_C(1) << (slot_idx % 64);
		*out_hash = h;
		return true;
	}
	BufHash h = buf_hash((const void *)(uintptr_t)address, byte_size);
	index_minmax_scan((const uint8_t *)(uintptr_t)address, count, bytes, out_min, out_max);
	*slot = (IndexMinMax){address, count, (uint8_t)index_type, *out_min, *out_max, G.submit, upload_epoch, h};
	index_cache_used[slot_idx / 64] |= UINT64_C(1) << (slot_idx % 64);
	*out_hash = h;
	return true;
}

// --- shaders ---

enum { KIND_2D, KIND_3D, KIND_CUBE, KIND_2D_ARRAY, KIND_CUBE_ARRAY, KIND_2D_SHADOW, KIND_2D_ARRAY_SHADOW, KIND_CUBE_SHADOW, KIND_2D_MS, KIND_1D, KINDS };
static const struct {
	const char *name, *sampler;
	GLenum target;
} kinds[KINDS] = {
	{"2d", "sampler2D", GL_TEXTURE_2D}, {"3d", "sampler3D", GL_TEXTURE_3D}, {"cube", "samplerCube", GL_TEXTURE_CUBE_MAP},
	{"2darray", "sampler2DArray", GL_TEXTURE_2D_ARRAY}, {"cubearray", "samplerCubeArray", GL_TEXTURE_CUBE_MAP_ARRAY},
	{"2dshadow", "sampler2DShadow", GL_TEXTURE_2D}, {"2darrayshadow", "sampler2DArrayShadow", GL_TEXTURE_2D_ARRAY},
	{"cubeshadow", "samplerCubeShadow", GL_TEXTURE_CUBE_MAP}, {"2dms", "sampler2DMS", GL_TEXTURE_2D_MULTISAMPLE},
	{"1d", "sampler2D", GL_TEXTURE_2D},  // OpenGL ES has no 1D textures: they are 2D ones of one row
};

enum { SHADER_TEXTURES = 32, SHADER_UNIFORMS = 14, SHADER_STORAGE = 8, SHADER_IMAGES = 4 };
// Four bits for each texture of a stage (a TYPE_ and TEXTURE_IS_BUFFER), sixteen textures to a word.
enum { TYPE_WORDS = SHADER_TEXTURES / 16 };
static inline unsigned texture_type(const uint64_t *types, int i) { return types[i / 16] >> 4 * (i % 16) & 15; }
typedef struct {
	char name[40];
	int kind, texture, sampler, spill; // -1: sampler, 0..4: image, 16: buffer as SSBO
	bool mip_count;
} TextureUse;
typedef struct {
	int index;
	size_t bytes;
	bool rg_split;
} UniformUse;
typedef struct {
	unsigned offset, base, binding;
	bool written, vertex_texture;
} StorageUse;
typedef struct {
	char name[40];
	int dimensions, slot;
} ImageUse;

typedef struct {
	uint64_t id;
	bool missing, saved;
	GLenum type;
	char prefix[3];
	char *text;
	size_t head; // bytes of `text` up to the end of the #version line; defines go in after them
	TextureUse textures[SHADER_TEXTURES];
	UniformUse uniforms[SHADER_UNIFORMS];
	StorageUse storage[SHADER_STORAGE];
	ImageUse images[SHADER_IMAGES];
	int texture_count, uniform_count, storage_count, image_count;
	unsigned local[3]; // compute: threads of a work group
	uint32_t inputs, flat, outputs, attributes; // a bit for each generic attribute
	uint32_t targets;							// a bit for each render target written
	bool discards;								// a fragment shader that can leave a texel as it was
	bool uses_vertex_id;						// a vertex shader that reads gl_VertexID
} Shader;

enum { SHADERS = 4096 };
static Shader shaders[SHADERS];

static void parse_meta(Shader *s, const char *line) {
	char word[40], name[40], kind[24];
	int a, b;
	unsigned x, y, z;
	if (sscanf(line, "//! stage %39s", word) == 1) {
		s->type = !strcmp(word, "vertex") ? GL_VERTEX_SHADER : !strcmp(word, "fragment") ? GL_FRAGMENT_SHADER : !strcmp(word, "compute") ? GL_COMPUTE_SHADER : 0;
		strcpy(s->prefix, s->type == GL_VERTEX_SHADER ? "vs" : s->type == GL_FRAGMENT_SHADER ? "fs" : "cs");
	} else if (sscanf(line, "//! ubo %d %d", &a, &b) == 2 || sscanf(line, "//! rgubo %d %d", &a, &b) == 2) {
		if (s->uniform_count == SHADER_UNIFORMS) rt_die("gpu: shader %016llx uses more than %d uniform blocks", (unsigned long long)s->id, SHADER_UNIFORMS);
		bool split = !strncmp(line, "//! rgubo ", 10);
		if (split && (a < 0 || a >= SHADER_UNIFORMS || b != 65536)) rt_die("gpu: invalid RG uniform range");
		s->uniforms[s->uniform_count++] = (UniformUse){a, (size_t)b, split};
	} else if (sscanf(line, "//! tex %39s %23s %d %d", name, kind, &a, &b) == 4) {
		if (s->texture_count == SHADER_TEXTURES) rt_die("gpu: shader %016llx samples more than %d textures", (unsigned long long)s->id, SHADER_TEXTURES);
		int k = 0;
		while (k < KINDS && strcmp(kinds[k].name, kind)) k++;
		if (k == KINDS) rt_die("gpu: shader %016llx: texture kind %s", (unsigned long long)s->id, kind);
		TextureUse *use = &s->textures[s->texture_count++];
		*use = (TextureUse){.kind = k, .texture = a, .sampler = b, .spill = -1};
		strcpy(use->name, name);
	} else if (sscanf(line, "//! spill %39s %d", name, &a) == 2) {
		if (s->type != GL_FRAGMENT_SHADER || (a != 16 && (a < 0 || a > 4))) rt_die("gpu: invalid spill binding %d", a);
		TextureUse *use = NULL;
		for (int i = 0; i < s->texture_count; i++) {
			if (s->textures[i].spill == a) rt_die("gpu: duplicate spill binding %d", a);
			if (!strcmp(s->textures[i].name, name)) use = &s->textures[i];
		}
		if (!use || use->spill != -1) rt_die("gpu: invalid spill texture %s", name);
		use->spill = a;
	} else if ((a = sscanf(line, "//! ssbo %39s %i %i %u %39s", name, (int *)&x, (int *)&y, &z, word)) >= 4) {
		if (s->storage_count == SHADER_STORAGE) rt_die("gpu: shader %016llx uses more than %d storage buffers", (unsigned long long)s->id, SHADER_STORAGE);
		s->storage[s->storage_count++] = (StorageUse){x, y, z, a == 5 && !strcmp(word, "written"), false};
	} else if (sscanf(line, "//! rgtex %39s %i %i %u", name, (int *)&x, (int *)&y, &z) == 4) {
		if (s->type != GL_VERTEX_SHADER || z >= 2 || s->storage_count >= SHADER_STORAGE) rt_die("gpu: invalid vertex texture slot");
		s->storage[s->storage_count++] = (StorageUse){x, y, z, false, true};
	} else if (sscanf(line, "//! image %39s %dd %d", name, &a, &b) == 3) {
		if (s->image_count == SHADER_IMAGES) rt_die("gpu: shader %016llx uses more than %d images", (unsigned long long)s->id, SHADER_IMAGES);
		ImageUse *use = &s->images[s->image_count++];
		*use = (ImageUse){.dimensions = a, .slot = b};
		strcpy(use->name, name);
	} else if (sscanf(line, "//! local %u %u %u", &x, &y, &z) == 3) s->local[0] = x, s->local[1] = y, s->local[2] = z;
	else if (sscanf(line, "//! in %d %39s", &a, word) == 2 && a >= 0 && a < 32) {
		s->inputs |= 1u << a;
		if (!strcmp(word, "flat")) s->flat |= 1u << a;
	} else if (sscanf(line, "//! out %d", &a) == 1 && a >= 0 && a < 32) s->outputs |= 1u << a;
	else if (sscanf(line, "//! attr %d", &a) == 1 && a >= 0 && a < 32) s->attributes |= 1u << a;
	else if (sscanf(line, "//! target %d", &a) == 1 && a >= 0 && a < TARGETS) s->targets |= 1u << a;
}

static Shader *shader(uint64_t id) {
	Shader *s = &shaders[id % SHADERS];
	for (unsigned probes = 0; s->id != id; probes++) {
		if (s->id == 0) break;
		if (probes == SHADERS) rt_die("gpu: more than %d shaders", SHADERS);
		s = s + 1 == shaders + SHADERS ? shaders : s + 1;
	}
	if (s->id == id) return s;
	bool lprof = gpu_load_prof_enabled();
	uint64_t t_sh = lprof ? gpu_now_us() : 0;
	*s = (Shader){.id = id};
	char path[1200];
	snprintf(path, sizeof path, "%s/%016llx.glsl", G.shader_dir, (unsigned long long)id);
	FILE *file = fopen(path, "rbe");
	if (!file) {
		s->missing = true;
		G.untranslated++;
		if (lprof) {
			gpu_load_prof.shader_load_cnt++;
			gpu_load_prof.shader_load_us += gpu_now_us() - t_sh;
		}
		// Said once for each: what such a shader draws is left out, and the picture is wrong from here on.
		fprintf(stderr, "gpu: no translation of shader %016llx\n", (unsigned long long)id);
		return s;
	}
	fseek(file, 0, SEEK_END);
	long size = ftell(file);
	rewind(file);
	s->text = malloc((size_t)size + 1);
	if (!s->text || fread(s->text, 1, (size_t)size, file) != (size_t)size) rt_die("gpu: cannot read %s", path);
	s->text[size] = 0;
	fclose(file);
	const char *version = strstr(s->text, "#version");
	const char *end = version ? strchr(version, '\n') : NULL;
	if (!end) rt_die("gpu: %s has no #version line", path);
	s->head = (size_t)(end + 1 - s->text);
	for (const char *line = s->text; line < version; line = strchr(line, '\n') + 1) parse_meta(s, line);
	// Mali requires #version on line one, even when earlier lines are comments.
	s->head = (size_t)(end + 1 - version);
	memmove(s->text, version, strlen(version) + 1);
	if (!s->type) rt_die("gpu: %s does not say which stage it is", path);
	s->discards = strstr(s->text, "discard") != NULL;
	s->uses_vertex_id = strstr(s->text, "gl_VertexID") != NULL;
	if (strstr(s->text, "mipcount_")) {
		for (int i = 0; i < s->texture_count; i++) {
			char uniform[64];
			snprintf(uniform, sizeof uniform, "mipcount_%s;", s->textures[i].name);
			s->textures[i].mip_count = strstr(s->text, uniform) != NULL;
		}
	}
	if (lprof) {
		gpu_load_prof.shader_load_cnt++;
		gpu_load_prof.shader_load_us += gpu_now_us() - t_sh;
	}
	return s;
}

// --- programs ---

enum { TYPE_FLOAT, TYPE_INT, TYPE_UINT, TEXTURE_IS_BUFFER = 4 };

typedef struct {
	uint64_t vertex, fragment;
	uint32_t attribute_types, target_types; // two bits each
	uint64_t texture_types[2][TYPE_WORDS];
	GLuint program;
	GLint mipcount_loc[2][SHADER_TEXTURES];
	bool broken, used;
	Shader *stage[2];
} Pipeline;

enum { PIPELINES = 4096 };
static Pipeline pipelines[PIPELINES];
static GLuint current_program;

// Program binary cache function pointers (resolved via gl / glctx_lookup in gpu_start, without touching gl.h)
static void (*pb_GetProgramBinary)(GLuint, GLsizei, GLsizei *, GLenum *, void *);
static void (*pb_ProgramBinary)(GLuint, GLenum, const void *, GLsizei);
static void (*pb_ProgramParameteri)(GLuint, GLenum, GLint);

typedef struct {
	uint32_t magic;
	uint32_t format;
	uint32_t length;
	uint32_t reserved;
} ProgBinHeader;

enum { PROGBIN_MAGIC = 0x5042494eu };

static void prog_cache_path(char *out, size_t out_size, char kind, uint64_t h0, uint64_t h1) {
	snprintf(out, out_size, "%s/%c_%016llx_%016llx.bin", G.cache_dir, kind, (unsigned long long)h0, (unsigned long long)h1);
}

// A kept program is named after the translated text too: a shader translated again is another program.
static uint64_t text_hash(const Shader *s) {
	return nvn_fnv1a(NVN_FNV_SEED, (const uint8_t *)s->text, strlen(s->text));
}

static GLuint prog_cache_load(char kind, uint64_t h0, uint64_t h1) {
	if (!G.use_program_cache || !pb_ProgramBinary) return 0;
	bool lprof = gpu_load_prof_enabled();
	uint64_t t0 = lprof ? gpu_now_us() : 0;
	char path[1200];
	prog_cache_path(path, sizeof path, kind, h0, h1);
	FILE *f = fopen(path, "rbe");
	if (!f) {
		if (lprof) gpu_load_prof.scache_misses++;
		return 0;
	}
	ProgBinHeader hdr;
	if (fread(&hdr, sizeof hdr, 1, f) != 1 || hdr.magic != PROGBIN_MAGIC || hdr.length == 0 || hdr.length > (32u << 20)) {
		fclose(f);
		if (lprof) gpu_load_prof.scache_misses++;
		return 0;
	}
	void *buf = malloc(hdr.length);
	if (!buf || fread(buf, 1, hdr.length, f) != hdr.length) {
		free(buf);
		fclose(f);
		if (lprof) gpu_load_prof.scache_misses++;
		return 0;
	}
	fclose(f);
	GLuint program = gl.CreateProgram();
	pb_ProgramBinary(program, (GLenum)hdr.format, buf, (GLsizei)hdr.length);
	free(buf);
	GLint ok = 0;
	gl.GetProgramiv(program, GL_LINK_STATUS, &ok);
	if (ok) {
		if (lprof) {
			gpu_load_prof.scache_hits++;
			gpu_load_prof.shader_load_us += gpu_now_us() - t0;
		}
		return program;
	}
	gl.DeleteProgram(program);
	while (gl.GetError() != GL_NO_ERROR) {}
	if (lprof) gpu_load_prof.scache_misses++;
	return 0;
}

static void prog_cache_save(char kind, uint64_t h0, uint64_t h1, GLuint program) {
	if (!G.use_program_cache || !pb_GetProgramBinary) return;
	GLint len = 0;
	gl.GetProgramiv(program, GL_PROGRAM_BINARY_LENGTH, &len);
	if (len <= 0 || len > (GLint)(32u << 20)) return;
	void *buf = malloc((size_t)len);
	if (!buf) return;
	GLsizei got = 0;
	GLenum fmt = 0;
	pb_GetProgramBinary(program, len, &got, &fmt, buf);
	if (got <= 0 || got > len) {
		free(buf);
		return;
	}
	char path[1200], tmp[1240];
	prog_cache_path(path, sizeof path, kind, h0, h1);
	snprintf(tmp, sizeof tmp, "%s.tmp", path);
	FILE *f = fopen(tmp, "wbe");
	if (f) {
		ProgBinHeader hdr = {PROGBIN_MAGIC, (uint32_t)fmt, (uint32_t)got, 0};
		bool ok = fwrite(&hdr, sizeof hdr, 1, f) == 1 && fwrite(buf, 1, (size_t)got, f) == (size_t)got;
		if (fclose(f) == 0 && ok) rename(tmp, path);
		else remove(tmp);
	}
	free(buf);
}

typedef struct {
	char *text;
	size_t size, room;
} Text;

static void text_add(Text *t, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void text_add(Text *t, const char *fmt, ...) {
	for (;;) {
		va_list args;
		va_start(args, fmt);
		int n = vsnprintf(t->text + t->size, t->room - t->size, fmt, args);
		va_end(args);
		if (t->size + (size_t)n < t->room) {
			t->size += (size_t)n;
			return;
		}
		t->room = (t->room + (size_t)n) * 2 + 256;
		t->text = realloc(t->text, t->room);
		if (!t->text) rt_die("gpu: out of memory for shader defines");
	}
}

static bool shader_clip;

static GLuint compile(const Shader *s, const char *defines) {
	bool lprof = gpu_load_prof_enabled();
	uint64_t t0 = lprof ? gpu_now_us() : 0;
	GLuint name = gl.CreateShader(s->type);
	bool adjust = shader_clip && s->type == GL_VERTEX_SHADER;
	const char *parts[] = {s->text, defines, adjust ? "\n#define main guest_main\n" : "", s->text + s->head,
		adjust ? "\n#undef main\nvoid main(){guest_main();gl_Position.y=-gl_Position.y;gl_Position.z=2.0*gl_Position.z-gl_Position.w;}\n" : ""};
	GLint sizes[] = {(GLint)s->head, -1, -1, -1, -1};
	gl.ShaderSource(name, 5, parts, sizes);
	gl.CompileShader(name);
	GLint ok = 0;
	gl.GetShaderiv(name, GL_COMPILE_STATUS, &ok);
	if (lprof) gpu_load_prof.compile_us += gpu_now_us() - t0;
	if (ok) return name;
	char log[2048];
	gl.GetShaderInfoLog(name, sizeof log, NULL, log);
	fprintf(stderr, "gpu: shader %016llx does not compile:\n%s\ndefines:\n%s", (unsigned long long)s->id, log, defines);
	gl.DeleteShader(name);
	return 0;
}

// What the shader's defaults (a sampler of floats, of the kind's own target) get wrong for the textures bound.
static void texture_defines(Text *t, const Shader *s, const uint64_t *types) {
	for (int i = 0; i < s->texture_count; i++) {
		if (s->textures[i].spill >= 0) continue;
		unsigned type = texture_type(types, i) & 3;
		bool buffer = texture_type(types, i) & TEXTURE_IS_BUFFER;
		if (type == TYPE_FLOAT && !buffer) continue;
		const char *name = s->textures[i].name, *prefix = type == TYPE_INT ? "i" : type == TYPE_UINT ? "u" : "";
		text_add(t, "#define ST_%s %s%s\n#define TW_%s(v) %s(v)\n", name, prefix, buffer ? "samplerBuffer" : kinds[s->textures[i].kind].sampler, name,
				 type == TYPE_FLOAT ? "floatBitsToUint" : "uvec4");
		// Only a 1D texture is fetched through TF_: a row of a 2D texture, or a buffer's elements.
		if (buffer) text_add(t, "#define TF_%s(i, lod) texelFetch(%s, i)\n", name, name);
		else if (kinds[s->textures[i].kind].target == GL_TEXTURE_2D) text_add(t, "#define TF_%s(i, lod) texelFetch(%s, ivec2(i, 0), lod)\n", name, name);
	}
}

static void build(Pipeline *p) {
	double compile_began = G.compile_log ? profile_now() : 0;
	Shader *v = p->stage[0], *f = p->stage[1];
	Text vd = {0}, fd = {0};
	// A depth pre-pass and the pass after it draw the same geometry with the same vertex shader, linked with
	// different fragment shaders, and test for equal depth: the position has to come out the same bits in both.
	text_add(&vd, "%s", "invariant gl_Position;\n");
	text_add(&fd, "%s", "");
	for (int n = 0; n < ATTRIBS; n++) {
		unsigned type = p->attribute_types >> 2 * n & 3;
		if (type != TYPE_FLOAT && v->attributes >> n & 1)
			text_add(&vd, "#define AT%d %cvec4\n#define AU%d(v) uint(v)\n", n, type == TYPE_INT ? 'i' : 'u', n);
	}
	Text decl = {0}, init = {0};
	text_add(&decl, "%s", "");
	text_add(&init, "%s", "");
	for (int n = 0; n < 32; n++) {
		bool flat = f->flat >> n & 1;
		if (!(f->inputs >> n & 1)) continue;
		if (v->outputs >> n & 1) {
			if (flat) text_add(&vd, "#define VQ%d flat\n#define VT%d uvec4\n#define VW%d(u) (u)\n", n, n, n);
		} else {
			// The fragment shader reads what the vertex shader does not write: the attribute's default.
			text_add(&decl, " layout(location=%d) %s v_attr%d;", n, flat ? "flat out uvec4" : "out vec4", n);
			text_add(&init, flat ? " v_attr%d=uvec4(0u,0u,0u,0x3f800000u);" : " v_attr%d=vec4(0.0,0.0,0.0,1.0);", n);
		}
	}
	if (decl.size) text_add(&vd, "#define VS_EXTRA_DECL%s\n#define VS_EXTRA_INIT%s\n", decl.text, init.text);
	for (int k = 0; k < TARGETS; k++) {
		unsigned type = p->target_types >> 2 * k & 3;
		if (type == TYPE_UINT) text_add(&fd, "#define OT%d uvec4\n#define OW%d(u) (u)\n", k, k);
		if (type == TYPE_INT) text_add(&fd, "#define OT%d ivec4\n#define OW%d(u) ivec4(u)\n", k, k);
	}
	texture_defines(&vd, v, p->texture_types[0]);
	texture_defines(&fd, f, p->texture_types[1]);
	p->broken = true;
	GLuint program = 0;
	uint64_t ch0 = 0, ch1 = 0;
	if (G.use_program_cache) {
		BufHash vh = shader_cache_hash(vd.text, vd.size), fh = shader_cache_hash(fd.text, fd.size);
		ch0 = G.cache_driver_hash ^ (v->id * 0x9e3779b97f4a7c15ull) ^ vh.h0 ^ (fh.h1 * 31) ^ text_hash(v);
		ch1 = (f->id * 0xc2b2ae3d27d4eb4full) ^ fh.h0 ^ (vh.h1 * 131) ^ text_hash(f) * 0x100000001b3ull;
		program = prog_cache_load('g', ch0, ch1);
	}
	if (!program) {
		GLuint vs = compile(v, vd.text), fs = vs ? compile(f, fd.text) : 0;
		if (!vs || !fs) {
			if (vs) gl.DeleteShader(vs);
			free(decl.text);
			free(init.text);
			free(vd.text);
			free(fd.text);
			return;
		}
		program = gl.CreateProgram();
		if (G.use_program_cache && pb_ProgramParameteri) pb_ProgramParameteri(program, GL_PROGRAM_BINARY_RETRIEVABLE_HINT, GL_TRUE);
		gl.AttachShader(program, vs);
		gl.AttachShader(program, fs);
		bool lprof = gpu_load_prof_enabled();
		uint64_t t_lnk = lprof ? gpu_now_us() : 0;
		gl.LinkProgram(program);
		gl.DeleteShader(vs);
		gl.DeleteShader(fs);
		GLint ok = 0;
		gl.GetProgramiv(program, GL_LINK_STATUS, &ok);
		if (lprof) gpu_load_prof.link_us += gpu_now_us() - t_lnk;
		if (!ok) {
			char log[2048];
			gl.GetProgramInfoLog(program, sizeof log, NULL, log);
			fprintf(stderr, "gpu: shaders %016llx and %016llx do not link:\n%s\n", (unsigned long long)v->id, (unsigned long long)f->id, log);
			gl.DeleteProgram(program);
			free(decl.text);
			free(init.text);
			free(vd.text);
			free(fd.text);
			return;
		}
		if (G.use_program_cache) prog_cache_save('g', ch0, ch1, program);
	}
	free(decl.text);
	free(init.text);
	free(vd.text);
	free(fd.text);
	batch_flush();
	gl.UseProgram(program);
	current_program = program;
	for (int stage = 0; stage < 2; stage++) {
		const Shader *s = p->stage[stage];
		char name[64];
		for (int i = 0; i < s->uniform_count; i++) {
			snprintf(name, sizeof name, "%s_cb%d", s->prefix, s->uniforms[i].index);
			GLuint block = gl.GetUniformBlockIndex(program, name);
			if (block != GL_INVALID_INDEX) gl.UniformBlockBinding(program, block, (GLuint)(stage * SHADER_UNIFORMS + i));
		}
		int unit = stage * SHADER_TEXTURES;
		for (int i = 0; i < s->texture_count; i++) {
			if (s->textures[i].mip_count) {
				snprintf(name, sizeof name, "mipcount_%s", s->textures[i].name);
				p->mipcount_loc[stage][i] = gl.GetUniformLocation(program, name);
			} else p->mipcount_loc[stage][i] = -1;
			if (s->textures[i].spill >= 0) continue;
			GLint location = gl.GetUniformLocation(program, s->textures[i].name);
			if (location >= 0) gl.Uniform1i(location, unit);
			unit++;
		}
	}
	p->program = program;
	p->broken = false;
	G.compiled_progs++;
	if (G.compile_log) {
		double ms = profile_now() - compile_began;
		int rtw = current_framebuffer ? current_framebuffer->width : 0;
		int rth = current_framebuffer ? current_framebuffer->height : 0;
		fprintf(stderr, "COMPILE frame=%lu vs=%016llx fs=%016llx ms=%.2f total_progs=%u rt=%dx%d\n",
				G.presented, (unsigned long long)v->id, (unsigned long long)f->id, ms, G.compiled_progs, rtw, rth);
	}
}

static Pipeline *pipeline(const Pipeline *key) {
	uint64_t hash = key->vertex * 31 + key->fragment + key->attribute_types * 0x9e3779b97f4a7c15ull + key->target_types * 131;
	for (int slot = 0; slot < 2; slot++)
		for (int w = 0; w < TYPE_WORDS; w++) hash = (hash ^ key->texture_types[slot][w]) * 0x100000001b3ull + (key->texture_types[slot][w] >> 32);
	Pipeline *p = &pipelines[hash % PIPELINES];
	for (unsigned probes = 0; p->used; probes++) {
		if (p->vertex == key->vertex && p->fragment == key->fragment && p->attribute_types == key->attribute_types &&
			p->target_types == key->target_types && !memcmp(p->texture_types, key->texture_types, sizeof key->texture_types))
			return p;
		if (probes == PIPELINES) rt_die("gpu: more than %d programs", PIPELINES);
		p = p + 1 == pipelines + PIPELINES ? pipelines : p + 1;
	}
	*p = *key;
	p->used = true;
	build(p);
	check("building a program");
	return p;
}

// --- vertex formats ---
// The game's attribute formats are its texture formats: components times {8, 16, 32} bits times {unsigned
// normalised, signed normalised, unsigned, signed, float}, in that order from 1, and from 81 the integer ones
// again as "converted to float".

typedef struct {
	GLenum type;
	uint8_t size, type_class; // TYPE_*; integers that convert to float are TYPE_FLOAT
	bool normalized, known;
} AttributeFormat;

static AttributeFormat attribute_format(int format) {
	static const GLenum unsigned_types[] = {GL_UNSIGNED_BYTE, GL_UNSIGNED_SHORT, GL_UNSIGNED_INT};
	static const GLenum signed_types[] = {GL_BYTE, GL_SHORT, GL_INT};
	AttributeFormat f = {0};
	if (format >= 1 && format <= 48) {
		int components = (format - 1) / 12, slot = (format - 1) % 12;
		f.size = (uint8_t)(components + 1);
		f.known = true;
		switch (slot) {
		case 0: f.type = GL_UNSIGNED_BYTE, f.normalized = true; break;
		case 1: f.type = GL_BYTE, f.normalized = true; break;
		case 2: f.type = GL_UNSIGNED_BYTE, f.type_class = TYPE_UINT; break;
		case 3: f.type = GL_BYTE, f.type_class = TYPE_INT; break;
		case 4: f.type = GL_HALF_FLOAT; break;
		case 5: f.type = GL_UNSIGNED_SHORT, f.normalized = true; break;
		case 6: f.type = GL_SHORT, f.normalized = true; break;
		case 7: f.type = GL_UNSIGNED_SHORT, f.type_class = TYPE_UINT; break;
		case 8: f.type = GL_SHORT, f.type_class = TYPE_INT; break;
		case 9: f.type = GL_FLOAT; break;
		case 10: f.type = GL_UNSIGNED_INT, f.type_class = TYPE_UINT; break;
		default: f.type = GL_INT, f.type_class = TYPE_INT;
		}
	} else if (format == 61) f = (AttributeFormat){GL_UNSIGNED_INT_2_10_10_10_REV, 4, TYPE_FLOAT, true, true};
	else if (format >= 81 && format <= 104) {
		int components = (format - 81) / 6, slot = (format - 81) % 6;
		f = (AttributeFormat){slot & 1 ? signed_types[slot / 2] : unsigned_types[slot / 2], (uint8_t)(components + 1), TYPE_FLOAT, false, true};
	}
	return f;
}

// --- samplers ---

typedef struct {
	const SamplerState *state;
	GLuint name;
} SamplerObject;
enum { SAMPLER_OBJECTS = 512 };
static SamplerObject sampler_objects[SAMPLER_OBJECTS];
static GLuint default_sampler;

static GLenum compare_func(unsigned func) {
	return func >= 1 && func <= 8 ? GL_NEVER + func - 1 : GL_ALWAYS;
}

static GLuint sampler_object(const SamplerState *state) {
	if (!state) return default_sampler;
	SamplerObject *o = &sampler_objects[((uintptr_t)state >> 4) % SAMPLER_OBJECTS];
	for (unsigned probes = 0; o->state != state; probes++) {
		if (!o->state) break;
		if (probes == SAMPLER_OBJECTS) rt_die("gpu: more than %d samplers", SAMPLER_OBJECTS);
		o = o + 1 == sampler_objects + SAMPLER_OBJECTS ? sampler_objects : o + 1;
	}
	if (o->state) return o->name;
	static const GLenum min[] = {GL_NEAREST, GL_LINEAR, GL_NEAREST_MIPMAP_NEAREST, GL_LINEAR_MIPMAP_NEAREST, GL_NEAREST_MIPMAP_LINEAR, GL_LINEAR_MIPMAP_LINEAR};
	static const GLenum wrap[] = {GL_CLAMP_TO_EDGE, GL_REPEAT, GL_MIRRORED_REPEAT, GL_MIRRORED_REPEAT, GL_MIRRORED_REPEAT, GL_CLAMP_TO_BORDER, GL_MIRRORED_REPEAT, GL_CLAMP_TO_EDGE};
	o->state = state;
	gl.GenSamplers(1, &o->name);
	gl.SamplerParameteri(o->name, GL_TEXTURE_MIN_FILTER, (GLint)min[state->min_filter < 6 ? state->min_filter : 1]);
	gl.SamplerParameteri(o->name, GL_TEXTURE_MAG_FILTER, state->mag_filter ? GL_LINEAR : GL_NEAREST);
	gl.SamplerParameteri(o->name, GL_TEXTURE_WRAP_S, (GLint)wrap[state->wrap[0] & 7]);
	gl.SamplerParameteri(o->name, GL_TEXTURE_WRAP_T, (GLint)wrap[state->wrap[1] & 7]);
	gl.SamplerParameteri(o->name, GL_TEXTURE_WRAP_R, (GLint)wrap[state->wrap[2] & 7]);
	gl.SamplerParameterf(o->name, GL_TEXTURE_MIN_LOD, state->lod_min);
	gl.SamplerParameterf(o->name, GL_TEXTURE_MAX_LOD, state->lod_max);
	if (state->compare_mode) {
		gl.SamplerParameteri(o->name, GL_TEXTURE_COMPARE_MODE, GL_COMPARE_REF_TO_TEXTURE);
		gl.SamplerParameteri(o->name, GL_TEXTURE_COMPARE_FUNC, (GLint)compare_func(state->compare_func));
	}
	if (state->border_kind == BORDER_FLOAT) gl.SamplerParameterfv(o->name, GL_TEXTURE_BORDER_COLOR, state->border.f);
	else gl.SamplerParameterIiv(o->name, GL_TEXTURE_BORDER_COLOR, state->border.i);
	if (G.anisotropy && state->max_anisotropy > 1) gl.SamplerParameterf(o->name, GL_TEXTURE_MAX_ANISOTROPY_EXT, state->max_anisotropy > 4 ? 4 : state->max_anisotropy);
	return o->name;
}

// --- draw state ---

static GLenum blend_factor(unsigned factor) {
	static const GLenum low[] = {GL_ZERO, GL_ZERO, GL_ONE, GL_SRC_COLOR, GL_ONE_MINUS_SRC_COLOR, GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA,
								 GL_DST_ALPHA, GL_ONE_MINUS_DST_ALPHA, GL_DST_COLOR, GL_ONE_MINUS_DST_COLOR, GL_SRC_ALPHA_SATURATE};
	if (factor < 12) return low[factor];
	switch (factor) {
	case 0x61: return GL_CONSTANT_COLOR;
	case 0x62: return GL_ONE_MINUS_CONSTANT_COLOR;
	case 0x63: return GL_CONSTANT_ALPHA;
	case 0x64: return GL_ONE_MINUS_CONSTANT_ALPHA;
	default: {
		static bool said;
		complain_once(&said, "blend factor 0x%x has no equivalent (dual source blending)", factor);
		return GL_ONE;
	}
	}
}

static GLenum blend_equation(unsigned equation) {
	static const GLenum equations[] = {GL_FUNC_ADD, GL_FUNC_ADD, GL_FUNC_SUBTRACT, GL_FUNC_REVERSE_SUBTRACT, GL_MIN, GL_MAX};
	return equations[equation < 6 ? equation : 1];
}

static GLenum stencil_op(unsigned op) {
	static const GLenum ops[] = {GL_KEEP, GL_KEEP, GL_ZERO, GL_REPLACE, GL_INCR, GL_DECR, GL_INVERT, GL_INCR_WRAP, GL_DECR_WRAP};
	return ops[op < 9 ? op : 1];
}

static void set(GLenum what, bool on) {
	if (on) gl.Enable(what);
	else gl.Disable(what);
}

static void apply_state(void) {
	bool full = !GL.valid;
	uint32_t dmask = full ? DIRTY_ALL : dirty_state;
	if (!dmask) return;
	if (dmask & (DIRTY_MASK | DIRTY_BLEND)) {
		for (unsigned i = 0; i < TARGETS; i++) {
			if (!current_targets[i]) continue;
			if (dmask & DIRTY_MASK) {
				uint8_t mask = (uint8_t)(S.channel_masks >> 4 * i & 15);
				if (full || GL.color_mask[i] != mask) {
					gl.ColorMaski(i, mask & 1, mask >> 1 & 1, mask >> 2 & 1, mask >> 3 & 1);
					GL.color_mask[i] = mask;
				}
			}
			if (dmask & DIRTY_BLEND) {
				bool blend = S.color.blend_enable >> i & 1 && !current_targets[i]->integer;
				bool was = (GL.blend_on >> i & 1) != 0;
				if (blend) {
					if (full || !was) {
						gl.Enablei(GL_BLEND, i);
						GL.blend_on |= (uint8_t)(1u << i);
					}
					const BlendState *b = &S.blend[i];
					if (full || !was || memcmp(&GL.blend[i], b, sizeof *b)) {
						gl.BlendFuncSeparatei(i, blend_factor(b->src_color), blend_factor(b->dst_color), blend_factor(b->src_alpha), blend_factor(b->dst_alpha));
						gl.BlendEquationSeparatei(i, blend_equation(b->equation_color), blend_equation(b->equation_alpha));
						GL.blend[i] = *b;
					}
				} else if (full || was) {
					gl.Disablei(GL_BLEND, i);
					GL.blend_on &= (uint8_t)~(1u << i);
				}
			}
		}
		if ((dmask & DIRTY_BLEND) && (full || memcmp(GL.blend_color, S.blend_color, sizeof S.blend_color))) {
			gl.BlendColor(S.blend_color[0], S.blend_color[1], S.blend_color[2], S.blend_color[3]);
			memcpy(GL.blend_color, S.blend_color, sizeof S.blend_color);
		}
	}
	const DepthStencilState *d = &S.depth_stencil;
	if (dmask & DIRTY_DEPTH) {
		bool dt = (d->enables & DEPTH_TEST) != 0;
		if (full || GL.cap_depth != dt) {
			set(GL_DEPTH_TEST, dt);
			GL.cap_depth = dt;
		}
		GLenum df = compare_func(d->depth_func);
		if (full || GL.depth_func != df) {
			gl.DepthFunc(df);
			GL.depth_func = df;
		}
		bool dm = (d->enables & DEPTH_WRITE) != 0;
		if (full || GL.depth_mask != dm) {
			gl.DepthMask(dm);
			GL.depth_mask = dm;
		}
	}
	if (dmask & DIRTY_STENCIL) {
		bool st = (d->enables & STENCIL_TEST) != 0;
		if (full || GL.cap_stencil != st) {
			set(GL_STENCIL_TEST, st);
			GL.cap_stencil = st;
		}
		if (st) {
			for (int face = 0; face < 2; face++) {
				GLenum which = face ? GL_BACK : GL_FRONT;
				GLenum sf = compare_func(d->stencil_func[face]);
				if (full || GL.stencil_func[face] != sf || GL.stencil_ref[face] != (GLint)S.stencil_ref[face] || GL.stencil_vmask[face] != S.stencil_value_mask[face]) {
					gl.StencilFuncSeparate(which, sf, (GLint)S.stencil_ref[face], S.stencil_value_mask[face]);
					GL.stencil_func[face] = sf;
					GL.stencil_ref[face] = (GLint)S.stencil_ref[face];
					GL.stencil_vmask[face] = S.stencil_value_mask[face];
				}
				if (full || GL.stencil_ops[face] != d->stencil_ops[face]) {
					gl.StencilOpSeparate(which, stencil_op(d->stencil_ops[face] & 15), stencil_op(d->stencil_ops[face] >> 4 & 15), stencil_op(d->stencil_ops[face] >> 8 & 15));
					GL.stencil_ops[face] = d->stencil_ops[face];
				}
				if (full || GL.stencil_wmask[face] != S.stencil_mask[face]) {
					gl.StencilMaskSeparate(which, S.stencil_mask[face]);
					GL.stencil_wmask[face] = S.stencil_mask[face];
				}
			}
		}
	}
	if (dmask & DIRTY_POLYGON) {
		bool cf = S.polygon.cull_face != 0;
		if (full || GL.cap_cull != cf) {
			set(GL_CULL_FACE, cf);
			GL.cap_cull = cf;
		}
		if (cf) {
			GLenum mode = S.polygon.cull_face == 1 ? GL_FRONT : S.polygon.cull_face == 2 ? GL_BACK : GL_FRONT_AND_BACK;
			if (full || GL.cull_face != mode) {
				gl.CullFace(mode);
				GL.cull_face = mode;
			}
		}
		GLenum ff = (!!S.polygon.front_face != shader_clip) ? GL_CCW : GL_CW;
		if (full || GL.front_face != ff) {
			gl.FrontFace(ff);
			GL.front_face = ff;
		}
		bool po = (S.polygon.offset_enables & 4) != 0;
		if (full || GL.cap_poly_offset != po) {
			set(GL_POLYGON_OFFSET_FILL, po);
			GL.cap_poly_offset = po;
		}
		if (po && (full || GL.poly_factor != S.polygon_offset[0] || GL.poly_units != S.polygon_offset[1])) {
			gl.PolygonOffset(S.polygon_offset[0], S.polygon_offset[1]);
			GL.poly_factor = S.polygon_offset[0];
			GL.poly_units = S.polygon_offset[1];
		}
	}
	if (dmask & DIRTY_MS) {
		bool atc = S.multisample.alpha_to_coverage != 0;
		if (full || GL.cap_alpha_to_cov != atc) {
			set(GL_SAMPLE_ALPHA_TO_COVERAGE, atc);
			GL.cap_alpha_to_cov = atc;
		}
	}
	if (dmask & DIRTY_VIEWPORT) {
		GLint vp[4] = {(GLint)S.viewport[0], (GLint)S.viewport[1], (GLsizei)S.viewport[2], (GLsizei)S.viewport[3]};
		if (full || memcmp(GL.vp, vp, sizeof vp)) {
			gl.Viewport(vp[0], vp[1], vp[2], vp[3]);
			memcpy(GL.vp, vp, sizeof vp);
		}
		if (full || GL.dr[0] != S.depth_range[0] || GL.dr[1] != S.depth_range[1]) {
			gl.DepthRangef(S.depth_range[0], S.depth_range[1]);
			GL.dr[0] = S.depth_range[0];
			GL.dr[1] = S.depth_range[1];
		}
	}
	if (dmask & DIRTY_SCISSOR) {
		if (full || GL.cap_scissor != S.has_scissor) {
			set(GL_SCISSOR_TEST, S.has_scissor);
			GL.cap_scissor = S.has_scissor;
		}
		if (S.has_scissor && (full || memcmp(GL.sc, S.scissor, sizeof GL.sc))) {
			gl.Scissor(S.scissor[0], S.scissor[1], S.scissor[2], S.scissor[3]);
			memcpy(GL.sc, S.scissor, sizeof GL.sc);
		}
	}
	GL.valid = true;
	dirty_state &= DIRTY_TARGETS;
}

// --- textures of a draw ---

typedef struct {
	GpuTexture *texture[2][SHADER_TEXTURES];
	GLuint sampler[2][SHADER_TEXTURES];
	uint64_t types[2][TYPE_WORDS];
} DrawTextures;

static void (*touch_texture_fn)(GpuTexture *, uint64_t);
static size_t (*evict_lru_fn)(uint64_t, uint64_t);

static void find_textures(const Shader *s, int slot, int stage, DrawTextures *out) {
	memset(out->types[slot], 0, sizeof out->types[slot]);
	for (int i = 0; i < s->texture_count; i++) {
		const TextureUse *use = &s->textures[i];
		GpuTexture *g = NULL;
		uint32_t handle = use->texture >= 0 && use->texture < TEXTURE_SLOTS ? S.textures[stage][use->texture] : NO_TEXTURE;
		TextureView view = {0};
		const Texture *texture = nvn_lookup_texture(S.queue->texture_pool, handle & NO_TEXTURE, &view);
		if (texture) {
			GpuTexture *existing = gputex_find(texture);
			if (!existing || !existing->name) batch_flush();
			g = gputex_get(texture);
			if (g) {
				shadow_invalidate_active_tex();
				if (!g->drawn) {
					unsigned p = find_drawn_owner(texture);
					if (p) g->drawn = (uint16_t)p;
				}
			}
		}
		// A 1D texture the game made over a buffer is a buffer texture here.
		bool buffer = g && g->target == GL_TEXTURE_BUFFER && kinds[use->kind].target == GL_TEXTURE_2D && use->sampler < 0;
		if (g && g->target != kinds[use->kind].target && !buffer) {
			static bool said;
			complain_once(&said, "a %s sampler is given a texture of GL target 0x%04x (format %d); it reads nothing", kinds[use->kind].name, g->target, g->format);
			g = NULL;
		}
		if (g) {
			if (touch_texture_fn) touch_texture_fn(g, G.presented);
			if (g->dirty || g->target == GL_TEXTURE_BUFFER) {
				batch_flush();
				if (texture->pool && texture->pool->memory)
					flush_gpu_written_range((uint64_t)(uintptr_t)(texture->pool->memory + texture->offset), texture->storage_size);
				gputex_sync(g);
				shadow_invalidate_active_tex();
			}
			if (g->integer) out->types[slot][i / 16] |= (uint64_t)(g->is_signed ? TYPE_INT : TYPE_UINT) << 4 * (i % 16);
			if (buffer) out->types[slot][i / 16] |= (uint64_t)TEXTURE_IS_BUFFER << 4 * (i % 16);
		}
		out->texture[slot][i] = g;
		uint32_t sampler = use->sampler >= 0 && use->sampler < SAMPLER_SLOTS ? S.samplers[stage][use->sampler] >> TEXTURE_ID_BITS : 0xfff;
		const SamplerState *state = use->sampler < 0 ? NULL : nvn_lookup_sampler(S.queue->sampler_pool, sampler);
		out->sampler[slot][i] = sampler_object(state);
	}
}

static void bind_textures(const Shader *s, int slot, const DrawTextures *t, const GLint *mipcount_loc) {
	GLuint unit = (GLuint)(slot * SHADER_TEXTURES);
	for (int i = 0; i < s->texture_count; i++) {
		const TextureUse *use = &s->textures[i];
		GpuTexture *g = t->texture[slot][i];
		if (use->mip_count && mipcount_loc && mipcount_loc[i] >= 0) {
			gl.Uniform1i(mipcount_loc[i], g ? g->levels : 0);
		}
		if (use->spill == 16) {
			if (!g || !g->buffer || g->internal_format != GL_RGBA32F) rt_die("gpu: expected RGBA32F buffer for %s", use->name);
			gl.BindBufferBase(GL_SHADER_STORAGE_BUFFER, 16, g->buffer);
			if (16 < SSBO_BIND_SLOTS) GL.ssbo[16].buffer = ~0u;
			continue;
		}
		if (use->spill >= 0) {
			bool volume = kinds[use->kind].target == GL_TEXTURE_3D;
			if (!g || g->internal_format != (volume ? GL_RGBA16F : GL_RGBA8)) rt_die("gpu: incompatible image for %s", use->name);
			gl.BindImageTexture((GLuint)use->spill, g->name, 0, volume, 0, GL_READ_ONLY, g->internal_format);
			continue;
		}
		GLenum target = g ? g->target : (kinds[use->kind].target == GL_TEXTURE_2D ? GL_TEXTURE_2D : 0);
		GLuint name = g ? g->name : (target ? G.dummy_2d : 0);
		if (target && (unit >= TEX_UNITS || GL.tex[unit] != name || GL.tex_target[unit] != target)) {
			if (GL.active_unit != unit) {
				gl.ActiveTexture(GL_TEXTURE0 + unit);
				GL.active_unit = unit;
			}
			gl.BindTexture(target, name);
			if (unit < TEX_UNITS) {
				GL.tex[unit] = name;
				GL.tex_target[unit] = target;
			}
		}
		GLuint samp = g && g->target != GL_TEXTURE_BUFFER ? t->sampler[slot][i] : default_sampler;
		if (unit >= TEX_UNITS || GL.sampler[unit] != samp) {
			gl.BindSampler(unit, samp);
			if (unit < TEX_UNITS) GL.sampler[unit] = samp;
		}
		unit++;
	}
}

// D2R_GPU_UNIFORMS=<shader id, hex>[,...]: a debugging aid that tells the first words of the blocks those
// shaders are drawn with, each different content once (up to 16 per watched shader).
static void tell_uniforms(const Shader *s, int block, const void *bytes, size_t size) {
	static uint64_t watched[8], seen[8][16];
	static int watched_count = -1, seen_count[8];
	if (watched_count < 0) {
		watched_count = 0;
		for (const char *p = getenv("D2R_GPU_UNIFORMS"); p && *p && watched_count < 8;) {
			char *end;
			watched[watched_count++] = strtoull(p, &end, 16);
			p = *end == ',' ? end + 1 : end;
			if (end == p && *end != ',') break;
		}
	}
	int w = 0;
	while (w < watched_count && watched[w] != s->id) w++;
	if (w == watched_count || seen_count[w] == 16) return;
	if (size > 64 && block != 13) size = 64;
	uint64_t hash = (s->id + (uint64_t)block) * 0x9e3779b97f4a7c15ull;
	for (size_t i = 0; i + 4 <= size; i += 4) hash = (hash ^ *(const uint32_t *)((const char *)bytes + i)) * 0x100000001b3ull;
	for (int i = 0; i < seen_count[w]; i++)
		if (seen[w][i] == hash) return;
	seen[w][seen_count[w]++] = hash;
	fprintf(stderr, "UNIFORMS %016llx block %d:", (unsigned long long)s->id, block);
	size_t from = block == 13 && size >= 848 ? 784 : 0; // the words the pictures' shaders read of the long one
	for (size_t i = from; i + 4 <= size && i < from + 64; i += 4) fprintf(stderr, " %g", (double)*(const float *)((const char *)bytes + i));
	fprintf(stderr, "\n");
}

static void bind_uniforms(const Shader *s, int slot, int stage) {
	for (int i = 0; i < s->uniform_count; i++) {
		const UniformUse *use = &s->uniforms[i];
		int index = use->index - FIRST_GAME_CBUF;
		GLuint buf = uniform_ring.buffer;
		size_t at = 0;
		if (index >= 0 && index < UNIFORM_SLOTS && S.uniforms[stage][index].address) {
			const BufferRange *range = &S.uniforms[stage][index];
			size_t size = range->size < use->bytes ? range->size : use->bytes;
			if (G.tell_uniforms) tell_uniforms(s, use->index, (const void *)(uintptr_t)range->address, size);
			GpuWritten *gw = find_gpu_written_covering(range->address, size);
			size_t align = G.ubo_align > 0 ? (size_t)G.ubo_align : 256;
			if (gw && !use->rg_split && size >= use->bytes) {
				size_t off = gw->offset + (size_t)(range->address - gw->address);
				if ((off & (align - 1)) == 0) {
					if (gw->in_ring) ring_touch_range(&storage_ring, off, off + use->bytes);
					gl_bind_ubo_range((GLuint)(slot * SHADER_UNIFORMS + i), gw->buffer, off, use->bytes);
					continue;
				}
			}
			if (gpu_written_count) flush_gpu_written_range(range->address, size);
			if (size >= STATIC_BUF_THRESHOLD && size >= use->bytes) {
				buf = static_buf_get(GL_UNIFORM_BUFFER, range->address, use->bytes, NULL);
				at = 0;
			} else {
				// A block read at an index the shader computes is declared at its full 64 KiB. The game gives it the
				// few entries it has, and making up the rest for every draw is most of a frame's uploads: such a
				// block is bound over what follows it in the ring (the room is there, see ring_ensure before the
				// draw). A small block is still filled out with zeros, for the members past what the game bound.
				size_t filled = use->bytes > STATIC_BUF_THRESHOLD ? (size + 255) & ~(size_t)255 : use->bytes;
				at = upload(&uniform_ring, uniform_uploads, range->address, size, filled, 256);
				if (at + use->bytes > uniform_ring.size) { // an earlier copy, too near the end for this block
					at = ring_take(&uniform_ring, filled, 256);
					memcpy(uniform_ring.map + at, (const void *)(uintptr_t)range->address, size);
					memset(uniform_ring.map + at + size, 0, filled - size);
				}
			}
		} else if (G.zero_ubo && use->bytes <= 65536) {
			buf = G.zero_ubo;
			at = 0;
		} else {
			// Nothing bound, or one of the driver's blocks: zeros.
			at = ring_take(&uniform_ring, use->bytes, 256);
			memset(uniform_ring.map + at, 0, use->bytes);
		}
		if (!use->rg_split) {
			gl_bind_ubo_range((GLuint)(slot * SHADER_UNIFORMS + i), buf, at, use->bytes);
		} else if (stage == VERTEX) {
			// mx_rg34.py: vertex SSBOs unavailable, UBOs limited to 16 KiB.
			for (GLuint part = 0; part < 4; part++)
				gl_bind_ubo_range(28 + part, buf, at + 16384 * part, 16384);
		} else {
			gl_bind_ssbo_range(20 + (GLuint)use->index, buf, at, use->bytes);
		}
	}
}

// The shader reads a storage buffer as words at an address it computes; the translation gives each buffer an
// address of its own (maxwell2glsl.py), so here a buffer is just the game's bytes. Entry `offset` of the
// driver's table of storage buffers is 16 bytes per slot, 16 slots per stage, from 0x110.
typedef struct {
	size_t at[SHADER_STORAGE];
	GLuint dedicated[SHADER_STORAGE];
	const BufferRange *range[SHADER_STORAGE];
} StorageBound;

// Large ranges cannot be truncated: shaders index them dynamically. Use ordinary
// synchronized GL updates rather than permanently enlarging the mapped ring.
typedef struct {
	GLuint buffer;
	uint64_t address, epoch, submit;
	size_t bytes;
	BufHash *chunk_hashes;
	size_t chunk_count;
	uint64_t last_frame;
	bool used;
} LargeStorage;
static LargeStorage large_storage[STAGES][SHADER_STORAGE];
static unsigned large_storage_active;
static bool dedicated_storage;

static struct VertexTexture {
	GLuint texture;
	uint64_t address, epoch, submit;
	size_t bytes, rows;
	BufHash hash;
	bool has_hash;
} vertex_textures[2];
static unsigned vertex_texture_active;

static void bind_vertex_texture(unsigned index, const BufferRange *range) {
	enum { WIDTH = 1024, ROW = WIDTH * 16 };
	struct VertexTexture *slot = &vertex_textures[index];
	size_t bytes = range->address ? range->size : 0;
	if (bytes > (1u << 27)) rt_die("gpu: vertex storage exceeds shader address range");
	if (bytes && gpu_written_count) flush_gpu_written_range(range->address, bytes);
	size_t rows = bytes ? (bytes + ROW - 1) / ROW : 1;
	GLuint unit = 14 + index;
	if (GL.active_unit != unit) {
		gl.ActiveTexture(GL_TEXTURE0 + unit);
		GL.active_unit = unit;
	}
	if (GL.sampler[unit] != 0) {
		gl.BindSampler(unit, 0);
		GL.sampler[unit] = 0;
	}
	BufHash h = {0, 0};
	bool have_hash = false;
	if (rows != slot->rows) {
		if (slot->texture) gl.DeleteTextures(1, &slot->texture);
		else vertex_texture_active++;
		gl.GenTextures(1, &slot->texture);
		gl.BindTexture(GL_TEXTURE_2D, slot->texture);
		GL.tex[unit] = slot->texture;
		GL.tex_target[unit] = GL_TEXTURE_2D;
		gl.TexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA32UI, WIDTH, (GLsizei)rows);
		gl.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
		gl.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
		slot->rows = rows;
	} else {
		if (GL.tex[unit] != slot->texture || GL.tex_target[unit] != GL_TEXTURE_2D) {
			gl.BindTexture(GL_TEXTURE_2D, slot->texture);
			GL.tex[unit] = slot->texture;
			GL.tex_target[unit] = GL_TEXTURE_2D;
		}
		if (slot->epoch == upload_epoch && slot->address == range->address && slot->bytes == bytes) {
			if (slot->submit == G.submit) return;
			h = bytes ? buf_hash((const void *)(uintptr_t)range->address, bytes) : (BufHash){0, 0};
			have_hash = true;
			if (slot->has_hash && slot->hash.h0 == h.h0 && slot->hash.h1 == h.h1) {
				slot->submit = G.submit;
				return;
			}
		}
	}
	if (!have_hash && bytes) h = buf_hash((const void *)(uintptr_t)range->address, bytes);
	const uint8_t *src = (const uint8_t *)(uintptr_t)range->address;
	if (bytes >= ROW) gl.TexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, WIDTH, (GLsizei)(bytes / ROW), GL_RGBA_INTEGER, GL_UNSIGNED_INT, src);
	if (!bytes || bytes % ROW) {
		static uint32_t last[ROW / 4];
		memset(last, 0, ROW);
		if (bytes) memcpy(last, src + bytes - bytes % ROW, bytes % ROW);
		gl.TexSubImage2D(GL_TEXTURE_2D, 0, 0, (GLint)(rows - 1), WIDTH, 1, GL_RGBA_INTEGER, GL_UNSIGNED_INT, last);
	}
	slot->address = range->address;
	slot->epoch = upload_epoch;
	slot->submit = G.submit;
	slot->bytes = bytes;
	slot->hash = h;
	slot->has_hash = true;
	G.uploaded += rows * ROW;
	if (prof.mode) prof.bytes[3] += rows * ROW, prof.takes[3]++;
}

static GLuint upload_large(LargeStorage *slot, const BufferRange *range) {
	enum { LARGE_CHUNK = 65536 };
	slot->used = true;
	slot->last_frame = G.presented;
	const uint8_t *data = (const uint8_t *)(uintptr_t)range->address;
	if (slot->buffer && slot->bytes == range->size) {
		if (slot->address == range->address && slot->epoch == upload_epoch && slot->submit == G.submit) return slot->buffer;
		// The game's frames take turns at a few pools of one size: the buffer goes on to this frame's pool, and what
		// the last one's left in it only goes up again where the two differ.
		if (slot->address != range->address && gpu_written_count) flush_gpu_written_buffer(slot->buffer);
		if (slot->chunk_hashes && G.active) {
			slot->address = range->address;
			bool bound_ssbo = false;
			size_t run_start = 0, run_len = 0, total_up = 0;
			for (size_t c = 0; c < slot->chunk_count; c++) {
				size_t off = c * LARGE_CHUNK;
				size_t len = range->size - off < LARGE_CHUNK ? range->size - off : LARGE_CHUNK;
				BufHash h = buf_hash(data + off, len);
				if (h.h0 != slot->chunk_hashes[c].h0 || h.h1 != slot->chunk_hashes[c].h1) {
					slot->chunk_hashes[c] = h;
					if (!run_len) run_start = off;
					run_len += len;
				} else if (run_len) {
					if (!bound_ssbo) {
						gl.BindBuffer(GL_SHADER_STORAGE_BUFFER, slot->buffer);
						bound_ssbo = true;
					}
					gl.BufferSubData(GL_SHADER_STORAGE_BUFFER, (GLintptr)run_start, (GLsizeiptr)run_len, data + run_start);
					total_up += run_len;
					run_len = 0;
				}
			}
			if (run_len) {
				if (!bound_ssbo) gl.BindBuffer(GL_SHADER_STORAGE_BUFFER, slot->buffer);
				gl.BufferSubData(GL_SHADER_STORAGE_BUFFER, (GLintptr)run_start, (GLsizeiptr)run_len, data + run_start);
				total_up += run_len;
			}
			slot->epoch = upload_epoch;
			slot->submit = G.submit;
			if (total_up) {
				G.uploaded += total_up;
				if (prof.mode) prof.bytes[3] += total_up, prof.takes[3]++;
			}
			return slot->buffer;
		}
	}
	if (slot->buffer && gpu_written_count) flush_gpu_written_buffer(slot->buffer);
	if (!slot->buffer) {
		gl.GenBuffers(1, &slot->buffer);
		large_storage_active++;
	}
	gl.BindBuffer(GL_SHADER_STORAGE_BUFFER, slot->buffer);
	if (slot->bytes != range->size)
		gl.BufferData(GL_SHADER_STORAGE_BUFFER, range->size, data, GL_DYNAMIC_COPY);
	else gl.BufferSubData(GL_SHADER_STORAGE_BUFFER, 0, range->size, data);
	if (G.active) {
		size_t chunks = (range->size + LARGE_CHUNK - 1) / LARGE_CHUNK;
		if (chunks != slot->chunk_count) {
			free(slot->chunk_hashes);
			slot->chunk_hashes = chunks ? malloc(chunks * sizeof *slot->chunk_hashes) : NULL;
			slot->chunk_count = slot->chunk_hashes ? chunks : 0;
		}
		for (size_t c = 0; c < slot->chunk_count; c++) {
			size_t off = c * LARGE_CHUNK;
			size_t len = range->size - off < LARGE_CHUNK ? range->size - off : LARGE_CHUNK;
			slot->chunk_hashes[c] = buf_hash(data + off, len);
		}
	}
	slot->address = range->address;
	slot->bytes = range->size;
	slot->epoch = upload_epoch;
	slot->submit = G.submit;
	G.uploaded += range->size;
	if (prof.mode) prof.bytes[3] += range->size, prof.takes[3]++;
	return slot->buffer;
}

static void retire_large(bool all) {
	for (int stage = 0; stage < STAGES; stage++) for (int i = 0; i < SHADER_STORAGE; i++) {
		LargeStorage *slot = &large_storage[stage][i];
		if (slot->buffer && (all || !slot->used)) {
			if (gpu_written_count) flush_gpu_written_buffer(slot->buffer);
			for (unsigned b = 0; b < SSBO_BIND_SLOTS; b++)
				if (GL.ssbo[b].buffer == slot->buffer) GL.ssbo[b].buffer = ~0u;
			gl.DeleteBuffers(1, &slot->buffer);
			if (large_storage_active > 0) large_storage_active--;
			free(slot->chunk_hashes);
			*slot = (LargeStorage){0};
		}
		slot->used = false;
	}
}

static void invalidate_upload_range(uint64_t address, size_t size) {
	if (!size) return;
	uint64_t end = address + size;
	Upload *caches[3] = {vertex_uploads, uniform_uploads, storage_uploads};
	for (int c = 0; c < 3; c++) {
		for (unsigned word = 0; word < UPLOADS / 64; word++) {
			uint64_t w = upload_used[c][word];
			while (w) {
				unsigned b = (unsigned)__builtin_ctzll(w);
				w &= w - 1;
				unsigned i = word * 64 + b;
				Upload *u = &caches[c][i];
				if (!u->epoch || (u->address < end && address < u->address + u->size)) {
					u->epoch = 0;
					upload_used[c][word] &= ~(UINT64_C(1) << b);
				}
			}
		}
	}
	for (unsigned word = 0; word < STATIC_BUFS / 64; word++) {
		uint64_t w = static_buf_used[word];
		while (w) {
			unsigned b = (unsigned)__builtin_ctzll(w);
			w &= w - 1;
			unsigned i = word * 64 + b;
			StaticBuf *e = &static_bufs[i];
			if (!e->buffer || !e->epoch || (e->address < end && address < e->address + e->size)) {
				e->epoch = 0;
				static_buf_used[word] &= ~(UINT64_C(1) << b);
			}
		}
	}
	if (large_storage_active) {
		for (int st = 0; st < STAGES; st++) {
			for (int i = 0; i < SHADER_STORAGE; i++) {
				LargeStorage *l = &large_storage[st][i];
				if (l->buffer && l->epoch && l->address < end && address < l->address + l->bytes) l->epoch = 0;
			}
		}
	}
	if (vertex_texture_active) {
		for (int i = 0; i < 2; i++) {
			struct VertexTexture *v = &vertex_textures[i];
			if (v->texture && v->epoch && v->address < end && address < v->address + v->bytes) v->epoch = 0;
		}
	}
	for (unsigned word = 0; word < INDEX_CACHE / 64; word++) {
		uint64_t w = index_cache_used[word];
		while (w) {
			unsigned b = (unsigned)__builtin_ctzll(w);
			w &= w - 1;
			unsigned i = word * 64 + b;
			IndexMinMax *idx = &index_cache[i];
			if (!idx->epoch || (idx->address < end && address < idx->address + (uint64_t)idx->count * (1u << idx->index_type))) {
				idx->epoch = 0;
				index_cache_used[word] &= ~(UINT64_C(1) << b);
			}
		}
	}
}

// The buffer a shader's storage use names. A compute shader's table is laid out differently: 16 uniform
// buffers from 0x210 (it reads the large ones as memory too), then its storage buffers from 0x310.
static const BufferRange *storage_range(const StorageUse *use, int stage, bool *is_storage) {
	*is_storage = true;
	if (stage != COMPUTE) return &S.storage[stage][(use->offset - 0x110) >> 4 & (STORAGE_SLOTS - 1)];
	if (use->offset >= 0x310) return &S.storage[stage][(use->offset - 0x310) >> 4 & (STORAGE_SLOTS - 1)];
	*is_storage = false;
	return &S.uniforms[stage][(use->offset - 0x210) >> 4 & (UNIFORM_SLOTS - 1)];
}

static void bind_storage(const Shader *s, int stage, StorageBound *bound) {
	for (int i = 0; i < s->storage_count; i++) {
		const StorageUse *use = &s->storage[i];
		bool is_storage;
		const BufferRange *range = storage_range(use, stage, &is_storage);
		if (use->vertex_texture) {
			bind_vertex_texture(use->binding, range);
			continue;
		}
		size_t size = range->address ? range->size : 0, at;
		if (bound) {
			bound->dedicated[i] = 0;
			bound->at[i] = 0;
			bound->range[i] = use->written && is_storage && size ? range : NULL;
		}
		if (size && gpu_written_count) {
			GpuWritten *gw = find_gpu_written_covering(range->address, size);
			if (gw) {
				size_t delta = (size_t)(range->address - gw->address);
				size_t off = gw->offset + delta;
				size_t align = G.ssbo_align > 0 ? (size_t)G.ssbo_align : 256;
				size_t padded = (size + 15) & ~(size_t)15;
				size_t avail = gw->in_ring ? padded : (gw->size - delta < padded ? gw->size - delta : padded);
				if ((off & (align - 1)) == 0) {
					if (gw->in_ring) ring_touch_range(&storage_ring, off, off + avail);
					gl_bind_ssbo_range(use->binding, gw->buffer, off, avail);
					if (bound && bound->range[i]) {
						bound->dedicated[i] = gw->in_ring ? 0 : gw->buffer;
						bound->at[i] = off;
					}
					continue;
				}
			}
			flush_gpu_written_range(range->address, size);
		}
		if (dedicated_storage || size > storage_ring.size / 2) {
			if (!size && G.zero_ubo) {
				gl_bind_ssbo_range(use->binding, G.zero_ubo, 0, 16);
				if (bound) bound->dedicated[i] = G.zero_ubo, bound->at[i] = 0;
				continue;
			}
			// Unbound slots still need a valid, zero-filled range. Never read back this dummy.
			static const uint32_t zeros[4];
			const BufferRange empty = {.address = (uintptr_t)zeros, .size = sizeof zeros};
			if (!size) range = &empty;
			LargeStorage *slot = NULL, *empty_slot = NULL, *idle = NULL;
			for (int st = 0; st < STAGES && !slot; st++) {
				for (int j = 0; j < SHADER_STORAGE; j++) {
					LargeStorage *cand = &large_storage[st][j];
					if (cand->buffer && cand->address == range->address && cand->bytes == range->size) {
						slot = cand;
						break;
					}
					if (cand->buffer && cand->bytes == range->size && !cand->used && !idle) idle = cand;
					if (!cand->buffer && !empty_slot) empty_slot = cand;
				}
			}
			if (!slot) slot = idle ? idle : empty_slot ? empty_slot : &large_storage[stage][i];
			GLuint buffer = upload_large(slot, range);
			gl_bind_ssbo_range(use->binding, buffer, 0, range->size);
			if (bound) {
				bound->dedicated[i] = buffer;
				bound->at[i] = 0;
			}
			continue;
		}
		if (G.debug) fprintf(stderr, "STORAGE shader=%016llx stage=%d slot=%u address=%llx size=%zu\n", (unsigned long long)s->id, stage, (use->offset - 0x110) >> 4 & 15, (unsigned long long)range->address, size);
		size_t padded = size ? (size + 15) & ~(size_t)15 : 16;
		if (size) {
			at = upload(&storage_ring, storage_uploads, range->address, size, padded, 256);
			gl_bind_ssbo_range(use->binding, storage_ring.buffer, at, padded);
		} else if (G.zero_ubo) {
			gl_bind_ssbo_range(use->binding, G.zero_ubo, 0, padded);
			at = 0;
		} else {
			at = ring_take(&storage_ring, padded, 256);
			memset(storage_ring.map + at, 0, padded);
			gl_bind_ssbo_range(use->binding, storage_ring.buffer, at, padded);
		}
		if (bound) bound->at[i] = at;
	}
}

// --- textures nothing looks at ---
// The game goes on drawing its 3D scene while it shows the original 2D one in its place, and keeps up passes
// whose result nothing uses. What is drawn into a texture matters only when something reads it afterwards: the
// picture that is shown, a compute shader, or a draw into a texture that matters. Every frame notes which drawn
// textures were read on the way into each one, and its end marks the ones the picture is made from. Draws,
// clears and copies into a texture that led nowhere for UNSEEN_FRAMES frames are left out, what they read
// still noted: the frame after something reads the texture again, everything it is made from is drawn again.
//
// That is only right for a texture every frame makes anew. One that is drawn once and read for long, or filled
// piece by piece, would keep holes. So a texture is left out only after as many frames in a row began what they
// wrote to it by replacing all of it, and one that is not made anew counts as looked at with all it reads.
// Depth and stencil are replaced apart, by a clear each; stencil counts once a texture's stencil is used at all.
//
// Compute shaders are left out the same way, by what they write: images, which are textures, and memory, which
// has places like a texture's. Only shaders are seen reading memory. The game can read it too, so memory that
// no shader reads counts as looked at.

enum { DRAWN = 1024, DRAWN_WORDS = DRAWN / 64, UNSEEN_FRAMES = 8, COMPUTED = 32, COMPUTED_KEPT_FRAMES = 64, PLACE_KEPT_FRAMES = 240 };
enum { WRITTEN = SHADER_STORAGE + SHADER_IMAGES }; // the most one command writes
_Static_assert((int)WRITTEN > (int)TARGETS, "a draw's targets fit what one command writes");
enum { UNTOUCHED, REPLACED, ADDED_TO };
enum { COLOR_OR_DEPTH = 1, STENCIL = 2 };
typedef struct {
	const Texture *owner; // a texture's place
	uint64_t address;	  // a place of memory: where it starts,
	uint64_t size;		  // and its size. Neither a texture nor a size: free
	unsigned long seen;	  // the last frame it led to the picture
	unsigned long written; // memory: the last frame a compute shader wrote it
	unsigned long writer;  // the command that wrote it last in this frame, 0 before any has
	uint8_t anew;		  // frames in a row that began by replacing all of it, up to UNSEEN_FRAMES
	uint8_t first;		  // what this frame's first writes did to it; UNTOUCHED until all of it is replaced or something is added
	uint8_t parts;		  // of it this frame's writes have replaced so far
	bool stencil;		  // its stencil has been cleared or tested
	int made[2];		  // what this frame's replacing writes reach from the corner at 0,0, in texels of the first level; 0: all of it
	unsigned long touched; // a texture: the last frame a command wrote to it, carried out or left out
	unsigned long read;	   // the last frame a command read it, carried out or left out
	unsigned long read_other; // the last frame another command (or shown) read it
	uint8_t anew_ever;	   // frames that began by replacing all of it since it has a place, up to UNSEEN_FRAMES
	bool rest_anew;		   // the last frame that wrote to it began by replacing all of it
} Drawn;
static Drawn drawn[DRAWN];				   // drawn[0] is never used: 0 is no place
static uint64_t feeds[DRAWN][DRAWN_WORDS]; // feeds[t]: the drawn textures read this frame on the way into t
static uint64_t shown[DRAWN_WORDS];		   // read by what is never left out
static uint64_t read_by_others[DRAWN_WORDS]; // read this frame by a command other than the one that wrote the place
static uint64_t read_by_any[DRAWN_WORDS];	 // read this frame by a command that writes a place (the rest is in `shown`)
static uint64_t depth_discardable[DRAWN_WORDS]; // depth targets safe to invalidate on FBO unbind (TBDR)
static uint64_t depth_keep[DRAWN_WORDS];        // depth targets sampled/copied/re-bound this frame
static uint64_t depth_unbound[DRAWN_WORDS];     // depth targets already unbound once this frame
static void (*tbdr_InvalidateFramebuffer)(GLenum, GLsizei, const GLenum *);
static uint16_t computed[COMPUTED];			 // the places of memory
static unsigned computed_count;
static uint64_t computed_low, computed_high; // all that memory lies between these

// What one command writes.
typedef struct {
	unsigned place[WRITTEN], count;
	bool open; // some of it has no place: what is read on the way into it is always needed
} Written;

static inline void mark(uint64_t *set, unsigned place) {
	set[place / 64] |= UINT64_C(1) << place % 64;
}

static void (*evict_texture_fn)(const Texture *);

// Looking a texture's place up goes through the whole table when the texture has none or the renderer has
// let go of its storage, and nearly every texture a draw is given has none: what was found is remembered, by
// texture for a place and, for none, until the next place is given out. (A texture the renderer holds
// remembers having none itself; one that only draws left out were given is never held.)
enum { PLACE_CACHE = 4096 };
static struct {
	const Texture *owner;
	uint16_t place;
	uint32_t absent; // what places_given was when the texture was found to have no place
} place_cache[PLACE_CACHE];
static uint32_t places_given = 1;
static unsigned places_used, places_refused;

static inline unsigned place_slot(const Texture *owner) {
	return (unsigned)(((uintptr_t)owner >> 4) * 2654435761u >> 16) % PLACE_CACHE;
}

static unsigned scan_for_owner(const Texture *owner) {
	unsigned slot = place_slot(owner);
	if (place_cache[slot].owner == owner) {
		if (place_cache[slot].place && drawn[place_cache[slot].place].owner == owner) return place_cache[slot].place;
		// Most textures a shader is given were never drawn to: that stays so until a place is given out.
		if (!place_cache[slot].place && place_cache[slot].absent == places_given) return 0;
	}
	for (unsigned i = 1; i < DRAWN; i++)
		if (drawn[i].owner == owner) {
			place_cache[slot].owner = owner, place_cache[slot].place = (uint16_t)i;
			return i;
		}
	place_cache[slot].owner = owner, place_cache[slot].place = 0, place_cache[slot].absent = places_given;
	return 0;
}

static unsigned find_drawn_owner(const Texture *owner) {
	if (!owner) return 0;
	GpuTexture *g = gputex_find(owner);
	if (g && g->drawn) return g->drawn;
	if (g && g->undrawn == places_given) return 0;
	unsigned place = scan_for_owner(owner);
	if (!place && g) g->undrawn = places_given;
	return place;
}

// The place of a texture that is written to on the GPU, given out at its first write. 0: there is none left.
static unsigned place_of_owner(const Texture *owner) {
	if (!owner) return 0;
	GpuTexture *g = gputex_find(owner);
	if (g && g->drawn) return g->drawn;
	unsigned place = scan_for_owner(owner); // what is known of it stays when the renderer lets go of its storage
	if (!place) {
		for (unsigned i = 1; i < DRAWN && !place; i++)
			if (!drawn[i].owner && !drawn[i].size) place = i;
		if (!place) {
			if (!(places_refused++ & 4095)) fprintf(stderr, "gpu: no place left to follow a drawn texture; nothing that leads to it is left out\n");
			return 0;
		}
		drawn[place] = (Drawn){.owner = owner, .seen = G.presented, .touched = G.presented, .read = G.presented, .read_other = G.presented};
		memset(feeds[place], 0, sizeof feeds[place]);
		place_cache[place_slot(owner)].owner = owner, place_cache[place_slot(owner)].place = (uint16_t)place;
		places_given++;
		places_used++;
	}
	if (g) g->drawn = (uint16_t)place;
	return place;
}

static void computed_bounds(void) {
	computed_low = UINT64_MAX, computed_high = 0;
	for (unsigned i = 0; i < computed_count; i++) {
		const Drawn *t = &drawn[computed[i]];
		if (t->address < computed_low) computed_low = t->address;
		if (t->address + t->size > computed_high) computed_high = t->address + t->size;
	}
}

// The place of memory a compute shader writes, given out at its first write. 0: there is none left.
static unsigned memory_place(uint64_t address, uint64_t size) {
	for (unsigned i = 0; i < computed_count; i++)
		if (drawn[computed[i]].address == address && drawn[computed[i]].size == size) return computed[i];
	if (computed_count == COMPUTED) return 0;
	for (unsigned i = 1; i < DRAWN; i++) {
		if (drawn[i].owner || drawn[i].size) continue;
		drawn[i] = (Drawn){.address = address, .size = size, .seen = G.presented};
		memset(feeds[i], 0, sizeof feeds[i]);
		computed[computed_count++] = (uint16_t)i;
		computed_bounds();
		return i;
	}
	return 0;
}

// Marks the places of memory that a range of memory reaches into.
static void memory_read(uint64_t address, uint64_t size, uint64_t *reads) {
	if (address >= computed_high || address + size <= computed_low) return;
	for (unsigned i = 0; i < computed_count; i++) {
		const Drawn *t = &drawn[computed[i]];
		if (address < t->address + t->size && t->address < address + size) mark(reads, computed[i]);
	}
}

static void drawn_gone(const Texture *texture) {
	for (unsigned i = 1; i < DRAWN; i++)
		if (drawn[i].owner == texture) {
			drawn[i] = (Drawn){0};
			places_used--;
			uint64_t bit = UINT64_C(1) << (i % 64);
			depth_discardable[i / 64] &= ~bit;
			depth_keep[i / 64] &= ~bit;
			depth_unbound[i / 64] &= ~bit;
		}
}

static void invalidate_current_depth(void) {
	if (!G.tbdr_invalidate || !current_framebuffer || !current_framebuffer->owner[TARGETS]) return;
	unsigned place = find_drawn_owner(current_framebuffer->owner[TARGETS]);
	if (!place) return;
	mark(depth_unbound, place);
	if (!tbdr_InvalidateFramebuffer || G.dump_dir) return;
	if (!(depth_discardable[place / 64] >> (place % 64) & 1)) return;
	if (depth_keep[place / 64] >> (place % 64) & 1) return;
	bool has_color = false;
	for (int i = 0; i < TARGETS; i++) {
		if (current_framebuffer->name[i]) {
			has_color = true;
			break;
		}
	}
	if (!has_color) return;
	const GpuTexture *dg = gputex_find(current_framebuffer->owner[TARGETS]);
	GLenum att = dg ? dg->attachment : GL_DEPTH_STENCIL_ATTACHMENT;
	tbdr_InvalidateFramebuffer(GL_FRAMEBUFFER, 1, &att);
}

static void note_depth_bound(const Texture *owner) {
	if (!G.tbdr_invalidate || !owner) return;
	unsigned place = find_drawn_owner(owner);
	if (place && (depth_unbound[place / 64] >> (place % 64) & 1)) mark(depth_keep, place);
}

// How far into a texture a write goes: the rectangle from the corner at 0,0 it stays within, in texels of the
// first level, give or take `slack` of them (what a rectangle of a smaller level cannot say).
typedef struct {
	int w, h, slack;
} Reach;

// The game renders at a resolution that follows its frame time, into the corner of targets made for the
// full one: the passes of such a frame replace that corner and read no further. A corner this much smaller
// than its texture is not that, but a part of something kept from frame to frame.
enum { CORNER_SHARE = 3 };

// A command writes to `parts` of a texture within `reach` (NULL: anywhere in it), replacing every texel there
// of the parts in `replaced`. Only what a frame writes before the texture is whole again tells whether the
// frame makes it anew: it does not when a write adds to a part that still holds what an earlier frame left,
// or goes beyond the corner that the frame has replaced.
static void wrote(unsigned place, unsigned parts, unsigned replaced, const Reach *reach, const char *by) {
	Drawn *t = &drawn[place];
	t->touched = G.presented;
	int width = t->owner ? t->owner->shape.width : 0, height = t->owner ? t->owner->shape.height : 0;
	// A whole level of an odd size, counted in texels of the first level, falls short of it by less than one of its own.
	bool everywhere = !reach || !t->owner || (reach->w + reach->slack > width && reach->h + reach->slack > height);
	bool beyond = (t->made[0] && (!reach || reach->w > t->made[0] + reach->slack)) || (t->made[1] && (!reach || reach->h > t->made[1] + reach->slack));
	unsigned all = t->stencil ? COLOR_OR_DEPTH | STENCIL : COLOR_OR_DEPTH;
	if (t->first == ADDED_TO) return;
	if (t->first == REPLACED) {
		// All of the corner was replaced: a write beyond it adds to what is left of earlier frames, unless
		// it replaces everything after all.
		if (!beyond) return;
		if (everywhere && (replaced & all) == all) t->made[0] = t->made[1] = 0;
		else t->first = ADDED_TO;
	} else {
		if (replaced && !everywhere && (reach->w * CORNER_SHARE < width || reach->h * CORNER_SHARE < height)) replaced = 0;
		if (replaced && !everywhere) {
			// The smallest corner the parts were replaced in.
			if (!t->made[0] || reach->w < t->made[0]) t->made[0] = reach->w;
			if (!t->made[1] || reach->h < t->made[1]) t->made[1] = reach->h;
		}
		t->parts |= replaced;
		if ((parts & all & ~t->parts) || beyond) t->first = ADDED_TO;
		else if ((t->parts & all) == all) t->first = REPLACED;
	}
	if (t->first == ADDED_TO && t->owner && G.presented - t->seen > UNSEEN_FRAMES) {
		// Something nothing looked at is drawn again from here on: worth a line, it may be a whole pipeline.
		static unsigned lines;
		if (lines++ < 60)
			fprintf(stderr, "gpu: frame %lu place %u (%dx%d format=%d levels=%d) is added to by a %s: parts=%u replaced=%u reach=%d,%d made=%d,%d "
							"viewport=%g,%g,%g,%g scissor=%d:%d,%d,%d,%d depth=%x\n",
					G.presented, place, width, height, t->owner->shape.format, t->owner->shape.levels, by, parts, replaced, reach ? reach->w : -1,
					reach ? reach->h : -1, t->made[0], t->made[1], (double)S.viewport[0], (double)S.viewport[1], (double)S.viewport[2],
					(double)S.viewport[3], S.has_scissor, S.scissor[0], S.scissor[1], S.scissor[2], S.scissor[3], (unsigned)S.depth_stencil.enables);
	}
	if (G.debug) fprintf(stderr, "FIRST place=%u %s by %s\n", place, t->first == REPLACED ? "all" : t->first == ADDED_TO ? "added to" : "part", by);
}

// Whether nothing has looked at a place for a while, which takes frames that made it anew all the while: one
// that is not made anew counts as looked at. The frame at hand is taken to make it anew too until it adds to it.
static bool unseen(unsigned place) {
	const Drawn *t = &drawn[place];
	return !G.keep_unseen && t->first != ADDED_TO && G.presented - t->seen > UNSEEN_FRAMES;
}

// A stencil-only clear or draw into a depth/stencil target that no other command has read for UNSEEN_FRAMES
// frames (e.g. HUD occlusion stencil mask in Legacy 2D when 3D passes are skipped).
static bool stencil_target_unread(const Texture *depth_tex) {
	if (G.keep_unseen || !depth_tex || G.presented <= UNSEEN_FRAMES) return false;
	unsigned place = find_drawn_owner(depth_tex);
	return place && G.presented - drawn[place].read_other > UNSEEN_FRAMES;
}

// The rectangle x, y, w, h of the level a view names, as how far a write within it goes. True when the
// rectangle starts at the corner at 0,0: a write that fills it replaces all there is up to where it ends.
static bool reach_of(const TextureView *view, float x, float y, float w, float h, Reach *reach) {
	int level = view->set & VIEW_LEVELS && view->base_level > 0 ? view->base_level : 0;
	if (level > 14) level = 14;
	float right = x + w, bottom = y + h;
	int across = right <= 0 ? 0 : right >= 65535 ? 65535 : (int)right, down = bottom <= 0 ? 0 : bottom >= 65535 ? 65535 : (int)bottom;
	across += (float)across < right, down += (float)down < bottom;
	*reach = (Reach){across << level, down << level, 1 << level};
	return x <= 0 && y <= 0 && w > 0 && h > 0;
}

// What the viewport and the scissor leave a draw of.
static bool draw_reach(const TextureView *view, Reach *reach) {
	float x = S.viewport[0], y = S.viewport[1], right = x + S.viewport[2], bottom = y + S.viewport[3];
	if (S.viewport[2] <= 0 || S.viewport[3] <= 0) {
		*reach = (Reach){INT32_MAX / 2, INT32_MAX / 2, 0}; // a viewport turned over: anywhere
		return false;
	}
	if (S.has_scissor) {
		if ((float)S.scissor[0] > x) x = (float)S.scissor[0];
		if ((float)S.scissor[1] > y) y = (float)S.scissor[1];
		if ((float)(S.scissor[0] + S.scissor[2]) < right) right = (float)(S.scissor[0] + S.scissor[2]);
		if ((float)(S.scissor[1] + S.scissor[3]) < bottom) bottom = (float)(S.scissor[1] + S.scissor[3]);
	}
	return reach_of(view, x, y, right - x, bottom - y, reach);
}

// What one command read on the way into what it writes. Reading back what it wrote itself is not a use of
// it; reading what an earlier command left there is.
static void feed(const Written *w, const uint64_t *reads) {
	static unsigned long commands;
	uint64_t own[DRAWN_WORDS] = {0};
	commands++;
	for (unsigned i = 0; i < w->count; i++) {
		Drawn *t = &drawn[w->place[i]];
		if (!t->writer || t->writer == commands) mark(own, w->place[i]);
		t->writer = commands;
		for (int k = 0; k < DRAWN_WORDS; k++) feeds[w->place[i]][k] |= reads[k];
	}
	for (int k = 0; k < DRAWN_WORDS; k++) {
		read_by_others[k] |= reads[k] & ~own[k];
		read_by_any[k] |= reads[k];
		if (w->open || !w->count) shown[k] |= reads[k];
	}
}

// The end of a frame: what the picture was made from has been seen, and the next frame starts with nothing noted.
static void close_frame(void) {
	invalidate_current_depth();
	uint64_t seen[DRAWN_WORDS], done[DRAWN_WORDS] = {0};
	memcpy(seen, shown, sizeof seen);
	for (unsigned i = 1; i < DRAWN; i++) {
		Drawn *t = &drawn[i];
		if (!t->owner && !t->size) continue;
		t->anew = t->first != REPLACED ? 0 : t->anew < UNSEEN_FRAMES ? t->anew + 1 : t->anew;
		if (t->first != UNTOUCHED) t->rest_anew = t->first == REPLACED;
		if (t->first == REPLACED && t->anew_ever < UNSEEN_FRAMES) t->anew_ever++;
		if ((read_by_any[i / 64] | shown[i / 64]) >> i % 64 & 1) t->read = G.presented;
		if ((read_by_others[i / 64] | shown[i / 64]) >> i % 64 & 1) t->read_other = G.presented;
		if (t->anew < UNSEEN_FRAMES) mark(seen, i);
		if (t->size && !(read_by_others[i / 64] >> i % 64 & 1)) mark(seen, i);
		// What is kept for a reason of its own keeps all that leads to it. While draws are being left out, one
		// that starts or stops being kept is worth a line: it may bring back a whole pipeline nothing shows.
		{
			static uint64_t kept_before[DRAWN_WORDS];
			static unsigned lines;
			static unsigned long armed;
			if (G.unseen > 100) armed = G.presented + 64;
			bool now = seen[i / 64] >> i % 64 & 1, before = kept_before[i / 64] >> i % 64 & 1;
			if (now != before && G.presented < armed && lines < 600) {
				const GpuTexture *g = gputex_find(t->owner);
				lines++;
				fprintf(stderr, "gpu: frame %lu of %u places %s place %u (%s%s%sfirst=%d parts=%d stencil=%d anew=%d unseen_for=%lu): ", G.presented,
						places_used, now ? "keeps" : "lets go of", i, shown[i / 64] >> i % 64 & 1 ? "shown " : "", t->anew < UNSEEN_FRAMES ? "not-anew " : "",
						t->size && !(read_by_others[i / 64] >> i % 64 & 1) ? "memory-unread " : "", t->first, t->parts, t->stencil, t->anew,
						G.presented - t->seen);
				if (t->size) fprintf(stderr, "memory %llx+%llu\n", (unsigned long long)t->address, (unsigned long long)t->size);
				else fprintf(stderr, "texture %dx%d format=%d levels=%d gl=%u\n", t->owner->shape.width, t->owner->shape.height, t->owner->shape.format,
							 t->owner->shape.levels, g ? g->name : 0);
			}
			if (now) kept_before[i / 64] |= UINT64_C(1) << i % 64;
			else kept_before[i / 64] &= ~(UINT64_C(1) << i % 64);
		}
	}
	for (bool more = true; more;) {
		more = false;
		for (unsigned word = 0; word < DRAWN_WORDS; word++)
			for (uint64_t todo; (todo = seen[word] & ~done[word]);) {
				unsigned place = word * 64 + (unsigned)__builtin_ctzll(todo);
				mark(done, place);
				for (int k = 0; k < DRAWN_WORDS; k++) seen[k] |= feeds[place][k];
				more = true;
			}
	}
	for (unsigned i = 1; i < DRAWN; i++) {
		Drawn *t = &drawn[i];
		if (!t->owner && !t->size) continue;
		if (seen[i / 64] >> i % 64 & 1) t->seen = G.presented;
		if (G.debug) {
			const GpuTexture *g = gputex_find(t->owner);
			if (t->size) fprintf(stderr, "TARGET %lu place=%u memory %llx+%llu read=%d", G.presented, i, (unsigned long long)t->address, (unsigned long long)t->size,
								 (int)(read_by_others[i / 64] >> i % 64 & 1));
			else fprintf(stderr, "TARGET %lu place=%u gl%u %dx%d format=%d", G.presented, i, g ? g->name : 0, g ? g->width : 0, g ? g->height : 0, g ? g->format : 0);
			fprintf(stderr, " first=%d anew=%d unseen_for=%lu shown=%d reads=", t->first, t->anew, G.presented - t->seen, (int)(shown[i / 64] >> i % 64 & 1));
			for (unsigned k = 1; k < DRAWN; k++)
				if (feeds[i][k / 64] >> k % 64 & 1) fprintf(stderr, "%u,", k);
			fprintf(stderr, "\n");
		}
		if (evict_texture_fn && t->owner && !G.keep_unseen && t->first != ADDED_TO && G.presented - t->seen > UNSEEN_FRAMES + 2) {
			if (gputex_find(t->owner)) {
				drop_framebuffers_of(t->owner);
				evict_texture_fn(t->owner);
			}
		}
		if (G.tbdr_invalidate) {
			uint64_t bit = UINT64_C(1) << (i % 64);
			if (t->owner && t->anew >= 2 && !(depth_keep[i / 64] & bit)) depth_discardable[i / 64] |= bit;
			else depth_discardable[i / 64] &= ~bit;
		}
		t->first = UNTOUCHED;
		t->parts = 0;
		t->made[0] = t->made[1] = 0;
		t->writer = 0;
		// A texture no command has written to for a while gives its place back: the game goes on making
		// textures it draws into, and one it only reads from by now needs no following. One that frames made
		// anew, the last that wrote it among them, holds nothing a later frame needs once nothing reads it
		// either (the game keeps the targets of a renderer it has switched off): that one waits for the reads
		// to end as well, and then lets go of its storage. A texture drawn once to be read for long is not
		// that, however long it goes unread: it was made anew by too few frames.
		bool spent = t->rest_anew && t->anew_ever >= UNSEEN_FRAMES && !G.keep_unseen;
		if (t->owner && G.presented - t->touched > PLACE_KEPT_FRAMES && (!spent || G.presented - t->read > PLACE_KEPT_FRAMES)) {
			GpuTexture *g = gputex_find(t->owner);
			if (g && spent && evict_texture_fn) {
				drop_framebuffers_of(t->owner);
				evict_texture_fn(t->owner);
			} else if (g) g->drawn = 0;
			drawn_gone(t->owner);
		}
	}
	memset(feeds, 0, sizeof feeds);
	memset(shown, 0, sizeof shown);
	memset(read_by_others, 0, sizeof read_by_others);
	memset(read_by_any, 0, sizeof read_by_any);
	memset(depth_keep, 0, sizeof depth_keep);
	memset(depth_unbound, 0, sizeof depth_unbound);
	// Memory no shader writes any more gives its place back.
	for (unsigned i = computed_count; i-- > 0;) {
		if (G.presented - drawn[computed[i]].written <= COMPUTED_KEPT_FRAMES) continue;
		drawn[computed[i]] = (Drawn){0};
		computed[i] = computed[--computed_count];
		computed_bounds();
	}
}

// The drawn textures a shader's samplers are given, with nothing made or uploaded to find out.
static void sampled(const Shader *s, int stage, uint64_t *reads) {
	for (int i = 0; i < s->texture_count; i++) {
		int slot = s->textures[i].texture;
		uint32_t handle = slot >= 0 && slot < TEXTURE_SLOTS ? S.textures[stage][slot] : NO_TEXTURE;
		TextureView view = {0};
		unsigned place = find_drawn_owner(nvn_lookup_texture(S.queue->texture_pool, handle & NO_TEXTURE, &view));
		if (place) mark(reads, place);
	}
}

// Marks the places of memory among the buffers a shader is given.
static void buffers_read(const Shader *s, int stage, uint64_t *reads) {
	for (int i = 0; i < s->uniform_count; i++) {
		int index = s->uniforms[i].index - FIRST_GAME_CBUF;
		if (index >= 0 && index < UNIFORM_SLOTS) memory_read(S.uniforms[stage][index].address, S.uniforms[stage][index].size, reads);
	}
	for (int i = 0; i < s->storage_count; i++) {
		bool is_storage;
		const BufferRange *range = storage_range(&s->storage[i], stage, &is_storage);
		memory_read(range->address, range->size, reads);
	}
}

// Notes a clear of `parts` of a texture, which replaces those in `replaced` when the scissor leaves nothing
// out. True when nothing looks at the texture and the clear is to be left out.
static bool clear_unseen(const Texture *texture, const TextureView *view, unsigned parts, unsigned replaced) {
	if (!texture) return false;
	unsigned place = place_of_owner(texture);
	if (!place) return false;
	drawn[place].stencil |= (parts & STENCIL) != 0;
	Reach reach;
	bool cornered = !S.has_scissor || reach_of(view, (float)S.scissor[0], (float)S.scissor[1], (float)S.scissor[2], (float)S.scissor[3], &reach);
	wrote(place, parts, cornered ? replaced : 0, S.has_scissor ? &reach : NULL, "clear");
	if (!unseen(place)) return false;
	G.unseen++;
	return true;
}

// --- draws ---

static uint32_t enabled_attributes;

typedef struct {
	unsigned mode, count, instances, index_type;
	int first, base_vertex, base_instance;
	uint64_t indices; // 0: not indexed
} Draw;

// The textures a draw writes, each noted as written to, and in `tested` the place of the depth and stencil
// texture its tests read (0: none that is drawn). True when nothing looks at anything it writes.
static bool draw_unseen(const Shader *f, const Draw *d, Written *w, unsigned *tested) {
	*w = (Written){0};
	*tested = 0;
	const DepthStencilState *ds = &S.depth_stencil;
	bool depth_test = ds->enables & DEPTH_TEST, stencil_test = ds->enables & STENCIL_TEST, unseen_all = true;
	// One triangle that no test keeps from a texel is how a pass replaces all of a texture.
	bool whole = d->mode == 4 && d->count == 3 && d->instances == 1 && !stencil_test && (!depth_test || compare_func(ds->depth_func) == GL_ALWAYS) && !f->discards;
	for (unsigned i = 0; i <= TARGETS; i++) {
		const Texture *texture = i == TARGETS ? S.depth : i < S.color_count ? S.colors[i] : NULL;
		if (!texture) continue;
		unsigned parts = 0;
		if (i < TARGETS) parts = (f->targets >> i & 1) && (S.channel_masks >> 4 * i & 15) ? COLOR_OR_DEPTH : 0;
		else {
			if (depth_test && (ds->enables & DEPTH_WRITE)) parts |= COLOR_OR_DEPTH;
			for (int face = 0; face < 2 && stencil_test; face++) {
				unsigned ops = ds->stencil_ops[face];
				bool keeps = stencil_op(ops & 15) == GL_KEEP && stencil_op(ops >> 4 & 15) == GL_KEEP && stencil_op(ops >> 8 & 15) == GL_KEEP;
				if (!keeps && S.stencil_mask[face]) parts |= STENCIL;
			}
			if (depth_test || stencil_test) *tested = find_drawn_owner(texture);
		}
		if (!parts) continue;
		unsigned place = place_of_owner(texture);
		if (!place) {
			w->open = true;
			continue;
		}
		const TextureView *view = i == TARGETS ? &S.depth_view : &S.color_views[i];
		Reach reach;
		bool replaces = draw_reach(view, &reach) && whole;
		if (i < TARGETS) replaces = replaces && (S.channel_masks >> 4 * i & 15) == 15 && !(S.color.blend_enable >> i & 1);
		else drawn[place].stencil |= stencil_test;
		wrote(place, parts, replaces ? COLOR_OR_DEPTH : 0, &reach, "draw");
		w->place[w->count++] = place;
		unseen_all &= unseen(place);
	}
	return w->count && !w->open && unseen_all;
}

// Notes what a draw reads on the way into the textures it writes: the textures its shaders are given (as
// looked up already, or to be found) and the one its tests read.
static void draw_reads(const Written *w, unsigned tested, const Shader *v, const Shader *f, const Draw *d, const DrawTextures *given) {
	uint64_t reads[DRAWN_WORDS] = {0};
	if (tested) mark(reads, tested);
	if (computed_count) {
		buffers_read(v, VERTEX, reads);
		buffers_read(f, FRAGMENT, reads);
		for (unsigned n = 0; n < S.attrib_count; n++) {
			unsigned stream = S.attribs[n].stream;
			if ((v->attributes >> n & 1) && stream < STREAMS) memory_read(S.vertex_buffers[stream].address, S.vertex_buffers[stream].size, reads);
		}
		if (d->indices) memory_read(d->indices, (uint64_t)d->count * 4, reads);
	}
	if (given) {
		for (int slot = 0; slot < 2; slot++) {
			const Shader *s = slot ? f : v;
			for (int i = 0; i < s->texture_count; i++) {
				GpuTexture *gt = given->texture[slot][i];
				if (!gt) continue;
				unsigned p = gt->drawn ? gt->drawn : find_drawn_owner(gt->owner);
				if (p) {
					gt->drawn = (uint16_t)p;
					mark(reads, p);
					mark(depth_keep, p);
				}
			}
		}
	} else {
		uint64_t tex_reads[DRAWN_WORDS] = {0};
		sampled(v, VERTEX, tex_reads);
		sampled(f, FRAGMENT, tex_reads);
		for (int k = 0; k < DRAWN_WORDS; k++) {
			reads[k] |= tex_reads[k];
			depth_keep[k] |= tex_reads[k];
		}
	}
	feed(w, reads);
}

// A debugging aid: what every target holds after a draw, with the draw's shaders in the name.
static void dump_draw(const Shader *v, const Shader *f, const Draw *d) {
	unsigned number = G.dump_count;
	if (number < G.dump_first || number > G.dump_last || G.presented < G.dump_frame) return;
	for (int k = 0; k <= TARGETS; k++) {
		GpuTexture *g = current_targets[k];
		if (!g || (g->target != GL_TEXTURE_2D && g->target != GL_TEXTURE_2D_ARRAY)) continue;
		uint8_t *rgba = malloc((size_t)g->width * g->height * 4);
		if (!rgba) return;
		char path[1280];
		snprintf(path, sizeof path, "%s/%06lu-%04u-%c%d-%016llx-%016llx-%dx%d-f%d-n%d.ppm", G.dump_dir, G.presented, number, k == TARGETS ? 'd' : 't', k == TARGETS ? 0 : k,
				 (unsigned long long)v->id, (unsigned long long)f->id, g->width, g->height, g->format, d->count);
		// Floats that are not numbers read back as 0, like black: counted here, since they spread through every pass after.
		if (!g->integer && (g->internal_format == GL_RGBA16F || g->internal_format == GL_R11F_G11F_B10F || g->internal_format == GL_RGBA32F ||
							g->internal_format == GL_R16F || g->internal_format == GL_RG16F || g->internal_format == GL_R32F)) {
			float *wide = malloc((size_t)g->width * g->height * 16);
			GLint previous = 0;
			gl.GetIntegerv(GL_FRAMEBUFFER_BINDING, &previous);
			GLuint fbo;
			gl.GenFramebuffers(1, &fbo);
			gl.BindFramebuffer(GL_FRAMEBUFFER, fbo);
			if (g->target == GL_TEXTURE_2D_ARRAY) gl.FramebufferTextureLayer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, g->name, 0, 0);
			else gl.FramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, g->name, 0);
			gl.ReadBuffer(GL_COLOR_ATTACHMENT0);
			if (wide && gl.CheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE) {
				gl.ReadPixels(0, 0, g->width, g->height, GL_RGBA, GL_FLOAT, wide);
				size_t nans = 0, infs = 0;
				double sum = 0;
				for (size_t i = 0; i < (size_t)g->width * g->height * 4; i++) {
					if (wide[i] != wide[i]) nans++;
					else if (wide[i] > 3e38f || wide[i] < -3e38f) infs++;
					else sum += wide[i];
				}
				fprintf(stderr, "DUMP %u t%d gl%u nans=%zu infs=%zu mean=%g\n", number, k, g->name, nans, infs, sum / ((double)g->width * g->height * 4));
			}
			free(wide);
			gl.BindFramebuffer(GL_FRAMEBUFFER, (GLuint)previous);
			gl.DeleteFramebuffers(1, &fbo);
		}
		FILE *file = gputex_read_rgba(g, 0, 0, rgba) ? fopen(path, "wbe") : NULL;
		// Depth readback binds its own shader. Force the next draw to rebind its program.
		current_program = 0;
		if (file) {
			fprintf(file, "P6\n%d %d\n255\n", g->width, g->height);
			for (size_t i = 0; i < (size_t)g->width * g->height; i++) memmove(rgba + 3 * i, rgba + 4 * i, 3);
			if (fwrite(rgba, 3, (size_t)g->width * g->height, file) != (size_t)g->width * g->height)
				fprintf(stderr, "gpu: short write to %s\n", path);
			fclose(file);
		}
		free(rgba);
	}
	current_framebuffer = NULL;
}

// A debugging aid: what a draw is given.
static void describe_draw(const Shader *v, const Shader *f, const Draw *d) {
	fprintf(stderr, "DRAW %u vs=%016llx fs=%016llx mode=%u count=%u inst=%u first=%d base=%d type=%u viewport=%g,%g,%g,%g range=%g,%g ds=%x/%u cull=%u front=%u offs=%u targets=%u\n",
			G.dump_count, (unsigned long long)v->id, (unsigned long long)f->id, d->mode, d->count, d->instances, d->first, d->base_vertex, d->index_type,
			(double)S.viewport[0], (double)S.viewport[1], (double)S.viewport[2], (double)S.viewport[3], (double)S.depth_range[0], (double)S.depth_range[1],
			S.depth_stencil.enables, S.depth_stencil.depth_func, S.polygon.cull_face, S.polygon.front_face, S.polygon.offset_enables, S.color_count);
	fprintf(stderr, "  writes");
	for (int k = 0; k <= TARGETS; k++)
		if (current_targets[k]) fprintf(stderr, " %c%d=gl%u/%p", k == TARGETS ? 'd' : 't', k, current_targets[k]->name, (const void *)current_targets[k]->owner);
	fprintf(stderr, " channels=%x blend=%x", S.channel_masks, S.color.blend_enable);
	for (int k = 0; k < TARGETS; k++)
		if (S.color.blend_enable >> k & 1)
			fprintf(stderr, " b%d=%x,%x,%x,%x,%x,%x", k, S.blend[k].src_color, S.blend[k].dst_color, S.blend[k].src_alpha, S.blend[k].dst_alpha, S.blend[k].equation_color,
					S.blend[k].equation_alpha);
	fprintf(stderr, "\n");
	if (S.depth_stencil.enables & STENCIL_TEST)
		fprintf(stderr, "  stencil func=%u/%u ops=%x/%x ref=%u/%u mask=%x/%x value_mask=%x/%x\n", S.depth_stencil.stencil_func[0], S.depth_stencil.stencil_func[1],
				S.depth_stencil.stencil_ops[0], S.depth_stencil.stencil_ops[1], S.stencil_ref[0], S.stencil_ref[1], S.stencil_mask[0], S.stencil_mask[1],
				S.stencil_value_mask[0], S.stencil_value_mask[1]);
	for (unsigned n = 0; n < S.attrib_count; n++) {
		const VertexAttribState *a = &S.attribs[n];
		if (!(v->attributes >> n & 1)) continue;
		const BufferRange *range = &S.vertex_buffers[a->stream & (STREAMS - 1)];
		fprintf(stderr, "  attr%u format=%u stream=%u offset=%u stride=%d divisor=%d buffer=%llx+%zu:", n, a->format, a->stream, a->offset, S.streams[a->stream & (STREAMS - 1)].stride,
				S.streams[a->stream & (STREAMS - 1)].divisor, (unsigned long long)range->address, (size_t)range->size);
		if (range->address)
			for (size_t k = 0; k < 16 && a->offset + k < range->size; k++) fprintf(stderr, " %02x", ((const uint8_t *)(uintptr_t)range->address)[a->offset + k]);
		fprintf(stderr, "\n");
	}
	for (int i = 0; i < f->texture_count; i++) {
		const TextureUse *use = &f->textures[i];
		uint32_t handle = use->texture >= 0 && use->texture < TEXTURE_SLOTS ? S.textures[FRAGMENT][use->texture] : NO_TEXTURE;
		TextureView view = {0};
		const Texture *texture = nvn_lookup_texture(S.queue->texture_pool, handle & NO_TEXTURE, &view);
		GpuTexture *seen = texture ? gputex_get(texture) : NULL;
		if (seen) {
			const MemoryPool *pool = texture->pool;
			const uint8_t *bytes = pool && pool->memory && (size_t)texture->offset <= pool->size && texture->storage_size <= pool->size - (size_t)texture->offset
				? pool->memory + texture->offset : NULL;
			size_t nonzero = 0;
			for (size_t k = 0; bytes && k < texture->storage_size; k += 4096) {
				uint32_t sample = 0;
				size_t left = texture->storage_size - k;
				memcpy(&sample, bytes + k, left < sizeof sample ? left : sizeof sample);
				nonzero += sample != 0;
			}
			fprintf(stderr, "  fs %s reads gl%u/%p level %d gpu_written=%d dirty=%d memory_pages_nonzero=%zu\n", use->name, seen->name, (const void *)texture, view.base_level,
					seen->gpu_written, seen->dirty, nonzero);
		}
		if (texture)
			fprintf(stderr, "  fs %s id=%u format=%d target=%d %dx%dx%d levels=%d layout=%llx stride=%td offset=%llx size=%zu view=%x/%d\n", use->name, handle & NO_TEXTURE,
					texture->shape.format, texture->shape.target, texture->shape.width, texture->shape.height, texture->shape.depth, texture->shape.levels,
					(unsigned long long)texture->shape.packaged_layout, texture->shape.stride, (unsigned long long)texture->offset, (size_t)texture->storage_size, view.set, view.format);
		else fprintf(stderr, "  fs %s id=%u nothing\n", use->name, handle & NO_TEXTURE);
	}
	for (int i = 0; i < v->uniform_count; i++) {
		int index = v->uniforms[i].index - FIRST_GAME_CBUF;
		const BufferRange *range = index >= 0 && index < UNIFORM_SLOTS ? &S.uniforms[VERTEX][index] : NULL;
		fprintf(stderr, "  vs cb%d bytes=%zu bound=%llx+%zu:", v->uniforms[i].index, (size_t)v->uniforms[i].bytes, range ? (unsigned long long)range->address : 0, range ? (size_t)range->size : 0);
		if (range && range->address) {
			size_t words = (range->size < v->uniforms[i].bytes ? range->size : v->uniforms[i].bytes) / 4;
			for (size_t k = words > 32 ? words - 32 : 0; k < words; k++) fprintf(stderr, " %g", (double)((const float *)(uintptr_t)range->address)[k]);
		}
		fprintf(stderr, "\n");
	}
}

// A debugging aid: with D2R_GPU_SAVE_MISSING set to a directory, a shader with no translation is saved there
// once, as <id>.code and <id>.control like --dump-shaders does, so a trace alone is enough to translate it.
// D2R_BATCH_STATS=1: 1-frame draw & batch-break histogram every 200 frames.
typedef struct {
	uint64_t vs, fs;
	int w, h;
	unsigned draws;
	uint64_t verts;
} BatchPair;
static struct {
	bool has_prev;
	const void *fb;
	uint64_t vs, fs, tex_hash, ubo_hash, vbo_hash, state_hash;
	uint32_t mode;
	unsigned draws, runs;
	unsigned b_target, b_prog, b_state, b_tex, b_ubo, b_vbo, b_prim;
	BatchPair pairs[32];
	int pair_count;
} bstat;

static uint64_t fnv64_bytes(const void *p, size_t n) {
	uint64_t h = 14695981039346656037ull;
	const uint8_t *b = (const uint8_t *)p;
	for (size_t i = 0; i < n; i++) h = (h ^ b[i]) * 1099511628211ull;
	return h;
}

static void batch_record(const Shader *v, const Shader *f, const Draw *d, const DrawTextures *textures) {
	if (!G.batch_stats || (G.presented % 200) != 0) return;
	uint64_t th = fnv64_bytes(textures->texture, sizeof textures->texture);
	uint64_t uh = fnv64_bytes(S.uniforms, sizeof S.uniforms);
	uint64_t vh = fnv64_bytes(S.streams, sizeof S.streams);
	uint64_t sh = fnv64_bytes(&S.blend, sizeof S.blend) ^ (fnv64_bytes(&S.depth_stencil, sizeof S.depth_stencil) * 31ull) ^
				  (fnv64_bytes(S.scissor, sizeof S.scissor) * 131ull) ^ ((uint64_t)S.has_scissor << 60);
	bstat.draws++;
	if (!bstat.has_prev) {
		bstat.has_prev = true;
		bstat.runs = 1;
	} else {
		bool same_mergeable = true;
		if (bstat.fb != current_framebuffer) { bstat.b_target++; same_mergeable = false; }
		if (bstat.vs != v->id || bstat.fs != f->id) { bstat.b_prog++; same_mergeable = false; }
		if (bstat.state_hash != sh) { bstat.b_state++; same_mergeable = false; }
		if (bstat.tex_hash != th) { bstat.b_tex++; same_mergeable = false; }
		if (bstat.mode != d->mode) { bstat.b_prim++; same_mergeable = false; }
		if (bstat.ubo_hash != uh) bstat.b_ubo++;
		if (bstat.vbo_hash != vh) bstat.b_vbo++;
		if (!same_mergeable) bstat.runs++;
	}
	bstat.fb = current_framebuffer;
	bstat.vs = v->id;
	bstat.fs = f->id;
	bstat.tex_hash = th;
	bstat.ubo_hash = uh;
	bstat.vbo_hash = vh;
	bstat.state_hash = sh;
	bstat.mode = d->mode;
	int w = current_framebuffer ? current_framebuffer->width : 0;
	int h = current_framebuffer ? current_framebuffer->height : 0;
	for (int i = 0; i < bstat.pair_count; i++) {
		if (bstat.pairs[i].vs == v->id && bstat.pairs[i].fs == f->id && bstat.pairs[i].w == w && bstat.pairs[i].h == h) {
			bstat.pairs[i].draws++;
			bstat.pairs[i].verts += (uint64_t)d->count * d->instances;
			return;
		}
	}
	if (bstat.pair_count < 32)
		bstat.pairs[bstat.pair_count++] = (BatchPair){v->id, f->id, w, h, 1, (uint64_t)d->count * d->instances};
}

static void batch_report(void) {
	if (!G.batch_stats || !bstat.draws) return;
	if (bstat.draws > 50) {
		fprintf(stderr, "BATCH_STATS frame=%lu draws=%u mergeable_runs=%u breaks(target=%u prog=%u state=%u tex=%u prim=%u ubo=%u vbo=%u)\n",
				G.presented, bstat.draws, bstat.runs, bstat.b_target, bstat.b_prog, bstat.b_state, bstat.b_tex, bstat.b_prim, bstat.b_ubo, bstat.b_vbo);
		for (int i = 0; i < bstat.pair_count; i++)
			for (int j = i + 1; j < bstat.pair_count; j++)
				if (bstat.pairs[j].draws > bstat.pairs[i].draws) {
					BatchPair t = bstat.pairs[i];
					bstat.pairs[i] = bstat.pairs[j];
					bstat.pairs[j] = t;
				}
		for (int i = 0; i < bstat.pair_count && i < 8; i++)
			fprintf(stderr, "BATCH_PAIR %d draws=%u verts=%llu %dx%d vs=%016llx fs=%016llx\n", i, bstat.pairs[i].draws,
					(unsigned long long)bstat.pairs[i].verts, bstat.pairs[i].w, bstat.pairs[i].h,
					(unsigned long long)bstat.pairs[i].vs, (unsigned long long)bstat.pairs[i].fs);
	}
	memset(&bstat, 0, sizeof bstat);
}

static void save_missing(Shader *s, const ShaderData *stage) {
	// Asked of every stage of every draw: the environment is looked at once.
	static const char *dir;
	static bool looked, all;
	if (!looked) {
		dir = getenv("D2R_GPU_SAVE_MISSING");
		all = getenv("D2R_GPU_SAVE_ALL") != NULL;
		looked = true;
	}
	ShaderExtent extent;
	if (!dir || s->saved || !nvn_shader_extent(stage, &extent)) return;
	if (!s->missing && !all) return;
	s->saved = true;
	const void *parts[2] = {(const void *)(uintptr_t)stage->code, stage->control};
	size_t sizes[2] = {extent.whole_size, extent.control_size};
	static const char *const suffix[2] = {"code", "control"};
	for (int k = 0; k < 2; k++) {
		char path[1200];
		snprintf(path, sizeof path, "%s/%016llx.%s", dir, (unsigned long long)s->id, suffix[k]);
		FILE *file = fopen(path, "wbe");
		if (!file || fwrite(parts[k], 1, sizes[k], file) != sizes[k]) fprintf(stderr, "gpu: cannot save %s\n", path);
		if (file) fclose(file);
	}
}

// --- contiguous identical-state draw batcher (Option A: bind-on-start, append-on-match, flush-on-break) ---

enum { BATCH_VBUF_CAP = 262144, BATCH_MAX_INDICES = 16384, BATCH_MAX_STRIDE = 128, BATCH_MAX_DRAW_VERTS = 256 };
static uint8_t batch_vbuf[BATCH_VBUF_CAP];
static uint32_t batch_ibuf[BATCH_MAX_INDICES];

static struct {
	bool active, indexed;
	const void *fb;
	GLuint program;
	uint64_t vs_id, fs_id;
	GLenum out_mode;
	unsigned stride;
	uint32_t enable_mask;
	uint32_t attrib_offsets[ATTRIBS];
	AttributeFormat attrib_formats[ATTRIBS];
	uint64_t attrib_hash, tex_hash, state_hash;
	BufHash ubo_hash;
	uint32_t vcount, icount, draw_count;
} DB;

static unsigned batch_attrib_bytes(const AttributeFormat *f) {
	switch (f->type) {
	case GL_BYTE:
	case GL_UNSIGNED_BYTE: return f->size;
	case GL_SHORT:
	case GL_UNSIGNED_SHORT:
	case GL_HALF_FLOAT: return (unsigned)f->size * 2u;
	case GL_INT:
	case GL_UNSIGNED_INT:
	case GL_FLOAT: return (unsigned)f->size * 4u;
	case GL_INT_2_10_10_10_REV:
	case GL_UNSIGNED_INT_2_10_10_10_REV: return 4u;
	default: return 0u;
	}
}

static uint64_t batch_tex_hash(const Shader *v, const Shader *f, const DrawTextures *t) {
	uint64_t h = 14695981039346656037ull;
	for (int i = 0; i < v->texture_count; i++) {
		h = (h ^ (uint64_t)(uintptr_t)t->texture[0][i]) * 1099511628211ull;
		h = (h ^ (uint64_t)t->sampler[0][i]) * 1099511628211ull;
	}
	h ^= 0x9e3779b97f4a7c15ull;
	for (int i = 0; i < f->texture_count; i++) {
		h = (h ^ (uint64_t)(uintptr_t)t->texture[1][i]) * 1099511628211ull;
		h = (h ^ (uint64_t)t->sampler[1][i]) * 1099511628211ull;
	}
	return h;
}

static BufHash batch_ubo_hash(const Shader *v, const Shader *f) {
	uint64_t h0 = 0x9e3779b97f4a7c15ull, h1 = 0xbf58476d1ce4e5b9ull;
	const Shader *stages[2] = {v, f};
	static const int stage_id[2] = {VERTEX, FRAGMENT};
	for (int s = 0; s < 2; s++) {
		const Shader *sh = stages[s];
		for (int i = 0; i < sh->uniform_count; i++) {
			const UniformUse *use = &sh->uniforms[i];
			int index = use->index - FIRST_GAME_CBUF;
			uint64_t tag = ((uint64_t)s << 48) | ((uint64_t)(unsigned)use->index << 32) | (uint64_t)use->bytes;
			h0 = (h0 ^ tag) * 0x100000001b3ull;
			if (index >= 0 && index < UNIFORM_SLOTS && S.uniforms[stage_id[s]][index].address) {
				const BufferRange *r = &S.uniforms[stage_id[s]][index];
				size_t size = r->size < use->bytes ? r->size : use->bytes;
				BufHash bh = buf_hash((const void *)(uintptr_t)r->address, size);
				h0 = (h0 ^ bh.h0 ^ (uint64_t)size) * 0x100000001b3ull;
				h1 = (h1 ^ bh.h1 ^ ((uint64_t)size << 17)) * 0x100000001b3ull;
			} else {
				h1 = (h1 ^ 0xdeadbeef00000001ull ^ tag) * 1099511628211ull;
			}
		}
	}
	return (BufHash){h0, h1};
}

static uint64_t batch_state_hash(void) {
	struct {
		uint32_t channel_masks;
		ColorState color;
		BlendState blend[TARGETS];
		float blend_color[4];
		DepthStencilState depth_stencil;
		uint32_t stencil_mask[2], stencil_ref[2], stencil_value_mask[2];
		PolygonState polygon;
		float polygon_offset[3];
		MultisampleState multisample;
		float viewport[4], depth_range[2];
		int32_t scissor[4];
		uint32_t has_scissor;
	} snap;
	memset(&snap, 0, sizeof snap);
	snap.channel_masks = S.channel_masks;
	snap.color = S.color;
	memcpy(snap.blend, S.blend, sizeof S.blend);
	memcpy(snap.blend_color, S.blend_color, sizeof S.blend_color);
	snap.depth_stencil = S.depth_stencil;
	memcpy(snap.stencil_mask, S.stencil_mask, sizeof S.stencil_mask);
	memcpy(snap.stencil_ref, S.stencil_ref, sizeof S.stencil_ref);
	memcpy(snap.stencil_value_mask, S.stencil_value_mask, sizeof S.stencil_value_mask);
	snap.polygon = S.polygon;
	memcpy(snap.polygon_offset, S.polygon_offset, sizeof S.polygon_offset);
	snap.multisample = S.multisample;
	memcpy(snap.viewport, S.viewport, sizeof S.viewport);
	memcpy(snap.depth_range, S.depth_range, sizeof S.depth_range);
	if (S.has_scissor) memcpy(snap.scissor, S.scissor, sizeof S.scissor);
	snap.has_scissor = S.has_scissor ? 1u : 0u;
	BufHash bh = buf_hash(&snap, sizeof snap);
	return bh.h0 ^ bh.h1;
}

static inline uint32_t batch_read_index(const void *base, unsigned index_type, unsigned k) {
	if (index_type == 0) return ((const uint8_t *)base)[k];
	if (index_type == 1) return ((const uint16_t *)base)[k];
	return ((const uint32_t *)base)[k];
}

static void batch_flush(void) {
	if (!DB.active) return;
	DB.active = false;
	if (!DB.vcount || (DB.indexed && !DB.icount)) return;
	double began = profile_begin();
	size_t vbytes = (size_t)DB.vcount * DB.stride;
	size_t ibytes = DB.indexed ? (size_t)DB.icount * sizeof(uint32_t) : 0;
	ring_ensure(&vertex_ring, vbytes + ibytes + 256);
	size_t vat = ring_take(&vertex_ring, vbytes, 16);
	memcpy(vertex_ring.map + vat, batch_vbuf, vbytes);
	size_t iat = 0;
	if (DB.indexed) {
		iat = ring_take(&vertex_ring, ibytes, 4);
		memcpy(vertex_ring.map + iat, batch_ibuf, ibytes);
		gl_bind_ebo(vertex_ring.buffer);
	}
	for (unsigned n = 0; n < ATTRIBS; n++) {
		if (!(DB.enable_mask >> n & 1)) continue;
		const AttributeFormat *fmt = &DB.attrib_formats[n];
		const void *pointer = (const void *)(vat + DB.attrib_offsets[n]);
		AttribShadow *as = &GL.attribs[n];
		if (!as->valid || as->buffer != vertex_ring.buffer || as->pointer != pointer || as->stride != (GLsizei)DB.stride ||
			as->type != fmt->type || as->size != fmt->size || as->type_class != fmt->type_class || as->normalized != fmt->normalized) {
			gl_bind_vbo(vertex_ring.buffer);
			if (fmt->type_class == TYPE_FLOAT) gl.VertexAttribPointer(n, fmt->size, fmt->type, fmt->normalized, (GLsizei)DB.stride, pointer);
			else gl.VertexAttribIPointer(n, fmt->size, fmt->type, (GLsizei)DB.stride, pointer);
			as->buffer = vertex_ring.buffer;
			as->pointer = pointer;
			as->stride = (GLsizei)DB.stride;
			as->type = fmt->type;
			as->size = fmt->size;
			as->type_class = fmt->type_class;
			as->normalized = fmt->normalized;
		}
		if (!as->valid || as->divisor != 0) {
			gl.VertexAttribDivisor(n, 0);
			as->divisor = 0;
		}
		as->valid = true;
	}
	for (unsigned n = 0; n < ATTRIBS; n++) {
		if ((DB.enable_mask ^ enabled_attributes) >> n & 1) {
			if (DB.enable_mask >> n & 1) gl.EnableVertexAttribArray(n);
			else gl.DisableVertexAttribArray(n);
		}
	}
	enabled_attributes = DB.enable_mask;
	profile_end(P_VERTEX, began);

	began = profile_begin();
	if (DB.indexed) gl.DrawElements(DB.out_mode, (GLsizei)DB.icount, GL_UNSIGNED_INT, (const void *)iat);
	else gl.DrawArrays(DB.out_mode, 0, (GLsizei)DB.vcount);
	profile_end(P_DRAW, began);
	G.gl_draws++;
	check("a batched draw");
}

static bool batch_overlaps_gpu_written(uint64_t address, size_t size) {
	if (!gpu_written_count || !address || !size) return false;
	for (unsigned i = 0; i < GPU_WRITTEN_MAX; i++) {
		const GpuWritten *gw = &gpu_written[i];
		if (gw->valid && address < gw->address + gw->size && gw->address < address + size) return true;
	}
	return false;
}

static bool batch_try_draw(const Shader *v, const Shader *f, const Draw *d, const DrawTextures *textures, const Pipeline *p, const AttributeFormat formats[ATTRIBS]) {
	if (!G.draw_batch || G.debug || G.dump_dir || prof.mode == PROFILE_DRAW) return false;
	if (d->instances != 1 || d->base_vertex != 0 || d->base_instance != 0) return false;
	if (v->uses_vertex_id || v->storage_count || f->storage_count) return false;
	bool is_lines = d->mode == 1 && !d->indices && d->count >= 2 && (d->count & 1) == 0;
	bool is_tris = (d->mode == 4 || d->mode == 5) && d->count >= 3;
	if (!is_lines && !is_tris) return false;

	int stream0 = -1;
	uint32_t enable = 0;
	for (unsigned n = 0; n < ATTRIBS; n++) {
		if (!formats[n].known) continue;
		const VertexAttribState *a = &S.attribs[n];
		if (a->stream >= STREAMS || a->stream >= S.stream_count || !S.vertex_buffers[a->stream].address) return false;
		if (stream0 < 0) stream0 = (int)a->stream;
		else if ((int)a->stream != stream0) return false;
		enable |= 1u << n;
	}
	if (stream0 < 0 || !enable) return false;
	if (S.streams[stream0].divisor != 0) return false;
	unsigned stride = (unsigned)S.streams[stream0].stride;
	if (stride == 0 || stride > BATCH_MAX_STRIDE) return false;
	uint64_t ahash = ((uint64_t)enable << 32) | stride;
	for (unsigned n = 0; n < ATTRIBS; n++) {
		if (!(enable >> n & 1)) continue;
		unsigned ab = batch_attrib_bytes(&formats[n]);
		if (!ab || S.attribs[n].offset + ab > stride) return false;
		uint64_t tag = ((uint64_t)n << 48) | ((uint64_t)S.attribs[n].offset << 32) | ((uint64_t)formats[n].type << 12) |
					   ((uint64_t)formats[n].size << 4) | ((uint64_t)formats[n].type_class << 1) | (uint64_t)formats[n].normalized;
		ahash = (ahash ^ tag) * 1099511628211ull;
	}

	const BufferRange *range = &S.vertex_buffers[stream0];
	unsigned min, max;
	static const unsigned index_bytes[] = {1, 2, 4};
	if (d->indices) {
		if (gpu_written_count && batch_overlaps_gpu_written(d->indices, (size_t)d->count * index_bytes[d->index_type])) return false;
		BufHash idx_hash;
		index_minmax_get(d->indices, d->count, d->index_type, index_bytes[d->index_type], &min, &max, &idx_hash);
	} else {
		if (d->first < 0) return false;
		min = (unsigned)d->first;
		max = (unsigned)d->first + d->count - 1;
	}
	uint32_t vadd = max - min + 1;
	if (vadd == 0 || vadd > BATCH_MAX_DRAW_VERTS) return false;
	size_t vlow = (size_t)min * stride;
	size_t vbytes_add = (size_t)vadd * stride;
	if (vlow + vbytes_add > range->size || vbytes_add > BATCH_VBUF_CAP) return false;
	if (gpu_written_count) {
		if (batch_overlaps_gpu_written(range->address + vlow, vbytes_add)) return false;
		const Shader *stages[2] = {v, f};
		static const int stage_id[2] = {VERTEX, FRAGMENT};
		for (int s = 0; s < 2; s++) {
			for (int i = 0; i < stages[s]->uniform_count; i++) {
				const UniformUse *use = &stages[s]->uniforms[i];
				int idx = use->index - FIRST_GAME_CBUF;
				if (idx >= 0 && idx < UNIFORM_SLOTS && S.uniforms[stage_id[s]][idx].address) {
					const BufferRange *r = &S.uniforms[stage_id[s]][idx];
					size_t sz = r->size < use->bytes ? r->size : use->bytes;
					if (batch_overlaps_gpu_written(r->address, sz)) return false;
				}
			}
		}
	}

	uint32_t iadd_max = is_lines ? 0 : (d->mode == 4 ? (d->count / 3) * 3 : (d->count - 2) * 3);
	if (iadd_max > BATCH_MAX_INDICES) return false;

	GLenum out_mode = is_lines ? GL_LINES : GL_TRIANGLES;
	uint64_t th = batch_tex_hash(v, f, textures);
	BufHash uh = batch_ubo_hash(v, f);
	uint64_t sh = (DB.active && dirty_state == 0) ? DB.state_hash : batch_state_hash();

	bool matches = DB.active && DB.fb == current_framebuffer && DB.program == p->program &&
		DB.vs_id == v->id && DB.fs_id == f->id && DB.out_mode == out_mode &&
		DB.stride == stride && DB.attrib_hash == ahash && DB.tex_hash == th &&
		DB.ubo_hash.h0 == uh.h0 && DB.ubo_hash.h1 == uh.h1 && DB.state_hash == sh &&
		(size_t)(DB.vcount + vadd) * stride <= BATCH_VBUF_CAP &&
		(!DB.indexed || DB.icount + iadd_max <= BATCH_MAX_INDICES);

	if (!matches) {
		batch_flush();
		double began = profile_begin();
		if (current_program != p->program) gl.UseProgram(current_program = p->program);
		apply_state();
		profile_end(P_STATE, began);

		began = profile_begin();
		{
			size_t need_u = 0;
			for (int i = 0; i < v->uniform_count; i++) need_u += v->uniforms[i].bytes + 256;
			for (int i = 0; i < f->uniform_count; i++) need_u += f->uniforms[i].bytes + 256;
			ring_ensure(&uniform_ring, need_u);
		}
		bind_uniforms(v, 0, VERTEX);
		bind_uniforms(f, 1, FRAGMENT);
		profile_end(P_UNIFORMS, began);

		began = profile_begin();
		bind_textures(v, 0, textures, p->mipcount_loc[0]);
		bind_textures(f, 1, textures, p->mipcount_loc[1]);
		profile_end(P_TEXTURES, began);

		DB.active = true;
		DB.indexed = !is_lines;
		DB.fb = current_framebuffer;
		DB.program = p->program;
		DB.vs_id = v->id;
		DB.fs_id = f->id;
		DB.out_mode = out_mode;
		DB.stride = stride;
		DB.enable_mask = enable;
		for (unsigned n = 0; n < ATTRIBS; n++) {
			if (enable >> n & 1) {
				DB.attrib_offsets[n] = S.attribs[n].offset;
				DB.attrib_formats[n] = formats[n];
			}
		}
		DB.attrib_hash = ahash;
		DB.tex_hash = th;
		DB.ubo_hash = uh;
		DB.state_hash = sh;
		DB.vcount = 0;
		DB.icount = 0;
		DB.draw_count = 0;
	}

	uint32_t base_v = DB.vcount;
	memcpy(batch_vbuf + (size_t)base_v * stride, (const uint8_t *)(uintptr_t)(range->address + vlow), vbytes_add);
	DB.vcount += vadd;

	if (DB.indexed) {
		const void *idx_ptr = (const void *)(uintptr_t)d->indices;
		uint32_t *out = batch_ibuf + DB.icount;
		uint32_t emitted = 0;
		if (d->mode == 4) {
			for (unsigned t = 0; t + 2 < d->count; t += 3) {
				if (d->indices) {
					out[emitted++] = base_v + (batch_read_index(idx_ptr, d->index_type, t) - min);
					out[emitted++] = base_v + (batch_read_index(idx_ptr, d->index_type, t + 1) - min);
					out[emitted++] = base_v + (batch_read_index(idx_ptr, d->index_type, t + 2) - min);
				} else {
					out[emitted++] = base_v + t;
					out[emitted++] = base_v + t + 1;
					out[emitted++] = base_v + t + 2;
				}
			}
		} else {
			for (unsigned t = 0; t + 2 < d->count; t++) {
				uint32_t a, b, c;
				if (d->indices) {
					a = base_v + (batch_read_index(idx_ptr, d->index_type, t) - min);
					b = base_v + (batch_read_index(idx_ptr, d->index_type, t + 1) - min);
					c = base_v + (batch_read_index(idx_ptr, d->index_type, t + 2) - min);
				} else {
					a = base_v + t;
					b = base_v + t + 1;
					c = base_v + t + 2;
				}
				if (a == b || b == c || a == c) continue;
				if ((t & 1) == 0) {
					out[emitted++] = a;
					out[emitted++] = b;
					out[emitted++] = c;
				} else {
					out[emitted++] = b;
					out[emitted++] = a;
					out[emitted++] = c;
				}
			}
		}
		DB.icount += emitted;
	}
	DB.draw_count++;
	if (prof.mode) profile_drawn(current_framebuffer, v->id, f->id, current_framebuffer->width, current_framebuffer->height);
	if (G.batch_stats) batch_record(v, f, d, textures);
	G.draws++;
	G.dump_count++;
	return true;
}

static void draw(const Draw *d) {
	if (!S.program || d->count == 0 || d->instances == 0) return;
	if (S.program->stage_count < 2) {
		G.skipped++;
		return;
	}
	Shader *v = NULL, *f = NULL;
	for (int i = 0; i < S.program->stage_count; i++) {
		Shader *s = shader(S.program->ids[i]);
		if (s->missing) {
			save_missing(s, &S.program->stages[i]);
			G.skipped++;
			return;
		}
		save_missing(s, &S.program->stages[i]);
		if (s->type == GL_VERTEX_SHADER) v = s;
		else if (s->type == GL_FRAGMENT_SHADER) f = s;
		else {
			static bool said;
			complain_once(&said, "a draw uses a stage other than vertex and fragment (shader %016llx)", (unsigned long long)s->id);
			G.unsupported++;
			return;
		}
	}
	if (!v || !f || v->image_count || f->image_count) {
		G.unsupported++;
		return;
	}
	double began = profile_begin();
	Written into;
	unsigned tested;
	if (draw_unseen(f, d, &into, &tested) ||
		(f->targets == 0 && S.depth && !(S.depth_stencil.enables & DEPTH_WRITE) && (S.depth_stencil.enables & STENCIL_TEST) && stencil_target_unread(S.depth))) {
		draw_reads(&into, tested, v, f, d, NULL);
		G.unseen++;
		profile_end(P_TARGETS, began);
		return;
	}
	bool targets = bind_targets();
	profile_end(P_TARGETS, began);
	if (!targets) return;
	if (G.debug) describe_draw(v, f, d);

	DrawTextures textures;
	began = profile_begin();
	find_textures(v, 0, VERTEX, &textures);
	find_textures(f, 1, FRAGMENT, &textures);
	draw_reads(&into, tested, v, f, d, &textures);
	profile_end(P_TEXTURES, began);
	Pipeline key = {.vertex = v->id, .fragment = f->id, .stage = {v, f}};
	memcpy(key.texture_types, textures.types, sizeof key.texture_types);
	AttributeFormat formats[ATTRIBS] = {0};
	for (unsigned n = 0; n < ATTRIBS; n++) {
		if (!(v->attributes >> n & 1) || n >= S.attrib_count) continue;
		formats[n] = attribute_format(S.attribs[n].format);
		if (!formats[n].known) {
			static bool said;
			complain_once(&said, "vertex attribute format %d is not known", S.attribs[n].format);
			G.unsupported++;
			return;
		}
		key.attribute_types |= (uint32_t)formats[n].type_class << 2 * n;
	}
	for (unsigned k = 0; k < TARGETS; k++)
		if (current_targets[k] && current_targets[k]->integer) key.target_types |= (uint32_t)(current_targets[k]->is_signed ? TYPE_INT : TYPE_UINT) << 2 * k;
	began = profile_begin();
	Pipeline *p = pipeline(&key);
	profile_end(P_PIPELINE, began);
	if (p->broken) {
		G.skipped++;
		return;
	}
	if (batch_try_draw(v, f, d, &textures, p, formats)) return;
	batch_flush();

	// Ensure vertex_ring has headroom so an index/stream upload cannot wrap mid-draw and clobber an earlier binding.
	ring_ensure(&vertex_ring, 262144);
	// Vertices min..max of every stream go into the ring or static buffer cache; the draw is rebased to start at min.
	began = profile_begin();
	unsigned min = (unsigned)d->first, max = (unsigned)d->first + d->count - 1;
	GLuint index_buf = vertex_ring.buffer;
	size_t index_at = 0;
	static const unsigned index_bytes[] = {1, 2, 4};
	if (d->indices) {
		unsigned bytes = index_bytes[d->index_type];
		size_t idx_size = (size_t)d->count * bytes;
		if (gpu_written_count) flush_gpu_written_range(d->indices, idx_size);
		BufHash idx_hash;
		index_minmax_get(d->indices, d->count, d->index_type, bytes, &min, &max, &idx_hash);
		if (idx_size >= STATIC_BUF_THRESHOLD || idx_size > vertex_ring.size / 2) {
			index_buf = static_buf_get(GL_ELEMENT_ARRAY_BUFFER, d->indices, idx_size, &idx_hash);
			index_at = 0;
		} else {
			index_buf = vertex_ring.buffer;
			index_at = upload(&vertex_ring, vertex_uploads, d->indices, idx_size, idx_size, 4);
		}
		gl_bind_ebo(index_buf);
	} else if ((size_t)min * 64 < 65536) min = 0; // keeps gl_VertexID what the game's shader expects
	profile_end(P_VERTEX, began);

	began = profile_begin();
	if (current_program != p->program) gl.UseProgram(current_program = p->program);
	apply_state();
	profile_end(P_STATE, began);
	began = profile_begin();
	{
		size_t need_u = 0;
		for (int i = 0; i < v->uniform_count; i++) need_u += v->uniforms[i].bytes + 256;
		for (int i = 0; i < f->uniform_count; i++) need_u += f->uniforms[i].bytes + 256;
		ring_ensure(&uniform_ring, need_u);
	}
	bind_uniforms(v, 0, VERTEX);
	bind_uniforms(f, 1, FRAGMENT);
	profile_end(P_UNIFORMS, began);
	began = profile_begin();
	if (!dedicated_storage) {
		size_t need_s = 0;
		for (int i = 0; i < v->storage_count; i++) {
			bool is_s;
			const BufferRange *r = storage_range(&v->storage[i], VERTEX, &is_s);
			if (!v->storage[i].vertex_texture && r->address && r->size <= storage_ring.size / 2) need_s += r->size + 256;
		}
		for (int i = 0; i < f->storage_count; i++) {
			bool is_s;
			const BufferRange *r = storage_range(&f->storage[i], FRAGMENT, &is_s);
			if (!f->storage[i].vertex_texture && r->address && r->size <= storage_ring.size / 2) need_s += r->size + 256;
		}
		ring_ensure(&storage_ring, need_s);
	}
	bind_storage(v, VERTEX, NULL);
	bind_storage(f, FRAGMENT, NULL);
	profile_end(P_STORAGE, began);
	began = profile_begin();
	bind_textures(v, 0, &textures, p->mipcount_loc[0]);
	bind_textures(f, 1, &textures, p->mipcount_loc[1]);
	profile_end(P_TEXTURES, began);

	began = profile_begin();
	GLuint stream_buf[STREAMS];
	size_t stream_at[STREAMS];
	bool stream_done[STREAMS] = {0};
	uint32_t enable = 0;
	for (unsigned n = 0; n < ATTRIBS; n++) {
		if (!formats[n].known) continue;
		const VertexAttribState *a = &S.attribs[n];
		unsigned stream = a->stream;
		if (stream >= STREAMS || stream >= S.stream_count || !S.vertex_buffers[stream].address) continue;
		const BufferRange *range = &S.vertex_buffers[stream];
		size_t stride = (size_t)S.streams[stream].stride;
		unsigned divisor = (unsigned)S.streams[stream].divisor;
		if (!stream_done[stream]) {
			size_t low = divisor ? (size_t)d->base_instance * stride : (size_t)((int64_t)min + d->base_vertex) * stride;
			size_t count = divisor ? (d->instances + divisor - 1) / divisor : max - min + 1;
			size_t high = low + count * stride + 64; // the last vertex may reach past its stride
			if (stride == 0) low = 0, high = range->size;
			if (high > range->size) high = range->size;
			if (low >= high) continue;
			size_t vlen = high - low;
			uint64_t vaddr = range->address + low;
			GpuWritten *gw = gpu_written_count ? find_gpu_written_covering(vaddr, vlen) : NULL;
			if (gw) {
				stream_buf[stream] = gw->buffer;
				stream_at[stream] = gw->offset + (size_t)(vaddr - gw->address);
			} else {
				if (gpu_written_count) flush_gpu_written_range(vaddr, vlen);
				if (vlen >= STATIC_BUF_THRESHOLD || vlen > vertex_ring.size / 2) {
					stream_buf[stream] = static_buf_get(GL_ARRAY_BUFFER, vaddr, vlen, NULL);
					stream_at[stream] = 0;
				} else {
					stream_buf[stream] = vertex_ring.buffer;
					stream_at[stream] = upload(&vertex_ring, vertex_uploads, vaddr, vlen, vlen, 16);
				}
			}
			stream_done[stream] = true;
		}
		const void *pointer = (const void *)(stream_at[stream] + a->offset);
		AttribShadow *as = &GL.attribs[n];
		if (!as->valid || as->buffer != stream_buf[stream] || as->pointer != pointer || as->stride != (GLsizei)stride ||
			as->type != formats[n].type || as->size != formats[n].size || as->type_class != formats[n].type_class ||
			as->normalized != formats[n].normalized) {
			gl_bind_vbo(stream_buf[stream]);
			if (formats[n].type_class == TYPE_FLOAT) gl.VertexAttribPointer(n, formats[n].size, formats[n].type, formats[n].normalized, (GLsizei)stride, pointer);
			else gl.VertexAttribIPointer(n, formats[n].size, formats[n].type, (GLsizei)stride, pointer);
			as->buffer = stream_buf[stream];
			as->pointer = pointer;
			as->stride = (GLsizei)stride;
			as->type = formats[n].type;
			as->size = formats[n].size;
			as->type_class = formats[n].type_class;
			as->normalized = formats[n].normalized;
		}
		if (!as->valid || as->divisor != divisor) {
			gl.VertexAttribDivisor(n, divisor);
			as->divisor = divisor;
		}
		as->valid = true;
		enable |= 1u << n;
	}
	for (unsigned n = 0; n < ATTRIBS; n++) {
		if ((enable ^ enabled_attributes) >> n & 1) {
			if (enable >> n & 1) gl.EnableVertexAttribArray(n);
			else gl.DisableVertexAttribArray(n);
		}
	}
	enabled_attributes = enable;
	profile_end(P_VERTEX, began);

	static const GLenum index_types[] = {GL_UNSIGNED_BYTE, GL_UNSIGNED_SHORT, GL_UNSIGNED_INT};
	GLenum mode = d->mode <= 6 ? d->mode : GL_TRIANGLES;
	if (d->mode > 6) {
		static bool said;
		complain_once(&said, "primitive type %u is not drawn", d->mode);
		G.unsupported++;
		return;
	}
	began = profile_begin();
	if (d->indices)
		gl.DrawElementsInstancedBaseVertex(mode, (GLsizei)d->count, index_types[d->index_type], (const void *)index_at, (GLsizei)d->instances, -(GLint)min);
	else gl.DrawArraysInstanced(mode, d->first - (GLint)min, (GLsizei)d->count, (GLsizei)d->instances);
	profile_end(P_DRAW, began);
	if (prof.mode) profile_drawn(current_framebuffer, v->id, f->id, current_framebuffer->width, current_framebuffer->height);
	if (G.batch_stats) batch_record(v, f, d, &textures);
	G.draws++;
	G.gl_draws++;
	check("a draw");
	if (G.dump_dir) dump_draw(v, f, d);
	G.dump_count++;
}

// --- compute ---

// Notes what a dispatch of `groups` work groups reads and writes. True when nothing looks at anything it
// writes: it is to be left out. A shader that writes nothing a place is kept for is always run.
// Notes what a dispatch reads and writes, by the textures the game gave: nothing is made or uploaded to find
// out. True when nothing looks at anything it writes.
static bool dispatch_unseen(const Shader *s, const Texture *const *images, const TextureView *views, const unsigned groups[3]) {
	Written into = {0};
	uint64_t reads[DRAWN_WORDS] = {0};
	bool unseen_all = true;
	sampled(s, COMPUTE, reads);
	for (int k = 0; k < DRAWN_WORDS; k++) depth_keep[k] |= reads[k];
	for (int i = 0; i < s->image_count; i++) {
		const Texture *texture = images[i];
		unsigned place = place_of_owner(texture);
		if (!place) {
			into.open = true;
			continue;
		}
		mark(depth_keep, place);
		// Work groups are taken to write every texel they reach, layers and slices included.
		int level = views[i].set & VIEW_LEVELS && views[i].base_level > 0 ? views[i].base_level : 0;
		int layers = texture->shape.target == TARGET_3D ? nvn_level_extent(texture->shape.depth, level) : texture->shape.depth;
		uint64_t across = (uint64_t)groups[0] * s->local[0], down = (uint64_t)groups[1] * s->local[1];
		Reach reach;
		reach_of(&views[i], 0, 0, across > 65535 ? 65535 : (float)across, down > 65535 ? 65535 : (float)down, &reach);
		wrote(place, COLOR_OR_DEPTH, (uint64_t)groups[2] * s->local[2] >= (uint64_t)(layers > 0 ? layers : 1) ? COLOR_OR_DEPTH : 0, &reach, "dispatch");
		mark(reads, place); // a shader can read what it stores to
		into.place[into.count++] = place;
		unseen_all &= unseen(place);
	}
	for (int i = 0; i < s->storage_count; i++) {
		bool is_storage;
		const BufferRange *range = storage_range(&s->storage[i], COMPUTE, &is_storage);
		if (!s->storage[i].written || !is_storage || !range->address || !range->size) continue;
		unsigned place = memory_place(range->address, range->size);
		if (!place) {
			into.open = true;
			continue;
		}
		drawn[place].written = G.presented;
		wrote(place, COLOR_OR_DEPTH, COLOR_OR_DEPTH, NULL, "dispatch");
		into.place[into.count++] = place;
		unseen_all &= unseen(place);
	}
	buffers_read(s, COMPUTE, reads);
	if (G.debug) {
		fprintf(stderr, "  reads places");
		for (unsigned k = 1; k < DRAWN; k++)
			if (reads[k / 64] >> k % 64 & 1) fprintf(stderr, " %u", k);
		fprintf(stderr, ", writes");
		for (unsigned k = 0; k < into.count; k++) fprintf(stderr, " %u", into.place[k]);
		fprintf(stderr, "\n");
	}
	feed(&into, reads);
	if (!into.count || into.open || !unseen_all) return false;
	G.unseen++;
	return true;
}

typedef struct {
	uint64_t id;
	uint64_t texture_types[TYPE_WORDS];
	GLenum image_formats[SHADER_IMAGES];
	GLuint program;
	GLint mipcount_loc[SHADER_TEXTURES];
	bool broken, used;
} ComputePipeline;
enum { COMPUTE_PIPELINES = 256 };
static ComputePipeline compute_pipelines[COMPUTE_PIPELINES];

// What a shader has to say about an image of a GL format. OpenGL ES allows these formats only.
static const struct {
	GLenum format;
	const char *layout, *prefix, *write;
} image_formats[] = {
	{GL_RGBA16F, "rgba16f", "", "uintBitsToFloat(u)"}, {GL_RGBA32F, "rgba32f", "", "uintBitsToFloat(u)"}, {GL_R32F, "r32f", "", "uintBitsToFloat(u)"},
	{GL_RGBA8, "rgba8", "", "uintBitsToFloat(u)"}, {GL_RGBA8_SNORM, "rgba8_snorm", "", "uintBitsToFloat(u)"},
	{GL_RGBA32UI, "rgba32ui", "u", "(u)"}, {GL_RGBA16UI, "rgba16ui", "u", "(u)"}, {GL_RGBA8UI, "rgba8ui", "u", "(u)"}, {GL_R32UI, "r32ui", "u", "(u)"},
	{GL_RGBA32I, "rgba32i", "i", "ivec4(u)"}, {GL_RGBA16I, "rgba16i", "i", "ivec4(u)"}, {GL_RGBA8I, "rgba8i", "i", "ivec4(u)"}, {GL_R32I, "r32i", "i", "ivec4(u)"},
};

static ComputePipeline *compute_pipeline(Shader *s, const uint64_t *texture_types, const GLenum *formats) {
	uint64_t hash = s->id;
	for (int w = 0; w < TYPE_WORDS; w++) hash = (hash ^ texture_types[w]) * 0x100000001b3ull + (texture_types[w] >> 32);
	for (int i = 0; i < s->image_count; i++) hash = hash * 31 + formats[i];
	ComputePipeline *p = &compute_pipelines[hash % COMPUTE_PIPELINES];
	for (unsigned probes = 0; p->used; probes++) {
		if (p->id == s->id && !memcmp(p->texture_types, texture_types, sizeof p->texture_types) &&
			!memcmp(p->image_formats, formats, (size_t)s->image_count * sizeof *formats))
			return p;
		if (probes == COMPUTE_PIPELINES) rt_die("gpu: more than %d compute programs", COMPUTE_PIPELINES);
		p = p + 1 == compute_pipelines + COMPUTE_PIPELINES ? compute_pipelines : p + 1;
	}
	*p = (ComputePipeline){.id = s->id, .used = true, .broken = true};
	double compile_began = G.compile_log ? profile_now() : 0;
	memcpy(p->texture_types, texture_types, sizeof p->texture_types);
	memcpy(p->image_formats, formats, (size_t)s->image_count * sizeof *formats);
	Text defines = {0};
	text_add(&defines, "%s", "");
	texture_defines(&defines, s, texture_types);
	for (int i = 0; i < s->image_count; i++) {
		unsigned k = 0;
		while (k < sizeof image_formats / sizeof image_formats[0] && image_formats[k].format != formats[i]) k++;
		if (k == sizeof image_formats / sizeof image_formats[0]) {
			fprintf(stderr, "gpu: compute shader %016llx stores to an image of GL format 0x%04x, which a shader cannot\n", (unsigned long long)s->id, formats[i]);
			free(defines.text);
			return p;
		}
		const char *name = s->images[i].name;
		text_add(&defines, "#define IF_%s %s\n#define IT_%s %simage%dD\n#define IW_%s(u) %s\n", name, image_formats[k].layout, name, image_formats[k].prefix,
				 s->images[i].dimensions, name, image_formats[k].write);
	}
	GLuint program = 0;
	uint64_t ch0 = 0, ch1 = 0;
	if (G.use_program_cache) {
		BufHash dh = shader_cache_hash(defines.text, defines.size);
		ch0 = G.cache_driver_hash ^ (s->id * 0x9e3779b97f4a7c15ull) ^ dh.h0 ^ text_hash(s);
		ch1 = (s->id * 0xc2b2ae3d27d4eb4full) ^ dh.h1;
		program = prog_cache_load('c', ch0, ch1);
	}
	if (!program) {
		GLuint shader_name = compile(s, defines.text);
		free(defines.text);
		if (!shader_name) return p;
		program = gl.CreateProgram();
		if (G.use_program_cache && pb_ProgramParameteri) pb_ProgramParameteri(program, GL_PROGRAM_BINARY_RETRIEVABLE_HINT, GL_TRUE);
		gl.AttachShader(program, shader_name);
		bool lprof = gpu_load_prof_enabled();
		uint64_t t_lnk = lprof ? gpu_now_us() : 0;
		gl.LinkProgram(program);
		gl.DeleteShader(shader_name);
		GLint ok = 0;
		gl.GetProgramiv(program, GL_LINK_STATUS, &ok);
		if (lprof) gpu_load_prof.link_us += gpu_now_us() - t_lnk;
		if (!ok) {
			char log[2048];
			gl.GetProgramInfoLog(program, sizeof log, NULL, log);
			fprintf(stderr, "gpu: compute shader %016llx does not link:\n%s\n", (unsigned long long)s->id, log);
			gl.DeleteProgram(program);
			return p;
		}
		if (G.use_program_cache) prog_cache_save('c', ch0, ch1, program);
	} else {
		free(defines.text);
	}
	batch_flush();
	gl.UseProgram(current_program = program);
	char name[64];
	for (int i = 0; i < s->uniform_count; i++) {
		snprintf(name, sizeof name, "%s_cb%d", s->prefix, s->uniforms[i].index);
		GLuint block = gl.GetUniformBlockIndex(program, name);
		if (block != GL_INVALID_INDEX) gl.UniformBlockBinding(program, block, (GLuint)i);
	}
	for (int i = 0; i < s->texture_count; i++) {
		if (s->textures[i].mip_count) {
			snprintf(name, sizeof name, "mipcount_%s", s->textures[i].name);
			p->mipcount_loc[i] = gl.GetUniformLocation(program, name);
		} else p->mipcount_loc[i] = -1;
		GLint location = gl.GetUniformLocation(program, s->textures[i].name);
		if (location >= 0) gl.Uniform1i(location, i);
	}
	// The images' units are in the shader text: the nth image the shader names is on unit n.
	p->program = program;
	p->broken = false;
	G.compiled_progs++;
	if (G.compile_log) {
		double ms = profile_now() - compile_began;
		fprintf(stderr, "COMPILE frame=%lu cs=%016llx ms=%.2f total_progs=%u rt=0x0\n",
				G.presented, (unsigned long long)s->id, ms, G.compiled_progs);
	}
	check("building a compute program");
	return p;
}

// The game resolves its counter samples with a small compute shader of its own (it is in the program, not in the
// shader packs): the second 8 bytes of each 16 byte sample go to an array of 8 byte values. It binds all of a pool
// of 19 MB as the array, of which a few words are written, and running it on the GPU has all that memory go up and
// come back every frame. Both buffers are the game's memory here, so the copy is made there. False when the
// buffers are not as expected: the shader is run as any other then.
static const uint64_t RESOLVE_COUNTERS = 0x7f2dc8930f74cde3ull;

static bool resolve_counters(const Shader *s, unsigned groups) {
	enum { GROUP = 32, SAMPLE = 16, VALUE = 8 };
	if (s->storage_count != 2 || s->uniform_count != 1 || s->image_count || s->texture_count) return false;
	bool is_storage;
	const BufferRange *from = storage_range(&s->storage[0], COMPUTE, &is_storage);
	if (!is_storage) return false;
	const BufferRange *to = storage_range(&s->storage[1], COMPUTE, &is_storage);
	int index = s->uniforms[0].index - FIRST_GAME_CBUF;
	if (!is_storage || index < 0 || index >= UNIFORM_SLOTS) return false;
	const BufferRange *limit = &S.uniforms[COMPUTE][index];
	if (!from->address || !to->address || !limit->address || limit->size < 4) return false;
	uint32_t count;
	memcpy(&count, (const void *)(uintptr_t)limit->address, sizeof count);
	if (count > (uint64_t)groups * GROUP) count = groups * GROUP;
	if ((uint64_t)count * SAMPLE > from->size || (uint64_t)count * VALUE > to->size) return false;
	if (!count) return true;
	if (gpu_written_count) {
		flush_gpu_written_range(from->address, (size_t)count * SAMPLE);
		flush_gpu_written_range(to->address, (size_t)count * VALUE);
	}
	const uint8_t *samples = (const uint8_t *)(uintptr_t)from->address;
	uint8_t *values = (uint8_t *)(uintptr_t)to->address;
	for (uint32_t i = 0; i < count; i++) memcpy(values + (size_t)i * VALUE, samples + (size_t)i * SAMPLE + VALUE, VALUE);
	invalidate_upload_range(to->address, (size_t)count * VALUE);
	return true;
}

// Runs a compute shader over x * y * z work groups. What it writes to storage buffers goes back to the game's
// memory, where every later use of that memory finds it; images it stores to are textures drawn on the GPU.
static void dispatch(unsigned x, unsigned y, unsigned z) {
	batch_flush();
	if (!S.program || S.program->stage_count != 1 || !x || !y || !z) return;
	Shader *s = shader(S.program->ids[0]);
	if (s->missing) {
		save_missing(s, &S.program->stages[0]);
		G.skipped++;
		return;
	}
	if (s->type != GL_COMPUTE_SHADER) {
		G.unsupported++;
		return;
	}
	if (s->id == RESOLVE_COUNTERS && resolve_counters(s, x)) return;
	if (G.skip_compute && s->id == G.skip_compute) return;
	DrawTextures textures;
	if (G.debug) {
		fprintf(stderr, "DISPATCH %016llx %ux%ux%u images:", (unsigned long long)s->id, x, y, z);
		for (int i = 0; i < IMAGE_SLOTS; i++) fprintf(stderr, " %x", S.images[COMPUTE][i]);
		fprintf(stderr, " shader:");
		for (int i = 0; i < s->image_count; i++) fprintf(stderr, " %d", s->images[i].slot);
		fprintf(stderr, " textures:");
		for (int i = 0; i < s->texture_count; i++) fprintf(stderr, " %d", s->textures[i].texture);
		fprintf(stderr, "\n");
	}
	check("commands before compute");
	const Texture *stored[SHADER_IMAGES] = {0};
	GpuTexture *images[SHADER_IMAGES] = {0};
	TextureView views[SHADER_IMAGES] = {0};
	GLenum formats[SHADER_IMAGES] = {0};
	for (int i = 0; i < s->image_count; i++) {
		uint32_t handle = S.images[COMPUTE][s->images[i].slot & (IMAGE_SLOTS - 1)];
		if (G.debug) fprintf(stderr, "IMAGE slot=%d handle=%x pool=%p count=%d\n", s->images[i].slot, handle, (void *)S.queue->texture_pool, S.queue->texture_pool ? S.queue->texture_pool->count : -1);
		stored[i] = nvn_lookup_texture(S.queue->texture_pool, handle & NO_TEXTURE, &views[i]);
		if (!stored[i]) {
			static bool said;
			complain_once(&said, "compute shader %016llx stores to image slot %d, where nothing is bound", (unsigned long long)s->id, s->images[i].slot);
			G.unsupported++;
			return;
		}
	}
	// A dispatch nothing looks at leaves its images as they are: one that was let go of is not made again.
	if (dispatch_unseen(s, stored, views, (unsigned[3]){x, y, z})) return;
	settle_gpu_written(true);
	for (int i = 0; i < s->image_count; i++) {
		images[i] = gputex_get(stored[i]);
		if (!images[i]) {
			static bool said;
			complain_once(&said, "compute shader %016llx stores to image slot %d, where nothing usable is bound", (unsigned long long)s->id, s->images[i].slot);
			G.unsupported++;
			return;
		}
		formats[i] = images[i]->internal_format;
	}
	find_textures(s, 0, COMPUTE, &textures);
	check("compute texture lookup");
	ComputePipeline *p = compute_pipeline(s, textures.types[0], formats);
	if (p->broken) {
		G.skipped++;
		return;
	}
	if (current_program != p->program) gl.UseProgram(current_program = p->program);
	{
		size_t need_u = 0;
		for (int i = 0; i < s->uniform_count; i++) need_u += s->uniforms[i].bytes + 256;
		ring_ensure(&uniform_ring, need_u);
	}
	bind_uniforms(s, 0, COMPUTE);
	check("compute uniforms");
	if (!dedicated_storage) {
		size_t need_s = 0;
		for (int i = 0; i < s->storage_count; i++) {
			bool is_s;
			const BufferRange *r = storage_range(&s->storage[i], COMPUTE, &is_s);
			if (!s->storage[i].vertex_texture && r->address && r->size <= storage_ring.size / 2) need_s += r->size + 256;
		}
		ring_ensure(&storage_ring, need_s);
	}
	StorageBound bound;
	bind_storage(s, COMPUTE, &bound);
	check("compute storage buffers");
	if (G.debug)
		for (int i = 0; i < s->storage_count; i++) {
			bool is_storage;
			const BufferRange *range = storage_range(&s->storage[i], COMPUTE, &is_storage);
			fprintf(stderr, "  %s %llx+%zu\n", s->storage[i].written && is_storage ? "writes" : "takes", (unsigned long long)range->address, (size_t)range->size);
		}
	for (int i = 0; i < s->image_count; i++) {
		GpuTexture *g = images[i];
		// What the memory holds is what texels the shader leaves alone keep.
		if (!g->gpu_written) gputex_sync(g);
		g->gpu_written = true;
		g->dirty = false;
		gl.BindImageTexture((GLuint)i, g->name, view_level(g, &views[i]), GL_TRUE, 0, GL_WRITE_ONLY, g->internal_format);
	}
	// Uploading an image can replace the active unit's texture binding.
	shadow_invalidate_active_tex();
	check("compute images");
	bind_textures(s, 0, &textures, p->mipcount_loc);
	check("compute samplers");
	gl.DispatchCompute(x, y, z);
	if (G.check_errors) {
		for (GLenum err; (err = gl.GetError()) != GL_NO_ERROR;)
			fprintf(stderr, "gpu: GL error 0x%04x dispatching %016llx %ux%ux%u\n", err, (unsigned long long)s->id, x, y, z);
	}
	GLbitfield barriers = GL_SHADER_STORAGE_BARRIER_BIT | GL_VERTEX_ATTRIB_ARRAY_BARRIER_BIT | GL_ELEMENT_ARRAY_BARRIER_BIT |
						  GL_UNIFORM_BARRIER_BIT | GL_COMMAND_BARRIER_BIT | GL_BUFFER_UPDATE_BARRIER_BIT;
	if (s->image_count) barriers |= GL_SHADER_IMAGE_ACCESS_BARRIER_BIT | GL_TEXTURE_FETCH_BARRIER_BIT;
	gl.MemoryBarrier(barriers);
	check("compute memory barrier");
	bool wrote = false;
	for (int i = 0; i < s->storage_count; i++) {
		const BufferRange *range = bound.range[i];
		if (!range) continue;
		wrote = true;
		GLuint buf = bound.dedicated[i] ? bound.dedicated[i] : storage_ring.buffer;
		if (G.debug) fprintf(stderr, "WRITTEN %016llx %llx+%llu\n", (unsigned long long)s->id, (unsigned long long)range->address, (unsigned long long)range->size);
		record_gpu_written(range->address, range->size, buf, bound.at[i], storage_ring.generation, bound.dedicated[i] == 0);
		invalidate_upload_range(range->address, range->size);
	}
	if (wrote) gputex_memory_epoch(++G.gputex_epoch);
	G.dispatches++;
	check("a compute dispatch");
}

// --- clears and copies ---

static void clear_color(unsigned index, const uint64_t *payload) {
	batch_flush();
	if (index >= TARGETS) return;
	if (G.debug) fprintf(stderr, "CLEAR color %u mask=%x scissor=%d:%d,%d,%d,%d\n", index, (unsigned)payload[0], S.has_scissor, S.scissor[0], S.scissor[1], S.scissor[2], S.scissor[3]);
	if (clear_unseen(index < S.color_count ? S.colors[index] : NULL, &S.color_views[index], COLOR_OR_DEPTH, (payload[0] & 15) == 15 ? COLOR_OR_DEPTH : 0)) return;
	if (!bind_targets() || !current_targets[index]) return;
	const GpuTexture *g = current_targets[index];
	unsigned mask = (unsigned)payload[0] & 15;
	float rgba[4];
	memcpy(rgba, payload + 1, sizeof rgba);
	if (!GL.valid || GL.color_mask[index] != mask) {
		gl.ColorMaski(index, mask & 1, mask >> 1 & 1, mask >> 2 & 1, mask >> 3 & 1);
		GL.color_mask[index] = (uint8_t)mask;
		dirty_state |= DIRTY_MASK;
	}
	if (!GL.valid || GL.cap_scissor != S.has_scissor) {
		set(GL_SCISSOR_TEST, S.has_scissor);
		GL.cap_scissor = S.has_scissor;
	}
	if (S.has_scissor && (!GL.valid || memcmp(GL.sc, S.scissor, sizeof GL.sc))) {
		gl.Scissor(S.scissor[0], S.scissor[1], S.scissor[2], S.scissor[3]);
		memcpy(GL.sc, S.scissor, sizeof GL.sc);
	}
	if (!g->integer) gl.ClearBufferfv(GL_COLOR, (GLint)index, rgba);
	else if (g->is_signed) gl.ClearBufferiv(GL_COLOR, (GLint)index, (GLint[]){(GLint)rgba[0], (GLint)rgba[1], (GLint)rgba[2], (GLint)rgba[3]});
	else gl.ClearBufferuiv(GL_COLOR, (GLint)index, (GLuint[]){(GLuint)rgba[0], (GLuint)rgba[1], (GLuint)rgba[2], (GLuint)rgba[3]});
	G.clears++;
	check("a color clear");
}

static void clear_depth_stencil(uint32_t depth_mask, const uint64_t *payload) {
	batch_flush();
	if (!S.depth) return;
	int fmt = S.depth->shape.format;
	bool has_depth = fmt >= 50 && fmt <= 54;
	bool has_stencil = fmt == 49 || fmt == 53 || fmt == 54;
	if (!has_depth && !has_stencil) return;
	float depth;
	uint32_t bits = (uint32_t)payload[0];
	memcpy(&depth, &bits, sizeof depth);
	GLint stencil = (GLint)(payload[0] >> 32);
	uint32_t stencil_mask = (uint32_t)payload[1];
	if (G.debug)
		fprintf(stderr, "CLEAR depth fmt=%d depth_mask=%u stencil_mask=%x scissor=%d:%d,%d,%d,%d\n", fmt, depth_mask, stencil_mask, S.has_scissor, S.scissor[0],
				S.scissor[1], S.scissor[2], S.scissor[3]);
	bool clears_depth = has_depth && depth_mask, clears_stencil = has_stencil && stencil_mask;
	if (!clears_depth && !clears_stencil) return;
	unsigned parts = (clears_depth ? COLOR_OR_DEPTH : 0) | (clears_stencil ? STENCIL : 0);
	if (clear_unseen(S.depth, &S.depth_view, parts, (stencil_mask & 0xff) == 0xff ? parts : parts & ~(unsigned)STENCIL)) return;
	if (clears_stencil && !clears_depth && stencil_target_unread(S.depth)) {
		G.unseen++;
		return;
	}
	if (!bind_targets() || !current_targets[TARGETS]) return;
	if (!GL.valid || GL.cap_scissor != S.has_scissor) {
		set(GL_SCISSOR_TEST, S.has_scissor);
		GL.cap_scissor = S.has_scissor;
	}
	if (S.has_scissor && (!GL.valid || memcmp(GL.sc, S.scissor, sizeof GL.sc))) {
		gl.Scissor(S.scissor[0], S.scissor[1], S.scissor[2], S.scissor[3]);
		memcpy(GL.sc, S.scissor, sizeof GL.sc);
	}
	if (clears_depth) {
		if (!GL.valid || !GL.depth_mask) {
			gl.DepthMask(GL_TRUE);
			GL.depth_mask = true;
			dirty_state |= DIRTY_DEPTH;
		}
		gl.ClearBufferfv(GL_DEPTH, 0, &depth);
	}
	if (clears_stencil) {
		if (!GL.valid || GL.stencil_wmask[0] != stencil_mask || GL.stencil_wmask[1] != stencil_mask) {
			gl.StencilMaskSeparate(GL_FRONT_AND_BACK, stencil_mask);
			GL.stencil_wmask[0] = GL.stencil_wmask[1] = stencil_mask;
			dirty_state |= DIRTY_STENCIL;
		}
		gl.ClearBufferiv(GL_STENCIL, 0, &stencil);
	}
	G.clears++;
	check("a depth clear");
}

static void copy_texture_blit(const GpuTexture *src, int sl, const TextureView *sv, const CopyRegion *sb, int sz,
							  const GpuTexture *dst, int dl, const TextureView *dv, const CopyRegion *db, int dz, int depth) {
	int sv_lvl = sv->set & VIEW_LEVELS ? sv->base_level : 0;
	int dv_lvl = dv->set & VIEW_LEVELS ? dv->base_level : 0;
	int sgw = nvn_level_extent(src->owner->shape.width, sv_lvl);
	int sgh = nvn_level_extent(src->owner->shape.height, sv_lvl);
	int dgw = nvn_level_extent(dst->owner->shape.width, dv_lvl);
	int dgh = nvn_level_extent(dst->owner->shape.height, dv_lvl);
	int dw = dst->width >> dl;
	int dh = dst->height >> dl;
	if (!dw) dw = 1;
	if (!dh) dh = 1;
	float u0 = sgw > 0 ? (float)sb->box[0] / (float)sgw : 0.0f;
	float v0 = sgh > 0 ? (float)sb->box[1] / (float)sgh : 0.0f;
	float uw = sgw > 0 ? (float)sb->box[3] / (float)sgw : 1.0f;
	float vh = sgh > 0 ? (float)sb->box[4] / (float)sgh : 1.0f;
	int dx = dgw > 0 ? (int)((int64_t)db->box[0] * dw / dgw) : db->box[0];
	int dy = dgh > 0 ? (int)((int64_t)db->box[1] * dh / dgh) : db->box[1];
	int dww = dgw > 0 ? (int)((int64_t)sb->box[3] * dw / dgw) : sb->box[3];
	int dhh = dgh > 0 ? (int)((int64_t)sb->box[4] * dh / dgh) : sb->box[4];
	if (dww < 1) dww = 1;
	if (dhh < 1) dhh = 1;

	invalidate_current_depth();
	gl.BindFramebuffer(GL_FRAMEBUFFER, G.copy_fbo);
	current_framebuffer = NULL;
	gl.Disable(GL_SCISSOR_TEST);
	gl.Disable(GL_DEPTH_TEST);
	gl.Disable(GL_STENCIL_TEST);
	gl.Disable(GL_CULL_FACE);
	gl.Disable(GL_BLEND);
	gl.Disable(GL_SAMPLE_ALPHA_TO_COVERAGE);
	gl.ColorMask(1, 1, 1, 1);
	gl.Viewport(dx, dy, dww, dhh);
	bool is_array = src->target == GL_TEXTURE_2D_ARRAY;
	GLuint prog = is_array ? G.copy_program_2da : G.copy_program_2d;
	gl.UseProgram(current_program = prog);
	gl.Uniform4f(is_array ? G.copy_2da_crop : G.copy_2d_crop, u0, v0, uw, vh);
	gl.ActiveTexture(GL_TEXTURE0);
	gl.BindTexture(src->target, src->name);
	gl.TexParameteri(src->target, GL_TEXTURE_BASE_LEVEL, sl);
	gl.TexParameteri(src->target, GL_TEXTURE_MAX_LEVEL, sl);
	gl.BindSampler(0, src->srgb == dst->srgb ? G.copy_sampler : G.copy_sampler_srgb);
	for (unsigned n = 0; n < ATTRIBS; n++)
		if (enabled_attributes >> n & 1) gl.DisableVertexAttribArray(n);
	enabled_attributes = 0;
	GLenum draw_buf = GL_COLOR_ATTACHMENT0;
	gl.DrawBuffers(1, &draw_buf);
	for (int z = 0; z < depth; z++) {
		attach(GL_COLOR_ATTACHMENT0, dst, dl, dz + z);
		if (is_array) gl.Uniform1f(G.copy_2da_layer, (float)(sz + z));
		gl.DrawArrays(GL_TRIANGLES, 0, 3);
	}
	gl.TexParameteri(src->target, GL_TEXTURE_BASE_LEVEL, 0);
	gl.TexParameteri(src->target, GL_TEXTURE_MAX_LEVEL, src->levels - 1);
	shadow_invalidate_all();
}

static void copy_texture(uint32_t flags, const uint64_t *payload) {
	batch_flush();
	(void)flags;
	const uint64_t *to = payload + TARGET_WORDS + REGION_WORDS;
	const Texture *from_texture = (const Texture *)(uintptr_t)payload[0], *to_texture = (const Texture *)(uintptr_t)to[0];
	if (!from_texture || !to_texture) return;
	TextureView sv, dv;
	CopyRegion sb, db;
	memcpy(&sv, payload + 1, sizeof sv);
	memcpy(&dv, to + 1, sizeof dv);
	memcpy(&sb, payload + TARGET_WORDS, sizeof sb);
	memcpy(&db, to + TARGET_WORDS, sizeof db);
	// A copy of something drawn makes its destination something drawn. One that nothing looks at is left
	// out before either texture is made: what the renderer let go of stays gone.
	unsigned src_place = find_drawn_owner(from_texture);
	if (src_place) mark(depth_keep, src_place);
	Written into = {.place = {src_place ? place_of_owner(to_texture) : find_drawn_owner(to_texture)}, .count = 1};
	if (into.place[0]) {
		Reach reach;
		bool all = reach_of(&dv, (float)db.box[0], (float)db.box[1], (float)sb.box[3], (float)sb.box[4], &reach) && to_texture->shape.depth <= 1;
		wrote(into.place[0], COLOR_OR_DEPTH | STENCIL, all ? COLOR_OR_DEPTH | STENCIL : 0, &reach, "copy");
		uint64_t reads[DRAWN_WORDS] = {0};
		if (src_place) mark(reads, src_place);
		feed(&into, reads);
		if (unseen(into.place[0])) {
			G.unseen++;
			return;
		}
	} else if (src_place) mark(shown, src_place);
	bool lprof = gpu_load_prof_enabled();
	uint64_t lprof_t0 = lprof ? gpu_now_us() : 0;
	double copy_t0 = 0;
	long copy_maj0 = 0;
	if (G.hitch_ms > 0) {
		copy_t0 = profile_now();
		struct rusage ru;
		getrusage(RUSAGE_SELF, &ru);
		copy_maj0 = ru.ru_majflt;
	}
	GpuTexture *src = gputex_get(from_texture), *dst = gputex_get(to_texture);
	if (!src || !dst) return;
	shadow_invalidate_active_tex();
	if (G.debug) fprintf(stderr, "COPY gl%u f%d %dx%d L%d -> gl%u f%d %dx%d L%d size=%dx%d\n",
			src->name, src->format, src->width, src->height, sv.base_level, dst->name, dst->format, dst->width, dst->height, dv.base_level, sb.box[3], sb.box[4]);
	if (G.debug) fprintf(stderr, "  to %d,%d,%d depth=%d of %d layers, %d levels\n", db.box[0], db.box[1], db.box[2], sb.box[5], dst->depth, dst->levels);
	if (src_place) src->drawn = (uint16_t)src_place;
	if (into.place[0]) dst->drawn = (uint16_t)into.place[0];
	gputex_sync(src);
	gputex_sync(dst);
	shadow_invalidate_active_tex();
	int sl = view_level(src, &sv), dl = view_level(dst, &dv);
	int sz = sb.box[2] + (sv.set & VIEW_LAYERS ? sv.base_layer : 0);
	int dz = db.box[2] + (dv.set & VIEW_LAYERS ? dv.base_layer : 0);
	int depth = sb.box[5] > 0 ? sb.box[5] : 1;
	int sw = src->width >> sl; if (!sw) sw = 1;
	int sh = src->height >> sl; if (!sh) sh = 1;
	int dw = dst->width >> dl; if (!dw) dw = 1;
	int dh = dst->height >> dl; if (!dh) dh = 1;
	bool mismatch = src->skipped_levels != dst->skipped_levels || src->internal_format != dst->internal_format ||
		sb.box[0] < 0 || sb.box[1] < 0 || sb.box[0] + sb.box[3] > sw || sb.box[1] + sb.box[4] > sh ||
		db.box[0] < 0 || db.box[1] < 0 || db.box[0] + sb.box[3] > dw || db.box[1] + sb.box[4] > dh;
	bool can_blit = (src->target == GL_TEXTURE_2D || src->target == GL_TEXTURE_2D_ARRAY) &&
		(dst->target == GL_TEXTURE_2D || dst->target == GL_TEXTURE_2D_ARRAY) &&
		dst->attachment == GL_COLOR_ATTACHMENT0 && !dst->integer && !src->integer && G.copy_fbo;
	if (mismatch && can_blit) {
		copy_texture_blit(src, sl, &sv, &sb, sz, dst, dl, &dv, &db, dz, depth);
	} else {
		int sx = sb.box[0], sy = sb.box[1], dx = db.box[0], dy = db.box[1], cw = sb.box[3], ch = sb.box[4];
		if (mismatch) {
			if (src->skipped_levels > 0) sx >>= src->skipped_levels, sy >>= src->skipped_levels, cw >>= src->skipped_levels, ch >>= src->skipped_levels;
			if (dst->skipped_levels > 0) dx >>= dst->skipped_levels, dy >>= dst->skipped_levels;
			if (sx < 0) sx = 0;
			if (sy < 0) sy = 0;
			if (dx < 0) dx = 0;
			if (dy < 0) dy = 0;
			if (cw < 1) cw = 1;
			if (ch < 1) ch = 1;
			if (sx + cw > sw) cw = sw - sx;
			if (sy + ch > sh) ch = sh - sy;
			if (dx + cw > dw) cw = dw - dx;
			if (dy + ch > dh) ch = dh - dy;
		}
		if (cw > 0 && ch > 0) {
			gl.CopyImageSubData(src->name, src->target, sl, sx, sy, sz, dst->name, dst->target, dl, dx, dy, dz, cw, ch, depth);
		}
	}
	dst->gpu_written = true;
	G.copies++;
	if (lprof) {
		gpu_load_prof.copy_tex_cnt++;
		gpu_load_prof.copy_tex_us += gpu_now_us() - lprof_t0;
	}
	if (G.hitch_ms > 0) {
		double dt = profile_now() - copy_t0;
		if (dt >= 20.0) {
			struct rusage ru;
			getrusage(RUSAGE_SELF, &ru);
			fprintf(stderr, "COPY_HITCH op=tex2tex frame=%lu ms=%.1f majflt=%ld src=%dx%dx%d/f%d -> dst=%dx%dx%d/f%d target=%d layers=%d\n",
					G.presented, dt, ru.ru_majflt - copy_maj0,
					src->width, src->height, src->depth, src->format,
					dst->width, dst->height, dst->depth, dst->format, (int)dst->owner->shape.target, depth);
		}
	}
	for (GLenum error; (error = gl.GetError()) != GL_NO_ERROR;) {
		if (G.debug || G.check_errors)
			fprintf(stderr, "gpu: GL error 0x%04x copying format %d to format %d\n", error, src->format, dst->format);
	}
}

// --- commands ---

static void bind_ranges(BufferRange *slots, unsigned limit, const uint64_t *payload) {
	unsigned first = (uint32_t)payload[0], count = (unsigned)(payload[0] >> 32);
	for (unsigned i = 0; i < count && first + i < limit; i++) memcpy(&slots[first + i], payload + 1 + 2 * i, sizeof(BufferRange));
}

static void bind_handles(uint32_t *slots, unsigned limit, unsigned shift, const uint64_t *payload) {
	unsigned first = (uint32_t)payload[0], count = (unsigned)(payload[0] >> 32);
	(void)shift;
	for (unsigned i = 0; i < count && first + i < limit; i++) slots[first + i] = (uint32_t)payload[1 + i];
}

static void pair_floats(float *out, uint64_t word) {
	uint32_t low = (uint32_t)word, high = (uint32_t)(word >> 32);
	memcpy(out, &low, 4);
	memcpy(out + 1, &high, 4);
}

void gpu_execute(Queue *queue, unsigned op, uint32_t argument, const uint64_t *payload) {
	if (!G.active) return;
	S.queue = queue;
	if (queue->carried_out != G.submit) {
		G.submit = queue->carried_out;
		gputex_memory_epoch(++G.gputex_epoch);
		take_notices();
		settle_gpu_written(false);
	}
	switch (op) {
	case OP_BIND_BLEND_STATE: {
		BlendState state;
		memcpy(&state, payload, sizeof state);
		if (state.target < TARGETS) {
			S.blend[state.target] = state;
			dirty_state |= DIRTY_BLEND;
		}
		break;
	}
	case OP_BIND_CHANNEL_MASK_STATE:
		S.channel_masks = (uint32_t)payload[0];
		dirty_state |= DIRTY_MASK;
		break;
	case OP_BIND_COLOR_STATE:
		memcpy(&S.color, payload, sizeof S.color);
		dirty_state |= DIRTY_BLEND;
		break;
	case OP_BIND_DEPTH_STENCIL_STATE:
		memcpy(&S.depth_stencil, payload, sizeof S.depth_stencil);
		dirty_state |= DIRTY_DEPTH | DIRTY_STENCIL;
		break;
	case OP_BIND_MULTISAMPLE_STATE:
		memcpy(&S.multisample, payload, sizeof S.multisample);
		dirty_state |= DIRTY_MS;
		break;
	case OP_BIND_POLYGON_STATE:
		memcpy(&S.polygon, payload, sizeof S.polygon);
		dirty_state |= DIRTY_POLYGON;
		break;
	case OP_BIND_VERTEX_ATTRIB_STATE:
		S.attrib_count = argument < ATTRIBS ? argument : ATTRIBS;
		memcpy(S.attribs, payload, S.attrib_count * sizeof *S.attribs);
		break;
	case OP_BIND_VERTEX_STREAM_STATE:
		S.stream_count = argument < STREAMS ? argument : STREAMS;
		memcpy(S.streams, payload, S.stream_count * sizeof *S.streams);
		break;
	case OP_BIND_PROGRAM: S.program = (const Program *)(uintptr_t)payload[0]; break;
	case OP_BIND_VERTEX_BUFFERS: bind_ranges(S.vertex_buffers, STREAMS, payload); break;
	case OP_BIND_UNIFORM_BUFFERS:
		if (argument < STAGES) bind_ranges(S.uniforms[argument], UNIFORM_SLOTS, payload);
		break;
	case OP_BIND_STORAGE_BUFFERS:
		if (argument < STAGES) bind_ranges(S.storage[argument], STORAGE_SLOTS, payload);
		break;
	case OP_BIND_SEPARATE_TEXTURES:
		if (argument < STAGES) bind_handles(S.textures[argument], TEXTURE_SLOTS, 0, payload);
		break;
	case OP_BIND_IMAGES:
		if (G.debug) fprintf(stderr, "BIND_IMAGES stage=%u first=%u count=%u h=%llx\n", argument, (unsigned)payload[0], (unsigned)(payload[0] >> 32), (unsigned long long)payload[1]);
		if (argument < STAGES) bind_handles(S.images[argument], IMAGE_SLOTS, 0, payload);
		break;
	case OP_BIND_SEPARATE_SAMPLERS:
		if (argument < STAGES) bind_handles(S.samplers[argument], SAMPLER_SLOTS, TEXTURE_ID_BITS, payload);
		break;
	case OP_SET_RENDER_TARGETS:
		S.color_count = argument < TARGETS ? argument : TARGETS;
		for (unsigned i = 0; i <= S.color_count; i++) {
			const uint64_t *target = payload + (i == S.color_count ? argument : i) * TARGET_WORDS;
			const Texture **texture = i == S.color_count ? &S.depth : &S.colors[i];
			*texture = (const Texture *)(uintptr_t)target[0];
			memcpy(i == S.color_count ? &S.depth_view : &S.color_views[i], target + 1, sizeof(TextureView));
		}
		dirty_state |= DIRTY_TARGETS;
		break;
	case OP_SET_VIEWPORTS:
		if (payload[0] == 0 && argument) {
			memcpy(S.viewport, payload + 1, sizeof S.viewport);
			dirty_state |= DIRTY_VIEWPORT;
		}
		break;
	case OP_SET_SCISSOR:
		memcpy(S.scissor, payload, sizeof S.scissor);
		S.has_scissor = true;
		dirty_state |= DIRTY_SCISSOR;
		break;
	case OP_SET_DEPTH_RANGE:
		pair_floats(S.depth_range, payload[0]);
		dirty_state |= DIRTY_VIEWPORT;
		break;
	case OP_SET_BLEND_COLOR:
		memcpy(S.blend_color, payload, sizeof S.blend_color);
		dirty_state |= DIRTY_BLEND;
		break;
	case OP_SET_STENCIL_MASK:
	case OP_SET_STENCIL_REF:
	case OP_SET_STENCIL_VALUE_MASK: {
		uint32_t *values = op == OP_SET_STENCIL_MASK ? S.stencil_mask : op == OP_SET_STENCIL_REF ? S.stencil_ref : S.stencil_value_mask;
		if (argument & 1) values[0] = (uint32_t)payload[0];
		if (argument & 2) values[1] = (uint32_t)payload[0];
		dirty_state |= DIRTY_STENCIL;
		break;
	}
	case OP_SET_POLYGON_OFFSET_CLAMP:
		pair_floats(S.polygon_offset, payload[0]);
		memcpy(&S.polygon_offset[2], &(uint32_t){(uint32_t)payload[1]}, 4);
		dirty_state |= DIRTY_POLYGON;
		break;
	case OP_CLEAR_COLOR:
	case OP_CLEAR_DEPTH_STENCIL: {
		double began = profile_begin();
		if (op == OP_CLEAR_COLOR) clear_color(argument, payload);
		else clear_depth_stencil(argument, payload);
		profile_end(P_CLEAR, began);
		break;
	}
	case OP_COPY_TEXTURE_TO_TEXTURE: {
		double began = profile_begin();
		copy_texture(argument, payload);
		profile_end(P_COPY, began);
		break;
	}
	case OP_COPY_BUFFER_TO_BUFFER:
		if (G.debug) {
			fprintf(stderr, "COPYMEM %llx > %llx %llu", (unsigned long long)payload[0], (unsigned long long)payload[1], (unsigned long long)payload[2]);
			for (unsigned i = 0; i < GPU_WRITTEN_MAX; i++) {
				const GpuWritten *gw = &gpu_written[i];
				if (!gw->valid) continue;
				for (int side = 0; side < 2; side++)
					if (payload[side] < gw->address + gw->size && gw->address < payload[side] + payload[2])
						fprintf(stderr, " %s:%llx+%zu", side ? "to" : "from", (unsigned long long)gw->address, gw->size);
			}
			fprintf(stderr, "\n");
		}
		memory_read(payload[0], payload[2], shown); // the copy is made whatever becomes of it
		if (gpu_written_count) {
			if (!copy_gpu_written_later(payload[0], payload[1], payload[2])) {
				bool src_flushed = flush_gpu_written_range(payload[0], payload[2]);
				bool dst_flushed = drop_gpu_written_range(payload[1], payload[2], true);
				if (src_flushed || dst_flushed) memmove((void *)(uintptr_t)payload[1], (const void *)(uintptr_t)payload[0], payload[2]);
			}
		}
		invalidate_upload_range(payload[1], payload[2]);
		gputex_memory_epoch(++G.gputex_epoch);
		break;
	case OP_UPDATE_UNIFORM_BUFFER:
		if (gpu_written_count) {
			drop_gpu_written_range(payload[0], argument, true);
			memcpy((void *)(uintptr_t)payload[0], payload + 1, argument);
		}
		invalidate_upload_range(payload[0], argument);
		gputex_memory_epoch(++G.gputex_epoch);
		break;
	case OP_DRAW_ARRAYS:
		draw(&(Draw){.mode = argument, .first = (int32_t)(uint32_t)payload[0], .count = (unsigned)(payload[0] >> 32), .instances = 1});
		break;
	case OP_DRAW_ELEMENTS_INSTANCED:
		if ((argument >> 8) > 2 || !payload[1]) break;
		draw(&(Draw){.mode = argument & 255, .index_type = argument >> 8, .count = (uint32_t)payload[0], .instances = (unsigned)(payload[0] >> 32),
					 .indices = payload[1], .base_vertex = (int32_t)(uint32_t)payload[2], .base_instance = (int32_t)(payload[2] >> 32)});
		break;
	case OP_DISPATCH_COMPUTE: {
		profile_close_pass();
		double began = profile_begin();
		dispatch((uint32_t)payload[0], (unsigned)(payload[0] >> 32), (uint32_t)payload[1]);
		if (prof.mode >= PROFILE_PASS) gl.Finish();
		profile_end(P_DISPATCH, began);
		break;
	}
	case OP_DISPATCH_COMPUTE_INDIRECT: {
		if (!payload[0]) {
			G.unsupported++;
			break;
		}
		if (gpu_written_count) flush_gpu_written_range(payload[0], 12);
		uint32_t groups[3];
		memcpy(groups, (const void *)(uintptr_t)payload[0], sizeof groups);
		memory_read(payload[0], sizeof groups, shown);
		profile_close_pass();
		double began = profile_begin();
		dispatch(groups[0], groups[1], groups[2]);
		if (prof.mode >= PROFILE_PASS) gl.Finish();
		profile_end(P_DISPATCH, began);
		break;
	}
	case OP_MULTI_DRAW_ARRAYS_INDIRECT_COUNT:
	case OP_MULTI_DRAW_ELEMENTS_INDIRECT_COUNT: {
		bool indexed = op == OP_MULTI_DRAW_ELEMENTS_INDIRECT_COUNT;
		if (gpu_written_count && payload[indexed + 1]) flush_gpu_written_range(payload[indexed + 1], sizeof(uint32_t));
		IndirectBatch batch;
		if (!indirect_batch(&batch, op, argument, payload)) {
			G.unsupported++;
			break;
		}
		if (gpu_written_count && batch.count) flush_gpu_written_range(batch.address, (uint64_t)batch.count * batch.stride);
		// The counts are read here, whatever becomes of the draws.
		memory_read(batch.address, (uint64_t)batch.count * batch.stride, shown);
		memory_read(payload[indexed + 1], sizeof batch.count, shown);
		for (uint32_t i = 0; i < batch.count; i++) {
			uint32_t words[5] = {0};
			indirect_record(&batch, i, words);
			if (!words[0] || !words[1]) continue;
			Draw d = {.mode = argument & 255, .count = words[0], .instances = words[1]};
			if (batch.index_bytes) {
				d.indices = batch.indices + (uint64_t)words[2] * batch.index_bytes;
				d.index_type = argument >> 8;
				d.base_vertex = (int32_t)words[3];
				d.base_instance = words[4];
			} else {
				d.first = (int32_t)words[2];
				d.base_instance = words[3];
			}
			draw(&d);
		}
		break;
	}
	default:
		break;
	}
}

// --- output ---

static GLuint simple_program(const char *vertex, const char *fragment) {
	GLuint program = gl.CreateProgram();
	const char *sources[2] = {vertex, fragment};
	for (int i = 0; i < 2; i++) {
		GLuint s = gl.CreateShader(i ? GL_FRAGMENT_SHADER : GL_VERTEX_SHADER);
		gl.ShaderSource(s, 1, &sources[i], NULL);
		gl.CompileShader(s);
		gl.AttachShader(program, s);
		gl.DeleteShader(s);
	}
	gl.LinkProgram(program);
	GLint ok = 0;
	gl.GetProgramiv(program, GL_LINK_STATUS, &ok);
	if (!ok) rt_die("gpu: the driver does not link the renderer's own shader");
	return program;
}

bool gpu_copy_in(Queue *queue, const uint64_t *payload) {
	if (!G.active) return false;
	batch_flush();
	bool lprof = gpu_load_prof_enabled();
	uint64_t lprof_t0 = lprof ? gpu_now_us() : 0;
	double copy_t0 = 0;
	long copy_maj0 = 0;
	if (G.hitch_ms > 0) {
		copy_t0 = profile_now();
		struct rusage ru;
		getrusage(RUSAGE_SELF, &ru);
		copy_maj0 = ru.ru_majflt;
	}
	const Texture *texture = (const Texture *)(uintptr_t)payload[1];
	GpuTexture *g = gputex_get(texture);
	if (!g) return false;
	shadow_invalidate_active_tex();
	// Memory the game cannot reach is only this renderer's to keep, and the driver's copy is the one that is drawn
	// with: the texels go there and nowhere else. A texture whose memory the game can write keeps both in step.
	bool resident = texture->pool && (texture->pool->flags & POOL_CPU_NO_ACCESS);
	TextureView view;
	CopyRegion region;
	memcpy(&view, payload + 2, sizeof view);
	memcpy(&region, payload + 1 + TARGET_WORDS, sizeof region);
	if (gpu_written_count && payload[0]) {
		size_t est = (size_t)(region.box[3] > 0 ? region.box[3] : 1) * (size_t)(region.box[4] > 0 ? region.box[4] : 1) *
					 (size_t)(region.box[5] > 0 ? region.box[5] : 1) * 16;
		flush_gpu_written_range(payload[0], est);
	}
	memory_read(payload[0], 1, shown);
	// The mip tail can be copied before streaming fills the larger packaged levels.
	// Keep those levels dirty until the first reader, preserving complete copied mips.
	int level = view.set & VIEW_LEVELS ? view.base_level : 0;
	bool defer = resident && g->dirty && !g->gpu_written && texture->shape.packaged_layout && g->target == GL_TEXTURE_2D &&
		level >= 0 && level < 32 && level < texture->shape.levels && !region.box[0] && !region.box[1] && !region.box[2] &&
		region.box[3] == nvn_level_extent(texture->shape.width, level) && region.box[4] == nvn_level_extent(texture->shape.height, level) && region.box[5] == 1;
	if (!defer && g->dirty && !g->gpu_written) {
		if (!resident || texture->shape.packaged_layout) gputex_sync(g);
		g->dirty = false;
	}
	if (!gputex_copy_in(g, &view, region.box, (const void *)(uintptr_t)payload[0], queue->copy_row_stride)) {
		static bool said;
		complain_once(&said, "a copy into a texture of format %d could not be carried out", g->format);
		g->dirty = !g->gpu_written; // the memory gets the texels: the texture is uploaded from it
		shadow_invalidate_active_tex();
		return false;
	}
	shadow_invalidate_active_tex();
	G.copies++;
	if (G.debug && resident && texture->pool->memory && !g->gpu_written)
		fprintf(stderr, "TRANSFER %llu %zu gl%u format=%d level=%d\n", (unsigned long long)(uintptr_t)(texture->pool->memory + texture->offset), texture->storage_size, g->name, g->format, view.base_level);
	if (defer) g->copied_levels |= 1u << level;
	else if (resident) g->gpu_written = true;
	if (lprof) {
		gpu_load_prof.buf2tex_cnt++;
		gpu_load_prof.buf2tex_us += gpu_now_us() - lprof_t0;
	}
	if (G.hitch_ms > 0) {
		double dt = profile_now() - copy_t0;
		if (dt >= 20.0) {
			struct rusage ru;
			getrusage(RUSAGE_SELF, &ru);
			fprintf(stderr, "COPY_HITCH op=buf2tex frame=%lu ms=%.1f majflt=%ld dst=%dx%dx%d/f%d target=%d lvl=%d box=%dx%dx%d\n",
					G.presented, dt, ru.ru_majflt - copy_maj0,
					g->width, g->height, g->depth, g->format, (int)texture->shape.target, level,
					region.box[3], region.box[4], region.box[5]);
		}
	}
	return resident;
}

void gpu_present(Queue *queue, const Texture *texture, const int crop[4]) {
	(void)queue;
	if (!G.active) return;
	batch_flush();
	// Dumps count the draws of each picture from 0, so a range names the same draws in every frame.
	if (getenv("D2R_GPU_DUMP_PER_FRAME")) G.dump_count = 0;
	profile_report();
	batch_report();
	G.presented++;
	take_notices();
	settle_gpu_written(false);
	GpuTexture *g = texture ? gputex_get(texture) : NULL;
	unsigned shown_place = g && g->drawn ? g->drawn : find_drawn_owner(texture);
	if (shown_place) {
		if (g) g->drawn = (uint16_t)shown_place;
		mark(shown, shown_place);
	}
	close_frame();
	if (!g || g->target != GL_TEXTURE_2D) {
		ring_end_frame(&vertex_ring);
		ring_end_frame(&uniform_ring);
		ring_end_frame(&storage_ring);
		return;
	}
	gputex_sync(g);
	gl.BindFramebuffer(GL_FRAMEBUFFER, 0);
	current_framebuffer = NULL;
	gl.Disable(GL_SCISSOR_TEST);
	gl.Disable(GL_DEPTH_TEST);
	gl.Disable(GL_STENCIL_TEST);
	gl.Disable(GL_CULL_FACE);
	gl.Disable(GL_BLEND);
	gl.Disable(GL_SAMPLE_ALPHA_TO_COVERAGE);
	gl.ColorMask(1, 1, 1, 1);
	// The part of the texture the game's window shows (it draws at less than the texture's size at times).
	int part[4] = {0, 0, g->width, g->height};
	if (crop && crop[2] > 0 && crop[3] > 0 && crop[0] >= 0 && crop[1] >= 0 && crop[0] + crop[2] <= g->width && crop[1] + crop[3] <= g->height)
		memcpy(part, crop, sizeof part);
	// The largest centred rectangle with the picture's shape.
	int w = G.width, h = G.height;
	if ((int64_t)w * part[3] > (int64_t)h * part[2]) w = (int)((int64_t)h * part[2] / part[3]);
	else h = (int)((int64_t)w * part[3] / part[2]);
	bool exact_1to1 = w == G.width && h == G.height && part[2] == G.width && part[3] == G.height;
	gl.Viewport(0, 0, G.width, G.height);
	gl.ClearColor(0, 0, 0, 1);
	gl.Clear(GL_COLOR_BUFFER_BIT);
	if (!exact_1to1) gl.Viewport((G.width - w) / 2, (G.height - h) / 2, w, h);
	gl.UseProgram(current_program = G.blit_program);
	gl.Uniform4f(G.blit_crop, (float)part[0] / (float)g->width, (float)part[1] / (float)g->height, (float)part[2] / (float)g->width,
				 (float)part[3] / (float)g->height);
	gl.ActiveTexture(GL_TEXTURE0);
	gl.BindTexture(GL_TEXTURE_2D, g->name);
	gl.BindSampler(0, exact_1to1 ? G.blit_sampler_nearest : G.blit_sampler);
	for (unsigned n = 0; n < ATTRIBS; n++)
		if (enabled_attributes >> n & 1) gl.DisableVertexAttribArray(n);
	enabled_attributes = 0;
	gl.DrawArrays(GL_TRIANGLES, 0, 3);
	ring_end_frame(&vertex_ring);
	ring_end_frame(&uniform_ring);
	ring_end_frame(&storage_ring);
	shadow_invalidate_all();
	check("presenting");
	double began = profile_begin();
	glctx_swap();
	profile_end(P_PRESENT, began); // reported with the next picture
	retire_large(false);
	if (evict_lru_fn) evict_lru_fn(G.presented, 30);
	const char *list = getenv("D2R_GPU_TEXLIST"); // a debugging aid: the textures held, rewritten every 16 pictures
	static unsigned presented;
	if (list && presented++ % 16 == 0) {
		FILE *file = fopen(list, "we");
		if (file) {
			gputex_list(file);
			fclose(file);
		}
	}
}

bool gpu_save_ppm(const Texture *texture, const int crop[4], const char *path) {
	batch_flush();
	GpuTexture *g = G.active && texture ? gputex_get(texture) : NULL;
	if (!g) return false;
	unsigned p = g->drawn ? g->drawn : find_drawn_owner(texture);
	if (p) mark(shown, p);
	gputex_sync(g);
	uint8_t *rgba = malloc((size_t)g->width * g->height * 4);
	if (!rgba) return false;
	bool ok = gputex_read_rgba(g, 0, 0, rgba);
	current_framebuffer = NULL;
	shadow_invalidate_all();
	int part[4] = {0, 0, g->width, g->height};
	if (crop && crop[2] > 0 && crop[3] > 0 && crop[0] >= 0 && crop[1] >= 0 && crop[0] + crop[2] <= g->width && crop[1] + crop[3] <= g->height)
		memcpy(part, crop, sizeof part);
	FILE *file = ok ? fopen(path, "wbe") : NULL;
	if (file) {
		fprintf(file, "P6\n%d %d\n255\n", part[2], part[3]);
		for (int y = part[1]; y < part[1] + part[3]; y++)
			for (int x = part[0]; x < part[0] + part[2]; x++) fwrite(rgba + 4 * ((size_t)y * g->width + x), 1, 3, file);
		ok = fclose(file) == 0;
	} else ok = false;
	free(rgba);
	return ok;
}

const char *gpu_report(void) {
	static char line[256];
	snprintf(line, sizeof line, "draws=%lu dispatches=%lu skipped=%lu unsupported=%lu untranslated=%lu clears=%lu copies=%lu uploaded=%zu textures=%zu unseen=%lu gldraws=%lu",
			 G.draws, G.dispatches, G.skipped, G.unsupported, G.untranslated, G.clears, G.copies, G.uploaded, gputex_bytes(), G.unseen, G.gl_draws);
	G.draws = G.gl_draws = G.skipped = G.unsupported = G.clears = G.copies = G.dispatches = G.unseen = 0;
	G.uploaded = 0;
	return line;
}

bool gpu_active(void) {
	return G.active;
}

bool gpu_start(const char *shader_dir) {
	if (G.active) return true;
	if (!glctx_open(&G.width, &G.height)) return false;
	if (rt_config.no_vsync) glctx_vsync(false);
	if (!gl_load(glctx_lookup)) return false;
	if (!gl.BufferStorageEXT) {
		fprintf(stderr, "gpu: the driver lacks EXT_buffer_storage\n");
		return false;
	}
	snprintf(G.shader_dir, sizeof G.shader_dir, "%s", shader_dir ? shader_dir : ".");
	G.debug = getenv("D2R_GPU_DEBUG") != NULL;
	G.check_errors = G.debug || getenv("D2R_GPU_CHECK");
	G.keep_unseen = getenv("D2R_GPU_KEEP_UNSEEN") != NULL;
	G.tell_uniforms = getenv("D2R_GPU_UNIFORMS") != NULL;
	G.batch_stats = getenv("D2R_BATCH_STATS") != NULL;
	{
		const char *he = getenv("D2R_HITCH_MS");
		G.hitch_ms = (he && he[0]) ? strtol(he, NULL, 10) : 0;
	}
	{
		const char *db_env = getenv("D2R_DRAW_BATCH");
		G.draw_batch = !db_env || !db_env[0] || atoi(db_env) != 0;
	}
	if (getenv("D2R_GPU_SKIP_COMPUTE")) G.skip_compute = strtoull(getenv("D2R_GPU_SKIP_COMPUTE"), NULL, 16);
	const char *cl = getenv("D2R_GPU_COMPILE_LOG");
	G.compile_log = cl != NULL && cl[0] != '\0' && strcmp(cl, "0") != 0;
	G.compiled_progs = 0;
	const char *profile = getenv("D2R_GPU_PROFILE");
	prof.mode = !profile ? PROFILE_OFF : !strcmp(profile, "pass") ? PROFILE_PASS : !strcmp(profile, "draw") ? PROFILE_DRAW : PROFILE_CPU;
	gputex_set_extent_limit(rt_config.texture_limit);
	if (rt_config.etc2_textures != 0) gputex_set_etc2(rt_config.etc2_textures > 0);
	{
		size_t budget_mb = rt_config.vram_budget_mb;
		if (!budget_mb) {
			const char *benv = getenv("D2R_VRAM_BUDGET_MB");
			if (benv && atoi(benv) > 0) budget_mb = (size_t)atoi(benv);
		}
		if (budget_mb) gputex_set_vram_budget(budget_mb << 20);
	}
	G.dump_dir = getenv("D2R_GPU_DUMP");
	G.dump_last = ~0u;
	const char *after = getenv("D2R_GPU_DUMP_AFTER");
	G.dump_frame = after ? strtoul(after, NULL, 10) : 0;
	const char *range = getenv("D2R_GPU_DUMP_RANGE");
	if (range && sscanf(range, "%u-%u", &G.dump_first, &G.dump_last) != 2) G.dump_first = 0, G.dump_last = ~0u;
	fprintf(stderr, "gpu: %s, %s\n", (const char *)gl.GetString(GL_RENDERER), (const char *)gl.GetString(GL_VERSION));
	tbdr_InvalidateFramebuffer = (void (*)(GLenum, GLsizei, const GLenum *))glctx_lookup("glInvalidateFramebuffer");
	if (!tbdr_InvalidateFramebuffer) tbdr_InvalidateFramebuffer = gl.InvalidateFramebuffer;
	{
		const char *tbdr_env = getenv("D2R_TBDR_INVALIDATE");
		if (tbdr_env && tbdr_env[0]) {
			G.tbdr_invalidate = (atoi(tbdr_env) != 0) && tbdr_InvalidateFramebuffer != NULL;
		} else {
			const char *rend = (const char *)gl.GetString(GL_RENDERER);
			G.tbdr_invalidate = tbdr_InvalidateFramebuffer != NULL && rend != NULL &&
				(strstr(rend, "PowerVR") != NULL || strstr(rend, "Rogue") != NULL || strstr(rend, "Mali") != NULL);
		}
	}
	GLint count = 0;
	gl.GetIntegerv(GL_NUM_EXTENSIONS, &count);
	bool clip = false;
	G.anisotropy = false;
	for (GLint i = 0; i < count; i++) {
		const char *ext = (const char *)gl.GetStringi(GL_EXTENSIONS, (GLuint)i);
		if (!strcmp(ext, "GL_EXT_clip_control")) clip = true;
		if (!strcmp(ext, "GL_EXT_texture_filter_anisotropic")) G.anisotropy = true;
	}
	shader_clip = !clip || !gl.ClipControlEXT || getenv("D2R_SHADER_CLIP");
	if (!shader_clip) gl.ClipControlEXT(GL_UPPER_LEFT_EXT, GL_ZERO_TO_ONE_EXT);
	else fprintf(stderr, "gpu: using vertex clip conversion\n");
	gl.GetIntegerv(GL_SHADER_STORAGE_BUFFER_OFFSET_ALIGNMENT, &G.ssbo_align);
	gl.GetIntegerv(GL_UNIFORM_BUFFER_OFFSET_ALIGNMENT, &G.ubo_align);
	if (G.ssbo_align < 16) G.ssbo_align = 256;
	if (G.ubo_align < 16) G.ubo_align = 256;

	// Program binary disk cache (D2R_SHADER_CACHE=<dir>)
	G.use_program_cache = false;
	const char *cache_dir = rt_config.shader_cache_dir ? rt_config.shader_cache_dir : getenv("D2R_SHADER_CACHE");
	if (cache_dir && cache_dir[0]) {
		GLint num_fmt = 0;
		gl.GetIntegerv(GL_NUM_PROGRAM_BINARY_FORMATS, &num_fmt);
		pb_GetProgramBinary = gl.GetProgramBinary ? gl.GetProgramBinary : (void (*)(GLuint, GLsizei, GLsizei *, GLenum *, void *))glctx_lookup("glGetProgramBinary");
		pb_ProgramBinary = gl.ProgramBinary ? gl.ProgramBinary : (void (*)(GLuint, GLenum, const void *, GLsizei))glctx_lookup("glProgramBinary");
		pb_ProgramParameteri = gl.ProgramParameteri ? gl.ProgramParameteri : (void (*)(GLuint, GLenum, GLint))glctx_lookup("glProgramParameteri");
		if (num_fmt > 0 && pb_GetProgramBinary && pb_ProgramBinary && pb_ProgramParameteri) {
			if (mkdir(cache_dir, 0755) == 0 || errno == EEXIST) {
				snprintf(G.cache_dir, sizeof G.cache_dir, "%s", cache_dir);
				const char *rend = (const char *)gl.GetString(GL_RENDERER);
				const char *ver = (const char *)gl.GetString(GL_VERSION);
				uint64_t dh = NVN_FNV_SEED;
				if (rend) dh = nvn_fnv1a(dh, (const uint8_t *)rend, strlen(rend));
				if (ver) dh = nvn_fnv1a(dh, (const uint8_t *)ver, strlen(ver));
				uint8_t sc = shader_clip ? 1 : 0;
				G.cache_driver_hash = nvn_fnv1a(dh, &sc, 1);
				G.use_program_cache = true;
			}
		}
	}

	// Ring sizes: default 8+4+4=16 MB, configurable via D2R_RING_MB
	const char *ring_mb_env = getenv("D2R_RING_MB");
	if (ring_mb_env && ring_mb_env[0]) {
		unsigned long total_mb = strtoul(ring_mb_env, NULL, 10);
		if (total_mb < 4) total_mb = 4;
		if (total_mb > 256) total_mb = 256;
		size_t v_mb = total_mb / 2;
		size_t u_mb = total_mb / 4;
		size_t s_mb = total_mb - v_mb - u_mb;
		vertex_ring.size = v_mb << 20;
		uniform_ring.size = u_mb << 20;
		storage_ring.size = s_mb << 20;
	}

	gl.GenVertexArrays(1, &G.vao);
	gl.BindVertexArray(G.vao);
	// On G31 even a write-only persistent SSBO fails to map. Keep vertex and
	// uniform uploads mapped, but use ordinary GL storage for every SSBO.
	dedicated_storage = !strcmp((const char *)gl.GetString(GL_RENDERER), "Mali-G31") || getenv("D2R_DEDICATED_STORAGE");
	ring_open(&vertex_ring);
	gl.BindBuffer(GL_ELEMENT_ARRAY_BUFFER, vertex_ring.buffer);
	ring_open(&uniform_ring);
	if (!dedicated_storage) ring_open(&storage_ring);
	gl.PixelStorei(GL_UNPACK_ALIGNMENT, 4);
	// Row 0 of the texture is the top of the picture; with the origin at the upper left, y = -1 is the top.
	const char *quad_vs = shader_clip
		? "#version 320 es\nout vec2 uv;\nuniform vec4 crop;\nvoid main(){ vec2 p=vec2(float((gl_VertexID<<1)&2),float(gl_VertexID&2));\n"
		  " uv=crop.xy+p*crop.zw; gl_Position=vec4(p*vec2(2.0,-2.0)+vec2(-1.0,1.0),0.0,1.0); }\n"
		: "#version 320 es\nout vec2 uv;\nuniform vec4 crop;\nvoid main(){ vec2 p=vec2(float((gl_VertexID<<1)&2),float(gl_VertexID&2));\n"
		  " uv=crop.xy+p*crop.zw; gl_Position=vec4(p*2.0-1.0,0.0,1.0); }\n";
	G.blit_program = simple_program(quad_vs,
		"#version 320 es\nprecision mediump float;\nin vec2 uv; uniform sampler2D t; out vec4 o;\n"
		"void main(){ o=vec4(texture(t,uv).rgb,1.0); }\n");
	G.blit_crop = gl.GetUniformLocation(G.blit_program, "crop");
	G.copy_program_2d = simple_program(quad_vs,
		"#version 320 es\nprecision highp float;\nin vec2 uv; uniform sampler2D t; out vec4 o;\n"
		"void main(){ o=texture(t,uv); }\n");
	G.copy_2d_crop = gl.GetUniformLocation(G.copy_program_2d, "crop");
	G.copy_program_2da = simple_program(quad_vs,
		"#version 320 es\nprecision highp float;\nprecision highp sampler2DArray;\nin vec2 uv; uniform sampler2DArray t; uniform float layer; out vec4 o;\n"
		"void main(){ o=texture(t,vec3(uv,layer)); }\n");
	G.copy_2da_crop = gl.GetUniformLocation(G.copy_program_2da, "crop");
	G.copy_2da_layer = gl.GetUniformLocation(G.copy_program_2da, "layer");
	gl.GenFramebuffers(1, &G.copy_fbo);
	gl.GenSamplers(1, &G.blit_sampler);
	gl.SamplerParameteri(G.blit_sampler, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
	gl.SamplerParameteri(G.blit_sampler, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
	gl.SamplerParameteri(G.blit_sampler, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
	gl.SamplerParameteri(G.blit_sampler, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
	// The picture's bytes go to the panel as they are, whatever the texture's color space.
	gl.SamplerParameteri(G.blit_sampler, GL_TEXTURE_SRGB_DECODE_EXT_, GL_SKIP_DECODE_EXT_);
	gl.GenSamplers(1, &G.blit_sampler_nearest);
	gl.SamplerParameteri(G.blit_sampler_nearest, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
	gl.SamplerParameteri(G.blit_sampler_nearest, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
	gl.SamplerParameteri(G.blit_sampler_nearest, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
	gl.SamplerParameteri(G.blit_sampler_nearest, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
	gl.SamplerParameteri(G.blit_sampler_nearest, GL_TEXTURE_SRGB_DECODE_EXT_, GL_SKIP_DECODE_EXT_);
	G.copy_sampler = G.blit_sampler;
	gl.GenSamplers(1, &G.copy_sampler_srgb);
	gl.SamplerParameteri(G.copy_sampler_srgb, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
	gl.SamplerParameteri(G.copy_sampler_srgb, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
	gl.SamplerParameteri(G.copy_sampler_srgb, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
	gl.SamplerParameteri(G.copy_sampler_srgb, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
	gl.GenSamplers(1, &default_sampler);
	gl.SamplerParameteri(default_sampler, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
	gl.SamplerParameteri(default_sampler, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
	gl.GenTextures(1, &G.dummy_2d);
	gl.BindTexture(GL_TEXTURE_2D, G.dummy_2d);
	gl.TexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA8, 1, 1);
	gl.TexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, (const uint8_t[4]){0, 0, 0, 255});
	gl.GenBuffers(1, &G.zero_ubo);
	gl.BindBuffer(GL_UNIFORM_BUFFER, G.zero_ubo);
	{
		void *zeros = calloc(1, 65536);
		if (zeros) {
			gl.BufferData(GL_UNIFORM_BUFFER, 65536, zeros, GL_STATIC_DRAW);
			free(zeros);
		}
	}
	while (gl.GetError() != GL_NO_ERROR) {}
	memset(&S, 0, sizeof S);
	S.channel_masks = 0xffffffff;
	S.depth_range[1] = 1;
	for (int stage = 0; stage < STAGES; stage++)
		for (int i = 0; i < TEXTURE_SLOTS; i++) S.textures[stage][i] = NO_TEXTURE;
	shadow_invalidate_all();
	GL.ebo = vertex_ring.buffer;
	evict_texture_fn = gputex_forget;
	touch_texture_fn = gputex_touch;
	evict_lru_fn = gputex_evict_lru;
	G.gputex_epoch = 1;
	G.active = true;
	return true;
}

void gpu_stop(void) {
	if (!G.active) return;
	batch_flush();
	G.active = false;
	evict_texture_fn = NULL;
	touch_texture_fn = NULL;
	evict_lru_fn = NULL;
	memset(gpu_written, 0, sizeof gpu_written);
	gpu_written_count = gpu_written_awaited = 0;
	memset(vertex_uploads, 0, sizeof vertex_uploads);
	memset(uniform_uploads, 0, sizeof uniform_uploads);
	memset(storage_uploads, 0, sizeof storage_uploads);
	memset(upload_used, 0, sizeof upload_used);
	memset(index_cache, 0, sizeof index_cache);
	memset(index_cache_used, 0, sizeof index_cache_used);
	large_storage_active = 0;
	vertex_texture_active = 0;
	static_buf_clear_all();
	ring_clear_fences(&vertex_ring);
	ring_clear_fences(&uniform_ring);
	ring_clear_fences(&storage_ring);
	retire_large(true);
	if (G.copy_fbo) gl.DeleteFramebuffers(1, &G.copy_fbo), G.copy_fbo = 0;
	if (G.copy_program_2d) gl.DeleteProgram(G.copy_program_2d), G.copy_program_2d = 0;
	if (G.copy_program_2da) gl.DeleteProgram(G.copy_program_2da), G.copy_program_2da = 0;
	if (G.copy_sampler_srgb) gl.DeleteSamplers(1, &G.copy_sampler_srgb), G.copy_sampler_srgb = 0;
	if (G.blit_sampler_nearest) gl.DeleteSamplers(1, &G.blit_sampler_nearest), G.blit_sampler_nearest = 0;
	if (G.zero_ubo) gl.DeleteBuffers(1, &G.zero_ubo), G.zero_ubo = 0;
	for (unsigned i = 0; i < 2; i++) {
		if (vertex_textures[i].texture) gl.DeleteTextures(1, &vertex_textures[i].texture);
		vertex_textures[i] = (struct VertexTexture){0};
	}
	gputex_reset();
	memset(drawn, 0, sizeof drawn);
	memset(feeds, 0, sizeof feeds);
	memset(shown, 0, sizeof shown);
	memset(read_by_others, 0, sizeof read_by_others);
	memset(read_by_any, 0, sizeof read_by_any);
	memset(depth_discardable, 0, sizeof depth_discardable);
	memset(depth_keep, 0, sizeof depth_keep);
	memset(depth_unbound, 0, sizeof depth_unbound);
	tbdr_InvalidateFramebuffer = NULL;
	G.tbdr_invalidate = false;
	computed_count = 0;
	computed_bounds();
	glctx_close();
}
