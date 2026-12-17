// Shared between the files that implement the renderer's interface: the objects of the console's graphics
// API (nvn.c) and command buffers and queues (nvncmd.c). The objects live in storage the game provides; the
// _Static_asserts next to each give the room the game leaves for it.
#ifndef RUNTIME_NVN_H
#define RUNTIME_NVN_H

#include "rt.h"
#include <stdatomic.h>

typedef uint8_t NvnBoolean;

enum { NVN_DEVICE_MAGIC = 0x6e766e64 }; // "nvnd"

typedef struct {
	uint32_t magic;
	int flags, window_origin_mode, depth_mode;
} Device;

// Memory pool flags.
enum {
	POOL_CPU_NO_ACCESS = 0x1,
	POOL_GPU_NO_ACCESS = 0x8,
	POOL_SHADER_CODE = 0x40,
	POOL_PHYSICAL = 0x100,
	POOL_VIRTUAL = 0x200,
};

typedef struct {
	Device *device;
	uint8_t *memory;
	size_t size;
	int flags;
} MemoryPool;

// A texture or sampler pool: `count` 32-byte descriptors in a memory pool, indexed by the IDs the game
// assigns when it registers textures and samplers.
typedef struct {
	const MemoryPool *pool;
	ptrdiff_t offset;
	int count;
} DescriptorPool;

// What a texture builder collects. `depth` counts layers for array and cube map targets.
typedef struct {
	ptrdiff_t stride; // of a linear texture, else 0
	int flags, format, target, width, height, depth, levels, samples;
	uint64_t packaged_layout; // as the game's texture files give it; 0 for the ordinary layout
} TextureShape;

typedef struct {
	Device *device;
	const MemoryPool *pool;
	ptrdiff_t offset;
	size_t storage_size;
	TextureShape shape;
} Texture;

// Texture flags.
enum { TEXTURE_LINEAR = 0x10, TEXTURE_LINEAR_RENDER_TARGET = 0x40 };
// Texture targets.
enum { TARGET_1D, TARGET_2D, TARGET_3D, TARGET_1D_ARRAY, TARGET_2D_ARRAY, TARGET_2D_MULTISAMPLE,
	   TARGET_2D_MULTISAMPLE_ARRAY, TARGET_RECTANGLE, TARGET_CUBEMAP, TARGET_CUBEMAP_ARRAY, TARGET_BUFFER, TARGET_COUNT };
enum { STORAGE_ALIGNMENT = 0x200, TEXTURE_EXTENT_MAX = 16384, TEXTURE_STRIDE_MAX = 1 << 30 };

// Bytes in one block of texels and the block's size in texels, by format number. Zero bytes: not a format
// the runtime knows.
typedef struct {
	uint8_t bytes, width, height;
} NvnFormat;
extern const NvnFormat nvn_formats[];
extern const int nvn_format_count;

// The part of a texture a command uses. `set` has a bit for every property that overrides the texture's own.
enum { VIEW_LEVELS = 1, VIEW_LAYERS = 2, VIEW_FORMAT = 4, VIEW_TARGET = 8 };
typedef struct {
	uint8_t set, target;
	uint16_t format;
	int32_t base_level, levels, base_layer, layers;
} TextureView;

