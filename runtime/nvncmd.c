// Command buffers and what the queue does with them.
//
// The game records graphics commands into memory it supplies and later submits them to the queue by handle.
// Recording here writes the runtime's own encoding of each command into that memory:
//
//   command memory   a run of 8-byte words. A command is one header word (operation, length in words, one
//                    32-bit argument) followed by its payload; pointed-to arguments are copied in. A zero
//                    word ends a run.
//   control memory   one Node for every run a recording used. A command handle is the address of a
//                    recording's first Node.
//
// When either kind of memory runs out the game's callback is asked for more, as on the console.
//
// Submitting walks the runs. Commands whose whole effect is on memory the game can read (buffer copies, uniform
// buffer updates, events, counters) are carried out here. Everything else goes to the renderer (gpu.c) when it
// is in use; without it the measured UI quads are drawn in software (sprites.c) and the rest is only counted.
#define _GNU_SOURCE
#include "nvn.h"
#include "nvncmd.h"
#include "gpu.h"
#include "gputrace.h"
#include <pthread.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

enum { OUT_OF_COMMAND_MEMORY = 0, OUT_OF_CONTROL_MEMORY = 1 };

typedef struct CommandBuffer {
	Device *device;
	void (*callback)(struct CommandBuffer *, int event, size_t min_size, void *data);
	void *callback_data;
	uint64_t *cursor, *limit; // command memory left; the word at `limit` is kept for the run's end
	uint8_t *control, *control_limit;
	Node *first, *last; // of the recording in progress
	bool recording, run_open;
} CommandBuffer;
_Static_assert(sizeof(CommandBuffer) <= 0xa0, "command buffer storage");

#define X(operation, name) [OP_##operation] = name,
static const char *const operation_names[OP_COUNT] = {OPERATIONS(X)};
#undef X

enum { WORDS_MAX = 0xffff };

// --- memory ---

static void close_run(CommandBuffer *cb) {
	if (!cb->run_open) return;
	*cb->cursor++ = OP_END_OF_RUN;
	cb->run_open = false;
}

static void add_command_memory(CommandBuffer *cb, const MemoryPool *pool, ptrdiff_t offset, size_t size) {
	if (offset < 0 || offset % 8 != 0 || size < 16 || (size_t)offset > pool->size || size > pool->size - (size_t)offset)
		rt_die("nvnCommandBufferAddCommandMemory: 0x%zx bytes at 0x%tx of a pool of 0x%zx", size, offset, pool->size);
	close_run(cb);
	cb->cursor = (uint64_t *)(void *)(pool->memory + offset);
	cb->limit = cb->cursor + size / 8 - 1;
}

static void add_control_memory(CommandBuffer *cb, void *memory, size_t size) {
	if (memory == NULL || (uintptr_t)memory % 8 != 0) rt_die("nvnCommandBufferAddControlMemory: memory at %p", memory);
	cb->control = memory;
	cb->control_limit = cb->control + size;
}

static Node *new_node(CommandBuffer *cb, const uint64_t *run) {
	if (cb->control == NULL || (size_t)(cb->control_limit - cb->control) < sizeof(Node)) {
		if (cb->callback != NULL) cb->callback(cb, OUT_OF_CONTROL_MEMORY, sizeof(Node), cb->callback_data);
		if (cb->control == NULL || (size_t)(cb->control_limit - cb->control) < sizeof(Node))
			rt_die("command buffer is out of control memory and the game's callback did not add any");
	}
	Node *node = (Node *)(void *)cb->control;
	cb->control += sizeof(Node);
	*node = (Node){NODE_MAGIC, run, NULL};
	if (cb->last != NULL) cb->last->next = node;
	else cb->first = node;
	cb->last = node;
	return node;
}

// Room for a command of `words` payload words; returns the payload.
static uint64_t *emit(CommandBuffer *cb, unsigned op, uint32_t argument, size_t words) {
	if (!cb->recording) rt_die("nvnCommandBuffer%s outside BeginRecording/EndRecording", operation_names[op]);
	if (words >= WORDS_MAX) rt_die("nvnCommandBuffer%s: %zu words do not fit one command", operation_names[op], words);
	size_t need = words + 1;
	if (cb->cursor == NULL || cb->limit - cb->cursor < (ptrdiff_t)need) {
		if (cb->callback != NULL) cb->callback(cb, OUT_OF_COMMAND_MEMORY, (need + 1) * 8, cb->callback_data);
		if (cb->cursor == NULL || cb->limit - cb->cursor < (ptrdiff_t)need)
			rt_die("command buffer is out of command memory and the game's callback did not add enough");
	}
	if (!cb->run_open) {
		new_node(cb, cb->cursor);
		cb->run_open = true;
	}
	uint64_t *header = cb->cursor;
	cb->cursor += need;
	*header = op | (uint64_t)need << 16 | (uint64_t)argument << 32;
	return header + 1;
}

static uint64_t pair(uint32_t low, uint32_t high) {
	return low | (uint64_t)high << 32;
}

static uint32_t float_bits(float value) {
	uint32_t bits;
	memcpy(&bits, &value, sizeof bits);
	return bits;
}

static size_t words_for(size_t bytes) {
	return (bytes + 7) / 8;
}

// Copies `bytes` into a payload and clears what is left of its last word.
static void put_bytes(uint64_t *payload, const void *bytes, size_t size) {
	if (size % 8 != 0) payload[size / 8] = 0;
	memcpy(payload, bytes, size);
}

static uint32_t count_checked(int count, int max, const char *function) {
	if (count < 0 || count > max) rt_die("%s: count %d", function, count);
	return (uint32_t)count;
}

// --- recording ---

static NvnBoolean command_buffer_initialize(CommandBuffer *cb, Device *device) {
	*cb = (CommandBuffer){.device = nvn_checked_device(device, "nvnCommandBufferInitialize")};
	return 1;
}

static void command_buffer_finalize(CommandBuffer *cb) {
	cb->device = NULL;
}

static void set_memory_callback(CommandBuffer *cb, void (*callback)(CommandBuffer *, int, size_t, void *)) {
	cb->callback = callback;
}

static void set_memory_callback_data(CommandBuffer *cb, void *data) {
	cb->callback_data = data;
}

static void begin_recording(CommandBuffer *cb) {
	if (cb->recording) rt_die("nvnCommandBufferBeginRecording: already recording");
	cb->recording = true;
	cb->run_open = false;
	cb->first = cb->last = NULL;
}

static uint64_t end_recording(CommandBuffer *cb) {
	if (!cb->recording) rt_die("nvnCommandBufferEndRecording: not recording");
	close_run(cb);
	if (cb->first == NULL) new_node(cb, NULL);
	cb->recording = false;
	return (uint64_t)(uintptr_t)cb->first;
}

static NvnBoolean is_recording(const CommandBuffer *cb) {
	return cb->recording;
}

// State objects are copied whole. The largest, the multisample state, is 24 bytes.
#define BIND_STATE(function, op, bytes)                                   \
	static void function(CommandBuffer *cb, const void *state) {          \
		put_bytes(emit(cb, op, 0, words_for(bytes)), state, bytes);       \
	}
BIND_STATE(bind_blend_state, OP_BIND_BLEND_STATE, 8)
BIND_STATE(bind_channel_mask_state, OP_BIND_CHANNEL_MASK_STATE, 4)
BIND_STATE(bind_color_state, OP_BIND_COLOR_STATE, 4)
BIND_STATE(bind_depth_stencil_state, OP_BIND_DEPTH_STENCIL_STATE, 8)
BIND_STATE(bind_multisample_state, OP_BIND_MULTISAMPLE_STATE, 24)
BIND_STATE(bind_polygon_state, OP_BIND_POLYGON_STATE, 4)

static void bind_vertex_attrib_state(CommandBuffer *cb, int count, const void *states) {
	uint32_t n = count_checked(count, 32, "nvnCommandBufferBindVertexAttribState");
	put_bytes(emit(cb, OP_BIND_VERTEX_ATTRIB_STATE, n, words_for(n * 4)), states, n * 4);
}

static void bind_vertex_stream_state(CommandBuffer *cb, int count, const void *states) {
	uint32_t n = count_checked(count, 32, "nvnCommandBufferBindVertexStreamState");
	put_bytes(emit(cb, OP_BIND_VERTEX_STREAM_STATE, n, n), states, n * 8);
}

static void bind_program(CommandBuffer *cb, const void *program, int stages) {
	emit(cb, OP_BIND_PROGRAM, (uint32_t)stages, 1)[0] = (uintptr_t)program;
}


static void bind_ranges(CommandBuffer *cb, unsigned op, int slot, int first, int count, const BufferRange *ranges) {
	uint32_t n = count_checked(count, 64, operation_names[op]);
	uint64_t *payload = emit(cb, op, (uint32_t)slot, 1 + 2 * (size_t)n);
	payload[0] = pair((uint32_t)first, n);
	memcpy(payload + 1, ranges, n * sizeof *ranges);
}

static void bind_vertex_buffers(CommandBuffer *cb, int first, int count, const BufferRange *ranges) {
	bind_ranges(cb, OP_BIND_VERTEX_BUFFERS, 0, first, count, ranges);
}

static void bind_uniform_buffers(CommandBuffer *cb, int stage, int first, int count, const BufferRange *ranges) {
	bind_ranges(cb, OP_BIND_UNIFORM_BUFFERS, stage, first, count, ranges);
}

static void bind_uniform_buffer(CommandBuffer *cb, int stage, int index, uint64_t address, size_t size) {
	bind_ranges(cb, OP_BIND_UNIFORM_BUFFERS, stage, index, 1, &(BufferRange){address, size});
}

static void bind_storage_buffers(CommandBuffer *cb, int stage, int first, int count, const BufferRange *ranges) {
	bind_ranges(cb, OP_BIND_STORAGE_BUFFERS, stage, first, count, ranges);
}

static void bind_storage_buffer(CommandBuffer *cb, int stage, int index, uint64_t address, size_t size) {
	bind_ranges(cb, OP_BIND_STORAGE_BUFFERS, stage, index, 1, &(BufferRange){address, size});
}

static void bind_handles(CommandBuffer *cb, unsigned op, int stage, int first, int count, const uint64_t *handles) {
	uint32_t n = count_checked(count, 256, operation_names[op]);
	uint64_t *payload = emit(cb, op, (uint32_t)stage, 1 + (size_t)n);
	payload[0] = pair((uint32_t)first, n);
	memcpy(payload + 1, handles, n * sizeof *handles);
}

static void bind_images(CommandBuffer *cb, int stage, int first, int count, const uint64_t *handles) {
	bind_handles(cb, OP_BIND_IMAGES, stage, first, count, handles);
}

static void bind_separate_textures(CommandBuffer *cb, int stage, int first, int count, const uint64_t *handles) {
	bind_handles(cb, OP_BIND_SEPARATE_TEXTURES, stage, first, count, handles);
}

static void bind_separate_samplers(CommandBuffer *cb, int stage, int first, int count, const uint64_t *handles) {
	bind_handles(cb, OP_BIND_SEPARATE_SAMPLERS, stage, first, count, handles);
}


static void put_target(uint64_t *payload, const Texture *texture, const TextureView *view) {
	payload[0] = (uintptr_t)texture;
	payload[1] = payload[2] = payload[3] = 0;
	if (view != NULL) memcpy(payload + 1, view, sizeof *view);
}


static void put_region(uint64_t *payload, const CopyRegion *region) {
	memcpy(payload, region, sizeof *region);
}

static void set_render_targets(CommandBuffer *cb, int color_count, const Texture *const *colors,
							   const TextureView *const *color_views, const Texture *depth, const TextureView *depth_view) {
	uint32_t n = count_checked(color_count, 8, "nvnCommandBufferSetRenderTargets");
	uint64_t *payload = emit(cb, OP_SET_RENDER_TARGETS, n, ((size_t)n + 1) * TARGET_WORDS);
	for (uint32_t i = 0; i < n; i++)
		put_target(payload + i * TARGET_WORDS, colors[i], color_views != NULL ? color_views[i] : NULL);
	put_target(payload + n * TARGET_WORDS, depth, depth_view);
}

static void set_viewports(CommandBuffer *cb, int first, int count, const float *rectangles) {
	uint32_t n = count_checked(count, 16, "nvnCommandBufferSetViewports");
	uint64_t *payload = emit(cb, OP_SET_VIEWPORTS, n, 1 + 2 * (size_t)n);
	payload[0] = (uint32_t)first;
	memcpy(payload + 1, rectangles, n * 4 * sizeof *rectangles);
}

static void set_scissor(CommandBuffer *cb, int x, int y, int width, int height) {
	uint64_t *payload = emit(cb, OP_SET_SCISSOR, 0, 2);
	payload[0] = pair((uint32_t)x, (uint32_t)y);
	payload[1] = pair((uint32_t)width, (uint32_t)height);
}

static void set_depth_range(CommandBuffer *cb, float near, float far) {
	emit(cb, OP_SET_DEPTH_RANGE, 0, 1)[0] = pair(float_bits(near), float_bits(far));
}

static void set_depth_bounds(CommandBuffer *cb, NvnBoolean enable, float near, float far) {
	emit(cb, OP_SET_DEPTH_BOUNDS, enable, 1)[0] = pair(float_bits(near), float_bits(far));
}

static void set_blend_color(CommandBuffer *cb, const float *color) {
	memcpy(emit(cb, OP_SET_BLEND_COLOR, 0, 2), color, 4 * sizeof *color);
}

static void set_stencil_mask(CommandBuffer *cb, int faces, int mask) {
	emit(cb, OP_SET_STENCIL_MASK, (uint32_t)faces, 1)[0] = (uint32_t)mask;
}

static void set_stencil_ref(CommandBuffer *cb, int faces, int ref) {
	emit(cb, OP_SET_STENCIL_REF, (uint32_t)faces, 1)[0] = (uint32_t)ref;
}

static void set_stencil_value_mask(CommandBuffer *cb, int faces, int mask) {
	emit(cb, OP_SET_STENCIL_VALUE_MASK, (uint32_t)faces, 1)[0] = (uint32_t)mask;
}

static void set_patch_size(CommandBuffer *cb, int size) {
	emit(cb, OP_SET_PATCH_SIZE, (uint32_t)size, 0);
}

static void set_polygon_offset_clamp(CommandBuffer *cb, float factor, float units, float clamp) {
	uint64_t *payload = emit(cb, OP_SET_POLYGON_OFFSET_CLAMP, 0, 2);
	payload[0] = pair(float_bits(factor), float_bits(units));
	payload[1] = float_bits(clamp);
}