// nvncopy.c: where things are in a texture's storage, and the copies between buffers and textures.
bool nvn_shape_is_linear(const TextureShape *shape);
int nvn_level_extent(int extent, int level);
size_t nvn_level_bytes(const TextureShape *shape, int level);
int nvn_layer_count(const TextureShape *shape);
size_t nvn_level_offset(const TextureShape *shape, int layer, int level);
// A texture given in the block-linear layout of the game's files (packaged_layout): the bytes between rows of
// blocks, and the bytes the first level takes, which is whole rows of GOB blocks and so more than the size the
// game computes for the texture. 0 when the layout is not one this knows.
size_t nvn_packaged_pitch(const TextureShape *shape);
size_t nvn_packaged_bytes(const TextureShape *shape);
// The whole of it: the bytes one level takes, with the bytes between its rows of blocks and the GOBs in the
// height of its blocks (fewer for the small levels); levels follow one another. And the bytes from one layer
// to the next. 0 when the layout is not one this knows.
size_t nvn_packaged_level(const TextureShape *shape, int level, size_t *pitch, unsigned *block_height);
size_t nvn_packaged_layer_bytes(const TextureShape *shape);
// Copies the texels of `box` (x, y, z, width, height, depth; in texels, layers or slices) of the level and
// layer `view` starts at, between the texture and the memory at `buffer`, whose rows are `stride` bytes
// apart (0: packed) and whose slices follow one another. Dies on anything it cannot do exactly.
void nvn_copy_texels(const Texture *texture, const TextureView *view, const int32_t box[6], uint64_t buffer, ptrdiff_t stride,
					 uint32_t flags, bool upload);
void nvn_copy_texture(const Texture *src, const TextureView *sv, const int32_t sb[6], const Texture *dst,
					  const TextureView *dv, const int32_t db[6], uint32_t flags);
const Texture *nvn_lookup_texture(const DescriptorPool *pool, unsigned id, TextureView *view);
uint64_t nvn_program_hash(const void *program);

// --- objects the renderer reads (nvnobj.c has the functions) ---

enum { SHADER_STAGES = 6 };

// One compiled shader stage as the game passes it: the address of the machine code in a memory pool and
// the compiler's control section in ordinary memory.
typedef struct {
	uint64_t code;
	const uint8_t *control;
} ShaderData;

typedef struct {
	Device *device;
	int stage_count;
	ShaderData stages[SHADER_STAGES];
	uint64_t hash;
	uint64_t ids[SHADER_STAGES]; // nvn_shader_id of each stage
} Program;

// The control section of a compiled shader stage (magic 0x98761234) gives the sizes of both parts. The code is
// a 0x30-byte prefix, for graphics stages a 0x50-byte program header, the instructions, and after
// `code_size` bytes the constants the instructions load from constant buffer 1.
typedef struct {
	size_t control_size, code_size, whole_size, constant_bytes;
} ShaderExtent;
// False when the control section does not look like the shader compiler's.
bool nvn_shader_extent(const ShaderData *stage, ShaderExtent *extent);
// Names a stage by its code (FNV-1a over the whole of it, constants included); 0 when it has no extent.
// Translated shaders are found under this name.
uint64_t nvn_shader_id(const ShaderData *stage);
uint64_t nvn_fnv1a(uint64_t hash, const uint8_t *bytes, size_t size);
enum { NVN_FNV_SEED_LOW = 0x84222325 };
#define NVN_FNV_SEED 0xcbf29ce484222325ull

// A descriptor is 32 bytes of a texture or sampler pool's memory. A texture's holds the texture and the view
// it was registered with; a sampler's points at a copy of the sampler's settings that the runtime keeps.
enum { DESCRIPTOR_SIZE = 32 };

typedef struct {
	const Texture *texture;
	TextureView view;
} TextureDescriptor;

enum { BORDER_FLOAT, BORDER_INT, BORDER_UINT };
typedef struct {
	uint8_t min_filter, mag_filter, wrap[3], compare_mode, compare_func, reduction_filter, border_kind;
	union {
		float f[4];
		int32_t i[4];
	} border;
	float max_anisotropy, lod_bias, lod_min, lod_max, lod_snap;
} SamplerState;

// NULL for IDs outside the pool, the "no texture" ID 0xfffff and entries nothing was registered in.
const SamplerState *nvn_lookup_sampler(const DescriptorPool *pool, unsigned id);