static void set_copy_row_stride(CommandBuffer *cb, ptrdiff_t stride) {
	emit(cb, OP_SET_COPY_ROW_STRIDE, 0, 1)[0] = (uint64_t)stride;
}

static void set_texture_pool(CommandBuffer *cb, const DescriptorPool *pool) {
	emit(cb, OP_SET_TEXTURE_POOL, 0, 1)[0] = (uintptr_t)pool;
}

static void set_sampler_pool(CommandBuffer *cb, const DescriptorPool *pool) {
	emit(cb, OP_SET_SAMPLER_POOL, 0, 1)[0] = (uintptr_t)pool;
}

static void set_shader_scratch_memory(CommandBuffer *cb, const MemoryPool *pool, ptrdiff_t offset, size_t size) {
	uint64_t *payload = emit(cb, OP_SET_SHADER_SCRATCH_MEMORY, 0, 3);
	payload[0] = (uintptr_t)pool;
	payload[1] = (uint64_t)offset;
	payload[2] = size;
}

static void clear_color(CommandBuffer *cb, int index, const float *rgba, int mask) {
	if ((unsigned)index >= 8 || (mask & ~15)) rt_die("nvnCommandBufferClearColor: index %d mask %d", index, mask);
	uint64_t *payload = emit(cb, OP_CLEAR_COLOR, index, 3);
	payload[0] = mask;
	memcpy(payload + 1, rgba, 4 * sizeof(float));
}

static void clear_depth_stencil(CommandBuffer *cb, float depth, NvnBoolean depth_mask, int stencil, int stencil_mask) {
	uint64_t *payload = emit(cb, OP_CLEAR_DEPTH_STENCIL, depth_mask, 2);
	payload[0] = pair(float_bits(depth), (uint32_t)stencil);
	payload[1] = (uint32_t)stencil_mask;
}

// The color is four floats, or four unsigned integers for ClearTextureui.
static void clear_texture_as(CommandBuffer *cb, unsigned op, const Texture *texture, const TextureView *view,
							 const CopyRegion *region, const void *color, int mask) {
	uint64_t *payload = emit(cb, op, (uint32_t)mask, TARGET_WORDS + REGION_WORDS + 2);
	put_target(payload, texture, view);
	put_region(payload + TARGET_WORDS, region);
	memcpy(payload + TARGET_WORDS + REGION_WORDS, color, 16);
}

static void clear_texture(CommandBuffer *cb, const Texture *texture, const TextureView *view, const CopyRegion *region,
						  const float *color, int mask) {
	clear_texture_as(cb, OP_CLEAR_TEXTURE, texture, view, region, color, mask);
}

static void clear_texture_ui(CommandBuffer *cb, const Texture *texture, const TextureView *view, const CopyRegion *region,
							 const uint32_t *color, int mask) {
	clear_texture_as(cb, OP_CLEAR_TEXTURE_UI, texture, view, region, color, mask);
}

static void copy_buffer_to_buffer(CommandBuffer *cb, uint64_t source, uint64_t destination, size_t size, int flags) {
	uint64_t *payload = emit(cb, OP_COPY_BUFFER_TO_BUFFER, (uint32_t)flags, 3);
	payload[0] = source;
	payload[1] = destination;
	payload[2] = size;
}

static void copy_buffer_to_texture(CommandBuffer *cb, uint64_t source, const Texture *texture, const TextureView *view,
								   const CopyRegion *region, int flags) {
	uint64_t *payload = emit(cb, OP_COPY_BUFFER_TO_TEXTURE, (uint32_t)flags, 1 + TARGET_WORDS + REGION_WORDS);
	payload[0] = source;
	put_target(payload + 1, texture, view);
	put_region(payload + 1 + TARGET_WORDS, region);
}

static void copy_texture_to_buffer(CommandBuffer *cb, const Texture *texture, const TextureView *view,
								   const CopyRegion *region, uint64_t destination, int flags) {
	uint64_t *payload = emit(cb, OP_COPY_TEXTURE_TO_BUFFER, (uint32_t)flags, 1 + TARGET_WORDS + REGION_WORDS);
	payload[0] = destination;
	put_target(payload + 1, texture, view);
	put_region(payload + 1 + TARGET_WORDS, region);
}

static void copy_texture_to_texture(CommandBuffer *cb, const Texture *source, const TextureView *source_view,
									const CopyRegion *source_region, const Texture *destination,
									const TextureView *destination_view, const CopyRegion *destination_region, int flags) {
	uint64_t *payload = emit(cb, OP_COPY_TEXTURE_TO_TEXTURE, (uint32_t)flags, 2 * (TARGET_WORDS + REGION_WORDS));
	put_target(payload, source, source_view);
	put_region(payload + TARGET_WORDS, source_region);
	put_target(payload + TARGET_WORDS + REGION_WORDS, destination, destination_view);
	put_region(payload + 2 * TARGET_WORDS + REGION_WORDS, destination_region);
}

static void downsample_as(CommandBuffer *cb, unsigned op, const Texture *source, const TextureView *source_view,
						  const Texture *destination, const TextureView *destination_view) {
	uint64_t *payload = emit(cb, op, 0, 2 * TARGET_WORDS);
	put_target(payload, source, source_view);
	put_target(payload + TARGET_WORDS, destination, destination_view);
}

static void downsample_texture_view(CommandBuffer *cb, const Texture *source, const TextureView *source_view,
									const Texture *destination, const TextureView *destination_view) {
	downsample_as(cb, OP_DOWNSAMPLE_TEXTURE_VIEW, source, source_view, destination, destination_view);
}

static void tiled_downsample_texture_view(CommandBuffer *cb, const Texture *source, const TextureView *source_view,
										  const Texture *destination, const TextureView *destination_view) {
	downsample_as(cb, OP_TILED_DOWNSAMPLE_TEXTURE_VIEW, source, source_view, destination, destination_view);
}

static void dispatch_compute(CommandBuffer *cb, int x, int y, int z) {
	uint64_t *payload = emit(cb, OP_DISPATCH_COMPUTE, 0, 2);
	payload[0] = pair((uint32_t)x, (uint32_t)y);
	payload[1] = (uint32_t)z;
}

static void dispatch_compute_indirect(CommandBuffer *cb, uint64_t arguments) {
	emit(cb, OP_DISPATCH_COMPUTE_INDIRECT, 0, 1)[0] = arguments;
}

static void draw_arrays(CommandBuffer *cb, int mode, int first, int count) {
	emit(cb, OP_DRAW_ARRAYS, (uint32_t)mode, 1)[0] = pair((uint32_t)first, (uint32_t)count);
}

static void draw_elements_instanced(CommandBuffer *cb, int mode, int index_type, int count, uint64_t indices,
									int base_vertex, int base_instance, int instance_count) {
	uint64_t *payload = emit(cb, OP_DRAW_ELEMENTS_INSTANCED, (uint32_t)mode | (uint32_t)index_type << 8, 3);
	payload[0] = pair((uint32_t)count, (uint32_t)instance_count);
	payload[1] = indices;
	payload[2] = pair((uint32_t)base_vertex, (uint32_t)base_instance);
}

static void multi_draw_arrays_indirect_count(CommandBuffer *cb, int mode, uint64_t draws, uint64_t draw_count,
											 int max_draw_count, ptrdiff_t stride) {
	uint64_t *payload = emit(cb, OP_MULTI_DRAW_ARRAYS_INDIRECT_COUNT, (uint32_t)mode, 3);
	payload[0] = draws;
	payload[1] = draw_count;
	payload[2] = pair((uint32_t)max_draw_count, (uint32_t)stride);
}

static void multi_draw_elements_indirect_count(CommandBuffer *cb, int mode, int index_type, uint64_t indices,
											   uint64_t draws, uint64_t draw_count, int max_draw_count, ptrdiff_t stride) {
	uint64_t *payload = emit(cb, OP_MULTI_DRAW_ELEMENTS_INDIRECT_COUNT, (uint32_t)mode | (uint32_t)index_type << 8, 4);
	payload[0] = indices;
	payload[1] = draws;
	payload[2] = draw_count;
	payload[3] = pair((uint32_t)max_draw_count, (uint32_t)stride);
}

static void barrier(CommandBuffer *cb, int bits) {
	emit(cb, OP_BARRIER, (uint32_t)bits, 0);
}

static void report_counter(CommandBuffer *cb, int counter, uint64_t destination) {
	emit(cb, OP_REPORT_COUNTER, (uint32_t)counter, 1)[0] = destination;
}

static void reset_counter(CommandBuffer *cb, int counter) {
	emit(cb, OP_RESET_COUNTER, (uint32_t)counter, 0);
}

static void signal_event(CommandBuffer *cb, const Event *event, int mode, int location, int flags, uint32_t value) {
	uint64_t *payload = emit(cb, OP_SIGNAL_EVENT, value, 2);
	payload[0] = (uintptr_t)event;
	payload[1] = (uint64_t)(uint8_t)mode | (uint64_t)(uint8_t)location << 8 | (uint64_t)(uint32_t)flags << 32;
}

static void wait_event(CommandBuffer *cb, const Event *event, int mode, uint32_t value) {
	uint64_t *payload = emit(cb, OP_WAIT_EVENT, value, 2);
	payload[0] = (uintptr_t)event;
	payload[1] = (uint32_t)mode;
}

static void wait_sync(CommandBuffer *cb, const Sync *sync) {
	emit(cb, OP_WAIT_SYNC, 0, 1)[0] = (uintptr_t)sync;
}

// The new contents travel with the command.
static void update_uniform_buffer(CommandBuffer *cb, uint64_t buffer, size_t buffer_size, ptrdiff_t offset, size_t size,
								  const void *data) {
	if (offset < 0 || (size_t)offset > buffer_size || size > buffer_size - (size_t)offset || size > 0xffffffff)
		rt_die("nvnCommandBufferUpdateUniformBuffer: 0x%zx bytes at 0x%tx of a buffer of 0x%zx", size, offset, buffer_size);
	uint64_t *payload = emit(cb, OP_UPDATE_UNIFORM_BUFFER, (uint32_t)size, 1 + words_for(size));
	payload[0] = buffer + (uint64_t)offset;
	put_bytes(payload + 1, data, size);
}

static void put_label(CommandBuffer *cb, unsigned op, int domain, const char *label) {
	size_t size = strlen(label) + 1;
	put_bytes(emit(cb, op, (uint32_t)domain, words_for(size)), label, size);
}

static void insert_debug_marker_dynamic(CommandBuffer *cb, int domain, const char *label) {
	put_label(cb, OP_INSERT_DEBUG_MARKER, domain, label);
}

static void push_debug_group_dynamic(CommandBuffer *cb, int domain, const char *label) {
	put_label(cb, OP_PUSH_DEBUG_GROUP, domain, label);
}

static void pop_debug_group(CommandBuffer *cb) {
	emit(cb, OP_POP_DEBUG_GROUP, 0, 0);
}

// --- the queue's side ---

static FILE *dump;

static void dump_command(unsigned op, uint32_t argument, const uint64_t *payload, size_t words) {
	fprintf(dump, "  %s %x", operation_names[op], argument);
	if (op == OP_INSERT_DEBUG_MARKER || op == OP_PUSH_DEBUG_GROUP) fprintf(dump, " \"%s\"", (const char *)payload);
	else
		for (size_t i = 0; i < words && i < 24; i++) fprintf(dump, " %llx", (unsigned long long)payload[i]);
	fputc('\n', dump);
}

enum { EVENT_WAIT_EQUAL, EVENT_WAIT_GEQUAL_WRAP };

static int clip(int64_t x, int limit) {
	return x <= 0 ? 0 : x > limit ? limit : (int)x;
}

static void clear_target(Queue *q, unsigned index, const uint64_t *payload) {
	const Texture *t = q->colors[index];
	const TextureView *v = &q->color_views[index];
	if (!t || !payload[0]) return;
	const TextureShape *s = &t->shape;
	int format = v->set & VIEW_FORMAT ? v->format : s->format;
	int level = v->set & VIEW_LEVELS ? v->base_level : 0;
	if ((unsigned)level >= (unsigned)s->levels) rt_die("ClearColor: invalid mip %d", level);
	int w = nvn_level_extent(s->width, level), h = nvn_level_extent(s->height, level);
	int left = 0, top = 0, right = w, bottom = h;
	if (q->has_scissor) {
		left = clip(q->scissor[0], w);
		top = clip(q->scissor[1], h);
		right = clip((int64_t)q->scissor[0] + q->scissor[2], w);
		bottom = clip((int64_t)q->scissor[1] + q->scissor[3], h);
	}
	if (rt_config.trace) rt_trace("nvn ClearColor target=%u format=%d %dx%d rect=%d,%d-%d,%d", index, format, w, h, left, top, right, bottom);
	if (left >= right || top >= bottom) return;
	if (format <= 0 || format >= nvn_format_count || nvn_formats[format].width != 1 || w > TEXTURE_EXTENT_MAX)
		rt_die("ClearColor: invalid format or extent");
	float rgba[4];
	memcpy(rgba, payload + 1, sizeof rgba);
	// A zero clear has the same representation on all uncompressed color surfaces. For
	// non-zero values convert each enabled channel according to the storage type.
	unsigned bytes = nvn_formats[format].bytes;
	uint8_t pixel[16] = {0}, mask[16] = {0};
	if (payload[0] == 15 && !payload[1] && !payload[2]) memset(mask, 255, bytes);
	else if (format == 63) { // R11G11B10 unsigned float: five exponent bits, no sign bit
		uint32_t packed = 0, bits = 0;
		for (unsigned i = 0; i < 3; i++) {
			if (!(payload[0] & (1u << i))) continue;
			unsigned drop = i == 2 ? 5 : 4;
			_Float16 half = rgba[i] > 0 ? rgba[i] : 0;
			uint16_t raw;
			memcpy(&raw, &half, 2);
			unsigned rounded = (raw + ((1u << (drop - 1)) - 1) + ((raw >> drop) & 1)) >> drop;
			packed |= rounded << (11 * i);
			bits |= (0x7fffu >> drop) << (11 * i);
		}
		memcpy(pixel, &packed, 4);
		memcpy(mask, &bits, 4);
	}
	else {
		unsigned channels, unit;
		switch (format) {
		case 1: case 13: case 37: case 56: unit = 1; break;
		case 5: case 6: case 17: case 18: case 41: case 42: unit = 2; break;
		case 10: case 11: case 12: case 22: case 34: case 46: unit = 4; break;
		default: rt_die("ClearColor: unsupported format %d", format);
		}
		channels = bytes / unit;
		for (unsigned i = 0; i < channels; i++) {
			if (!(payload[0] & (1u << i))) continue;
			memset(mask + i * unit, 255, unit);
			float x = rgba[i];
			if (unit == 1) pixel[i] = !(x > 0) ? 0 : x >= 1 ? 255 : (uint8_t)(x * 255 + 0.5f);
			else if (format == 6 || format == 18 || format == 42) {
				uint16_t unorm = !(x > 0) ? 0 : x >= 1 ? 65535 : (uint16_t)(x * 65535 + 0.5f);
				memcpy(pixel + i * unit, &unorm, 2);
			} else if (unit == 2) {
				_Float16 half = x;
				memcpy(pixel + i * unit, &half, 2);
			} else memcpy(pixel + i * unit, &x, 4);
		}
	}
	uint8_t row[4096];
	bool full = true;
	for (unsigned i = 0; i < bytes; i++) full &= mask[i] == 255;
	int chunk = sizeof row / bytes;
	if (full) for (int i = 0; i < chunk; i++) memcpy(row + i * bytes, pixel, bytes);
	for (int y = top; y < bottom; y++) {
		for (int x = left; x < right; x += chunk) {
			int count = right - x < chunk ? right - x : chunk;
			int32_t box[6] = {x, y, 0, count, 1, 1};
			if (!full) {
				nvn_copy_texels(t, v, box, (uintptr_t)row, 0, 0, false);
				for (unsigned i = 0; i < count * bytes; i++) row[i] = (row[i] & ~mask[i % bytes]) | pixel[i % bytes];
			}
			nvn_copy_texels(t, v, box, (uintptr_t)row, 0, 0, true);
		}
	}
}