// State objects: small values the game fills in and binds; binding copies them into the command buffer.
typedef struct {
	uint8_t target, src_color, dst_color, src_alpha, dst_alpha, equation_color, equation_alpha;
} BlendState;
typedef struct {
	uint32_t masks; // four bits for each of eight targets
} ChannelMaskState;
typedef struct {
	uint8_t blend_enable, logic_op, alpha_func; // one blend bit for each of eight targets
} ColorState;
typedef struct {
	uint8_t enables, depth_func; // enables: DEPTH_TEST, DEPTH_WRITE, STENCIL_TEST
	uint8_t stencil_func[2];	 // front, back
	// Front, back. Four bits each, from the low end: on stencil fail, on depth fail, on depth pass.
	uint16_t stencil_ops[2];
} DepthStencilState;
enum { DEPTH_TEST = 1, DEPTH_WRITE = 2, STENCIL_TEST = 4 };
typedef struct {
	uint8_t samples, multisample, alpha_to_coverage, locations_enable;
	uint8_t locations[16]; // x in the low four bits and y in the high four, in sixteenths of a pixel
} MultisampleState;
typedef struct {
	uint8_t cull_face, front_face, polygon_mode, offset_enables;
} PolygonState;
typedef struct {
	uint8_t format, stream;
	uint16_t offset;
} VertexAttribState;
typedef struct {
	int32_t stride, divisor;
} VertexStreamState;

typedef struct {
	Device *device;
	_Atomic uint32_t signaled;
} Sync;

// A 32-bit value that commands and the game both read and write. It is in a memory pool when the game gave
// the event storage, else in the object.
typedef struct {
	const MemoryPool *pool;
	ptrdiff_t offset;
	_Atomic uint32_t own_value;
} Event;
enum { EVENT_SIGNAL_WRITE, EVENT_SIGNAL_ADD }; // how a signal changes the value

enum { WINDOW_TEXTURES_MAX = 4 };
typedef struct {
	Device *device;
	void *native_window;
	const Texture *textures[WINDOW_TEXTURES_MAX];
	int texture_count, present_interval, next_texture;
	int crop[4];
} Window;

typedef struct {
	Device *device;
	int flags;
	uint64_t submits, commands, draws, frames; // since the queue was initialized
	uint64_t carried_out;					   // the submission whose commands are being carried out, counted as `submits` is
	int64_t last_swap_ns; // previous GPU present return time, for tracing actual intervals
	int64_t next_present_ns;				   // CLOCK_MONOTONIC time the next present waits for
	const Texture *colors[8];
	TextureView color_views[8];
	int32_t scissor[4];
	bool has_scissor;
	uint64_t samples_passed;
	const DescriptorPool *texture_pool, *sampler_pool; // as the last SetTexturePool and SetSamplerPool commands left them
	unsigned surface_id, stride;
	const void *vertices, *uniforms[2];
	size_t vertex_bytes, uniform_bytes[2];
	uint64_t blend;
	uint32_t color_state;
	uint64_t shader;
	const Texture *ui_target;
	unsigned sprites;
	ptrdiff_t copy_row_stride; // SetCopyRowStride of the command list being carried out; 0: rows are packed
} Queue;

void nvn_draw_sprite(Queue *q, const Texture *source, const TextureView *view);
Device *nvn_checked_device(const Device *device, const char *function);
_Atomic uint32_t *nvn_event_value(const Event *event);

// nvncmd.c: the command buffer functions, and what the queue does with recorded commands.
extern const RtImport nvn_command_functions[];
extern const size_t nvn_command_function_count;
void nvn_queue_submit(Queue *queue, int count, const uint64_t *handles);
// Carries out one recorded command list that comes from a trace (tools/replay.c): as a submission, but the
// game's events, syncs and counters are left alone.
void nvn_queue_replay(Queue *queue, uint64_t handle);
void nvn_finalize_command_handle(Device *device, uint64_t handle);
// The thread that draws (nvncmd.c). Whether there is one; `work` carried out there after all that was posted
// before it, the caller going on at once; and a wait until everything posted has been carried out, for what
// submitted commands may still name to be given up. Without the thread nothing is ever left to wait for.
bool nvn_render_thread(void);
void nvn_render_post(void (*work)(void *), void *argument);
void nvn_render_wait(void);

#endif