static void dump_vector(const char *name, const void *bytes, size_t size, size_t limit) {
	if (!bytes) return;
	fprintf(dump, "    %s", name);
	for (size_t i = 0; i < limit && i < size / 4; i++) {
		float x;
		memcpy(&x, (const uint8_t *)bytes + 4 * i, 4);
		fprintf(dump, " %.6g", (double)x);
	}
	fputc('\n', dump);
}

static void draw_quad(Queue *q) {
	if (q->stride != 20 || !q->vertices || q->vertex_bytes < 80 || !q->colors[0]) return;
	TextureView view = {0};
	const Texture *t = nvn_lookup_texture(q->texture_pool, q->surface_id, &view);
	bool detailed = dump && (!q->frames || q->frames + 1 == rt_config.frame_limit);
	if (detailed) {
		fprintf(dump, "    quad %u dst=%dx%d", q->surface_id, q->colors[0]->shape.width, q->colors[0]->shape.height);
		if (t) fprintf(dump, " src=%dx%d format=%d layout=%llx", t->shape.width, t->shape.height, t->shape.format, (unsigned long long)t->shape.packaged_layout);
		fprintf(dump, " shader=%llx", (unsigned long long)q->shader);
		fputc('\n', dump);
		dump_vector("vertices", q->vertices, q->vertex_bytes, 20);
		dump_vector("transform", q->uniforms[0], q->uniform_bytes[0], 16);
		dump_vector("material", q->uniforms[1], q->uniform_bytes[1], 18);
	}
	uint64_t before = q->samples_passed;
	nvn_draw_sprite(q, t, &view);
	if (detailed) fprintf(dump, "    samples %llu frame=%llu\n", (unsigned long long)(q->samples_passed - before),
						  (unsigned long long)(q->frames + 1));
}

// Fast path when the GLES renderer (`gpu == true`) is active: skip software-UI-only bookkeeping
// (program hash, sprite texture/vertex/uniform/blend/color/render-target/scissor state) and only execute
// descriptor pool bindings, CPU-memory transfers, and sync/event/counter operations.
static void carry_out_gpu(Queue *queue, unsigned op, uint32_t argument, const uint64_t *payload, bool replay) {
	switch (op) {
	case OP_SET_TEXTURE_POOL:
		queue->texture_pool = (const DescriptorPool *)(uintptr_t)payload[0];
		break;
	case OP_SET_SAMPLER_POOL:
		queue->sampler_pool = (const DescriptorPool *)(uintptr_t)payload[0];
		break;
	case OP_SET_COPY_ROW_STRIDE:
		queue->copy_row_stride = (ptrdiff_t)payload[0];
		break;
	case OP_COPY_BUFFER_TO_TEXTURE:
	case OP_COPY_TEXTURE_TO_BUFFER: {
		if (op == OP_COPY_BUFFER_TO_TEXTURE && gpu_copy_in(queue, payload)) break;
		const Texture *texture = (const Texture *)(uintptr_t)payload[1];
		TextureView view;
		CopyRegion region;
		memcpy(&view, payload + 2, sizeof view);
		memcpy(&region, payload + 1 + TARGET_WORDS, sizeof region);
		nvn_copy_texels(texture, &view, region.box, payload[0], queue->copy_row_stride, argument, op == OP_COPY_BUFFER_TO_TEXTURE);
		if (rt_config.trace && view.base_level == 0)
			rt_trace("nvn transfer %s format=%d size=%dx%d stride=%td", operation_names[op], texture->shape.format,
					 region.box[3], region.box[4], queue->copy_row_stride);
		break;
	}
	case OP_COPY_BUFFER_TO_BUFFER:
		memmove((void *)(uintptr_t)payload[1], (const void *)(uintptr_t)payload[0], payload[2]);
		break;
	case OP_UPDATE_UNIFORM_BUFFER:
		memcpy((void *)(uintptr_t)payload[0], payload + 1, argument);
		break;
	case OP_SIGNAL_EVENT:
		if (!replay) {
			_Atomic uint32_t *value = nvn_event_value((const Event *)(uintptr_t)payload[0]);
			int mode = (uint8_t)payload[1];
			if (mode == EVENT_SIGNAL_WRITE) atomic_store(value, argument);
			else if (mode == EVENT_SIGNAL_ADD) atomic_fetch_add(value, argument);
			else rt_die("nvnCommandBufferSignalEvent: mode %d", mode);
		}
		break;
	case OP_WAIT_EVENT:
		if (!replay) {
			uint32_t value = atomic_load(nvn_event_value((const Event *)(uintptr_t)payload[0]));
			int mode = (int)payload[1];
			bool over = mode == EVENT_WAIT_EQUAL ? value == argument : (int32_t)(value - argument) >= 0;
			if (mode != EVENT_WAIT_EQUAL && mode != EVENT_WAIT_GEQUAL_WRAP) rt_die("nvnCommandBufferWaitEvent: mode %d", mode);
			if (!over) rt_die("a submitted WaitEvent waits for %u (mode %d) while the event is at %u", argument, mode, value);
		}
		break;
	case OP_WAIT_SYNC:
		if (!replay && !atomic_load(&((const Sync *)(uintptr_t)payload[0])->signaled))
			rt_die("a submitted WaitSync waits for a sync that is not in the queue");
		break;
	case OP_RESET_COUNTER:
		if (!replay) {
			if (argument != 1) rt_die("ResetCounter: unsupported counter %u", argument);
			queue->samples_passed = 0;
		}
		break;
	case OP_REPORT_COUNTER:
		if (!replay) {
			if (argument > 1 || !payload[0]) rt_die("ReportCounter: invalid counter %u or destination", argument);
			struct timespec now;
			clock_gettime(CLOCK_MONOTONIC, &now);
			uint64_t ns = (uint64_t)now.tv_sec * 1000000000 + now.tv_nsec;
			uint64_t report[] = {argument ? queue->samples_passed : ns, ns};
			memcpy((void *)(uintptr_t)payload[0], report, sizeof report);
		}
		break;
	default:
		break;
	}
}

// `gpu`: the renderer draws; textures are its business and their memory is not touched here.
// `replay`: the commands come from a trace; the game's events, syncs and counters are not there to be touched.
static void carry_out(Queue *queue, unsigned op, uint32_t argument, const uint64_t *payload, bool gpu, bool replay) {
	if (replay && (op == OP_SIGNAL_EVENT || op == OP_WAIT_EVENT || op == OP_WAIT_SYNC || op == OP_RESET_COUNTER || op == OP_REPORT_COUNTER)) return;
	switch (op) {
	case OP_BIND_PROGRAM:
		if (argument & 2) queue->shader = nvn_program_hash((const void *)(uintptr_t)payload[0]);
		break;
	case OP_SET_TEXTURE_POOL:
		queue->texture_pool = (const DescriptorPool *)(uintptr_t)payload[0];
		break;
	case OP_SET_SAMPLER_POOL:
		queue->sampler_pool = (const DescriptorPool *)(uintptr_t)payload[0];
		break;
	case OP_BIND_SEPARATE_TEXTURES: {
		unsigned first = (uint32_t)payload[0], count = payload[0] >> 32;
		if (argument == 1 && first <= 10 && count > 10 - first) queue->surface_id = payload[1 + 10 - first] & 0xfffff;
		break;
	}
	case OP_BIND_VERTEX_BUFFERS:
		if ((uint32_t)payload[0] == 0 && payload[0] >> 32) {
			queue->vertices = (const void *)(uintptr_t)payload[1];
			queue->vertex_bytes = payload[2];
		}
		break;
	case OP_BIND_VERTEX_STREAM_STATE:
		queue->stride = argument ? (uint32_t)payload[0] : 0;
		break;
	case OP_BIND_BLEND_STATE: queue->blend = payload[0]; break;
	case OP_BIND_COLOR_STATE: queue->color_state = payload[0]; break;
	case OP_BIND_UNIFORM_BUFFERS:
		if (argument < 2 && !(uint32_t)payload[0] && payload[0] >> 32) {
			queue->uniforms[argument] = (const void *)(uintptr_t)payload[1];
			queue->uniform_bytes[argument] = payload[2];
		}
		break;
	case OP_DRAW_ARRAYS:
		if (!gpu && argument == 5 && payload[0] == pair(0, 4)) draw_quad(queue);
		break;
	case OP_SET_RENDER_TARGETS:
		memset(queue->colors, 0, sizeof queue->colors);
		for (unsigned i = 0; i < argument; i++) {
			queue->colors[i] = (const Texture *)(uintptr_t)payload[i * TARGET_WORDS];
			memcpy(queue->color_views + i, payload + i * TARGET_WORDS + 1, sizeof(TextureView));
		}
		break;
	case OP_SET_SCISSOR:
		memcpy(queue->scissor, payload, sizeof queue->scissor);
		queue->has_scissor = true;
		break;
	case OP_CLEAR_COLOR:
		if (!gpu) clear_target(queue, argument, payload);
		break;
	case OP_SET_COPY_ROW_STRIDE:
		queue->copy_row_stride = (ptrdiff_t)payload[0];
		break;
	case OP_COPY_TEXTURE_TO_TEXTURE: {
		if (gpu) break;
		const uint64_t *dst = payload + TARGET_WORDS + REGION_WORDS;
		TextureView sv, dv;
		CopyRegion sb, db;
		memcpy(&sv, payload + 1, sizeof sv);
		memcpy(&dv, dst + 1, sizeof dv);
		memcpy(&sb, payload + TARGET_WORDS, sizeof sb);
		memcpy(&db, dst + TARGET_WORDS, sizeof db);
		nvn_copy_texture((const Texture *)(uintptr_t)payload[0], &sv, sb.box,
						 (const Texture *)(uintptr_t)dst[0], &dv, db.box, argument);
		break;
	}
	case OP_COPY_BUFFER_TO_TEXTURE:
	case OP_COPY_TEXTURE_TO_BUFFER: {
		const Texture *texture = (const Texture *)(uintptr_t)payload[1];
		TextureView view;
		CopyRegion region;
		memcpy(&view, payload + 2, sizeof view);
		memcpy(&region, payload + 1 + TARGET_WORDS, sizeof region);
		// The renderer may take the texels straight into its texture, and then the memory is not written at all.
		if (op == OP_COPY_BUFFER_TO_TEXTURE && gpu && gpu_copy_in(queue, payload)) break;
		nvn_copy_texels(texture, &view, region.box, payload[0], queue->copy_row_stride, argument, op == OP_COPY_BUFFER_TO_TEXTURE);
		if (rt_config.trace && view.base_level == 0)
			rt_trace("nvn transfer %s format=%d size=%dx%d stride=%td", operation_names[op], texture->shape.format,
					 region.box[3], region.box[4], queue->copy_row_stride);
		break;
	}
	case OP_COPY_BUFFER_TO_BUFFER:
		memmove((void *)(uintptr_t)payload[1], (const void *)(uintptr_t)payload[0], payload[2]);
		break;
	case OP_UPDATE_UNIFORM_BUFFER:
		memcpy((void *)(uintptr_t)payload[0], payload + 1, argument);
		break;
	case OP_SIGNAL_EVENT: {
		_Atomic uint32_t *value = nvn_event_value((const Event *)(uintptr_t)payload[0]);
		int mode = (uint8_t)payload[1];
		if (mode == EVENT_SIGNAL_WRITE) atomic_store(value, argument);
		else if (mode == EVENT_SIGNAL_ADD) atomic_fetch_add(value, argument);
		else rt_die("nvnCommandBufferSignalEvent: mode %d", mode);
		break;
	}
	// Commands run on the thread that submits them, so a wait that is not already over would never end.
	case OP_WAIT_EVENT: {
		uint32_t value = atomic_load(nvn_event_value((const Event *)(uintptr_t)payload[0]));
		int mode = (int)payload[1];
		bool over = mode == EVENT_WAIT_EQUAL ? value == argument : (int32_t)(value - argument) >= 0;
		if (mode != EVENT_WAIT_EQUAL && mode != EVENT_WAIT_GEQUAL_WRAP) rt_die("nvnCommandBufferWaitEvent: mode %d", mode);
		if (!over) rt_die("a submitted WaitEvent waits for %u (mode %d) while the event is at %u", argument, mode, value);
		break;
	}
	case OP_WAIT_SYNC:
		if (!atomic_load(&((const Sync *)(uintptr_t)payload[0])->signaled)) rt_die("a submitted WaitSync waits for a sync that is not in the queue");
		break;
	case OP_RESET_COUNTER:
		if (argument != 1) rt_die("ResetCounter: unsupported counter %u", argument);
		queue->samples_passed = 0;
		break;
	case OP_REPORT_COUNTER: {
		// Reports precede the query completion event in this same submission. These timestamps
		// measure the CPU replay timeline, not GPU time. Never count a skipped draw as a sample.
		if (argument > 1 || !payload[0]) rt_die("ReportCounter: invalid counter %u or destination", argument);
		struct timespec now;
		clock_gettime(CLOCK_MONOTONIC, &now);
		uint64_t ns = (uint64_t)now.tv_sec * 1000000000 + now.tv_nsec;
		uint64_t report[] = {argument ? queue->samples_passed : ns, ns};
		memcpy((void *)(uintptr_t)payload[0], report, sizeof report);
		break;
	}
	default:
		break;
	}
}

static bool is_draw(unsigned op) {
	return op == OP_DRAW_ARRAYS || op == OP_DRAW_ELEMENTS_INSTANCED || op == OP_MULTI_DRAW_ARRAYS_INDIRECT_COUNT ||
		   op == OP_MULTI_DRAW_ELEMENTS_INDIRECT_COUNT;
}

// The renderer's context belongs to the thread that submits first; the game submits from one thread.
static bool renderer(void) {
	static pthread_t owner;
	if (!gpu_active()) {
		if (!rt_config.gpu) return false;
		if (!gpu_start(rt_config.shader_dir)) rt_die("--gpu: the renderer cannot start");
		owner = pthread_self();
	} else if (rt_config.gpu && !pthread_equal(owner, pthread_self()))
		rt_die("graphics commands are submitted from a second thread; the renderer's context belongs to the first");
	return true;
}

// With a frame limit only the first and the last frame are written to the command dump: a long run stays readable.
static bool dumped_frame(const Queue *queue) {
	return dump != NULL && (rt_config.frame_limit == 0 || queue->frames == 0 || queue->frames + 1 == rt_config.frame_limit);
}

// The commands of one handle follow.
static void begin_handle(Queue *queue, bool dumped) {
	queue->copy_row_stride = 0;
	if (dumped) fprintf(dump, "submit %llu frame %llu\n", (unsigned long long)queue->carried_out, (unsigned long long)queue->frames);
}

// Carries out one run of recorded commands, which is command memory alone.
static void carry_out_run(Queue *queue, const uint64_t *at, bool gpu, bool replay, bool dumped) {
	while ((uint16_t)*at != OP_END_OF_RUN) {
		unsigned op = (uint16_t)*at;
		size_t words = (uint16_t)(*at >> 16);
		uint32_t argument = (uint32_t)(*at >> 32);
		if (op >= OP_COUNT || words == 0) rt_die("nvnQueueSubmitCommands: command memory was overwritten after recording");
		if (dumped) dump_command(op, argument, at + 1, words - 1);
		if (gpu) {
			carry_out_gpu(queue, op, argument, at + 1, replay);
			gpu_execute(queue, op, argument, at + 1);
		} else {
			carry_out(queue, op, argument, at + 1, false, replay);
		}
		queue->commands++;
		queue->draws += is_draw(op);
		at += words;
	}
}

static const Node *checked_node(const Node *node, int handle) {
	if (node->magic != NODE_MAGIC) rt_die("nvnQueueSubmitCommands: handle %d is not a recorded command list", handle);
	return node;
}

static void submit(Queue *queue, int count, const uint64_t *handles, bool gpu, bool replay) {
	bool dumped = dumped_frame(queue);
	queue->carried_out = queue->submits;
	for (int i = 0; i < count; i++) {
		begin_handle(queue, dumped);
		for (const Node *node = (const Node *)(uintptr_t)handles[i]; node != NULL; node = node->next)
			if (checked_node(node, i)->run != NULL) carry_out_run(queue, node->run, gpu, replay, dumped);
	}
	if (dump != NULL) fflush(dump);
}

// --- the thread that draws ---
// With --render-thread the renderer has a thread of its own, as the console has a GPU: submitted commands and
// presented frames are carried out there in the order they were given, and the game goes on to record its next
// frame meanwhile. What the game may assume is what the console lets it: a fence is signaled when the commands
// before it are done (nvnQueueFenceSync), nvnQueueFinish waits for all of them, and so does every call that
// gives up something submitted commands may still name (see the callers of nvn_render_wait). Command memory
// is the game's to keep until then, as it is on the console; control memory is not needed once a handle has
// been submitted, so a handle and its command buffer can be given up at once (the game does that every frame,
// right after submitting, and would wait for the whole frame there otherwise).

typedef struct {
	void (*work)(void *);
	void *argument;
} Later;

enum { LATER = 1024, RENDER_STACK = 8 << 20 };
static struct {
	pthread_mutex_t lock;
	pthread_cond_t posted, done;
	Later ring[LATER];
	unsigned first, count;
	uint64_t given, carried_out; // how many jobs there have been
	bool started;
	pthread_t thread;
} later = {.lock = PTHREAD_MUTEX_INITIALIZER, .posted = PTHREAD_COND_INITIALIZER, .done = PTHREAD_COND_INITIALIZER};

static void *render_main(void *unused) {
	(void)unused;
	pthread_mutex_lock(&later.lock);
	for (;;) {
		while (!later.count) pthread_cond_wait(&later.posted, &later.lock);
		Later job = later.ring[later.first];
		later.first = (later.first + 1) % LATER;
		later.count--;
		pthread_mutex_unlock(&later.lock);
		job.work(job.argument);
		pthread_mutex_lock(&later.lock);
		later.carried_out++;
		pthread_cond_broadcast(&later.done);
	}
	return NULL;
}

bool nvn_render_thread(void) {
	return rt_config.gpu && rt_config.render_thread;
}

void nvn_render_post(void (*work)(void *), void *argument) {
	pthread_mutex_lock(&later.lock);
	if (!later.started) {
		pthread_attr_t attributes;
		if (pthread_attr_init(&attributes) || pthread_attr_setstacksize(&attributes, RENDER_STACK) ||
			pthread_create(&later.thread, &attributes, render_main, NULL))
			rt_die("--render-thread: the thread cannot be started");
		pthread_attr_destroy(&attributes);
		pthread_setname_np(later.thread, "render");
		later.started = true;
	}
	while (later.count == LATER) pthread_cond_wait(&later.done, &later.lock);
	later.ring[(later.first + later.count++) % LATER] = (Later){work, argument};
	later.given++;
	pthread_cond_signal(&later.posted);
	pthread_mutex_unlock(&later.lock);
}

void nvn_render_wait(void) {
	if (!later.started || pthread_equal(pthread_self(), later.thread)) return;
	// What was posted before this call is what the caller can mean; the game goes on posting meanwhile.
	pthread_mutex_lock(&later.lock);
	for (uint64_t until = later.given; later.carried_out < until;) pthread_cond_wait(&later.done, &later.lock);
	pthread_mutex_unlock(&later.lock);
}

// What was submitted, as the renderer's thread needs it: the runs of every handle, found while the handles
// were still the game's to give.
typedef struct {
	Queue *queue;
	uint64_t number; // what `submits` was when the game gave it
	size_t count;
	const uint64_t *runs[]; // NULL: the runs of the next handle follow
} Submission;

static void submit_later(void *argument) {
	Submission *s = argument;
	bool gpu = renderer(), dumped = dumped_frame(s->queue);
	s->queue->carried_out = s->number;
	for (size_t i = 0; i < s->count; i++) {
		if (s->runs[i] == NULL) begin_handle(s->queue, dumped);
		else carry_out_run(s->queue, s->runs[i], gpu, false, dumped);
	}
	if (dump != NULL) fflush(dump);
	free(s);
}

void nvn_queue_submit(Queue *queue, int count, const uint64_t *handles) {
	if (rt_config.command_dump != NULL && dump == NULL) {
		dump = fopen(rt_config.command_dump, "we");
		if (dump == NULL) rt_die("cannot write %s", rt_config.command_dump);
	}
	queue->submits++;
	gputrace_submit(queue, count, handles);
	if (!nvn_render_thread()) {
		submit(queue, count, handles, renderer(), false);
		return;
	}
	if (count < 0) rt_die("nvnQueueSubmitCommands: %d handles", count);
	size_t runs = (size_t)count;
	for (int i = 0; i < count; i++)
		for (const Node *node = (const Node *)(uintptr_t)handles[i]; node != NULL; node = node->next) runs += checked_node(node, i)->run != NULL;
	Submission *s = malloc(sizeof *s + runs * sizeof *s->runs);
	if (!s) rt_die("out of memory for a submission of %zu runs", runs);
	s->queue = queue;
	s->number = queue->submits;
	s->count = 0;
	for (int i = 0; i < count; i++) {
		s->runs[s->count++] = NULL;
		for (const Node *node = (const Node *)(uintptr_t)handles[i]; node != NULL; node = node->next)
			if (node->run != NULL) s->runs[s->count++] = node->run;
	}
	nvn_render_post(submit_later, s);
}

void nvn_queue_replay(Queue *queue, uint64_t handle) {
	queue->submits++;
	submit(queue, 1, &handle, gpu_active(), true);
}

// The game is done with a handle: its control memory may be reused.
void nvn_finalize_command_handle(Device *device, uint64_t handle) {
	nvn_checked_device(device, "nvnDeviceFinalizeCommandHandle");
	for (Node *node = (Node *)(uintptr_t)handle; node != NULL && node->magic == NODE_MAGIC;) {
		Node *next = node->next;
		node->magic = 0;
		node = next;
	}
}

#define N(name, function) {name, (void *)(uintptr_t)(function)}
const RtImport nvn_command_functions[] = {
	N("nvnCommandBufferInitialize", command_buffer_initialize),
	N("nvnCommandBufferFinalize", command_buffer_finalize),
	N("nvnCommandBufferSetMemoryCallback", set_memory_callback),
	N("nvnCommandBufferSetMemoryCallbackData", set_memory_callback_data),
	N("nvnCommandBufferAddCommandMemory", add_command_memory),
	N("nvnCommandBufferAddControlMemory", add_control_memory),
	N("nvnCommandBufferBeginRecording", begin_recording),
	N("nvnCommandBufferEndRecording", end_recording),
	N("nvnCommandBufferIsRecording", is_recording),
	N("nvnCommandBufferBindBlendState", bind_blend_state),
	N("nvnCommandBufferBindChannelMaskState", bind_channel_mask_state),
	N("nvnCommandBufferBindColorState", bind_color_state),
	N("nvnCommandBufferBindDepthStencilState", bind_depth_stencil_state),
	N("nvnCommandBufferBindMultisampleState", bind_multisample_state),
	N("nvnCommandBufferBindPolygonState", bind_polygon_state),
	N("nvnCommandBufferBindVertexAttribState", bind_vertex_attrib_state),
	N("nvnCommandBufferBindVertexStreamState", bind_vertex_stream_state),
	N("nvnCommandBufferBindProgram", bind_program),
	N("nvnCommandBufferBindVertexBuffers", bind_vertex_buffers),
	N("nvnCommandBufferBindUniformBuffer", bind_uniform_buffer),
	N("nvnCommandBufferBindUniformBuffers", bind_uniform_buffers),
	N("nvnCommandBufferBindStorageBuffer", bind_storage_buffer),
	N("nvnCommandBufferBindStorageBuffers", bind_storage_buffers),
	N("nvnCommandBufferBindImages", bind_images),
	N("nvnCommandBufferBindSeparateTextures", bind_separate_textures),
	N("nvnCommandBufferBindSeparateSamplers", bind_separate_samplers),
	N("nvnCommandBufferSetRenderTargets", set_render_targets),
	N("nvnCommandBufferSetViewports", set_viewports),
	N("nvnCommandBufferSetScissor", set_scissor),
	N("nvnCommandBufferSetDepthRange", set_depth_range),
	N("nvnCommandBufferSetDepthBounds", set_depth_bounds),
	N("nvnCommandBufferSetBlendColor", set_blend_color),
	N("nvnCommandBufferSetStencilMask", set_stencil_mask),
	N("nvnCommandBufferSetStencilRef", set_stencil_ref),
	N("nvnCommandBufferSetStencilValueMask", set_stencil_value_mask),
	N("nvnCommandBufferSetPatchSize", set_patch_size),
	N("nvnCommandBufferSetPolygonOffsetClamp", set_polygon_offset_clamp),
	N("nvnCommandBufferSetCopyRowStride", set_copy_row_stride),
	N("nvnCommandBufferSetTexturePool", set_texture_pool),
	N("nvnCommandBufferSetSamplerPool", set_sampler_pool),
	N("nvnCommandBufferSetShaderScratchMemory", set_shader_scratch_memory),
	N("nvnCommandBufferClearColor", clear_color),
	N("nvnCommandBufferClearDepthStencil", clear_depth_stencil),
	N("nvnCommandBufferClearTexture", clear_texture),
	N("nvnCommandBufferClearTextureui", clear_texture_ui),
	N("nvnCommandBufferCopyBufferToBuffer", copy_buffer_to_buffer),
	N("nvnCommandBufferCopyBufferToTexture", copy_buffer_to_texture),
	N("nvnCommandBufferCopyTextureToBuffer", copy_texture_to_buffer),
	N("nvnCommandBufferCopyTextureToTexture", copy_texture_to_texture),
	N("nvnCommandBufferDownsampleTextureView", downsample_texture_view),
	N("nvnCommandBufferTiledDownsampleTextureView", tiled_downsample_texture_view),
	N("nvnCommandBufferDispatchCompute", dispatch_compute),
	N("nvnCommandBufferDispatchComputeIndirect", dispatch_compute_indirect),
	N("nvnCommandBufferDrawArrays", draw_arrays),
	N("nvnCommandBufferDrawElementsInstanced", draw_elements_instanced),
	N("nvnCommandBufferMultiDrawArraysIndirectCount", multi_draw_arrays_indirect_count),
	N("nvnCommandBufferMultiDrawElementsIndirectCount", multi_draw_elements_indirect_count),
	N("nvnCommandBufferBarrier", barrier),
	N("nvnCommandBufferReportCounter", report_counter),
	N("nvnCommandBufferResetCounter", reset_counter),
	N("nvnCommandBufferSignalEvent", signal_event),
	N("nvnCommandBufferWaitEvent", wait_event),
	N("nvnCommandBufferWaitSync", wait_sync),
	N("nvnCommandBufferUpdateUniformBuffer", update_uniform_buffer),
	N("nvnCommandBufferInsertDebugMarkerDynamic", insert_debug_marker_dynamic),
	N("nvnCommandBufferPushDebugGroupDynamic", push_debug_group_dynamic),
	N("nvnCommandBufferPopDebugGroup", pop_debug_group),
};
const size_t nvn_command_function_count = sizeof nvn_command_functions / sizeof nvn_command_functions[0];
