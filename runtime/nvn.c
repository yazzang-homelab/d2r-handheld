// The renderer's interface. The game imports one function of the console's graphics API (NVN),
// nvnBootstrapLoader, and gets every other one by name at run time: nvnDeviceGetProcAddress from the
// bootstrap loader, then the remaining functions (524 names in all) through that, once before the device
// exists and once more with it. Whatever those lookups return is what the game's renderer calls, so this
// table is where the renderer is replaced.
//
// A function that is not in the tables (the one here and the command buffer's in nvncmd.c) resolves to an
// address that stops the process with the function's name when it is called. What is here so far is the
// bookkeeping side of the API: every object the game creates keeps what it was created with. The
// optional panel output consumes the current movie surface or the window's linear backing store.
//
// NVN objects live in storage the game provides; the runtime keeps its state for an object inside that
// storage (nvn.h).
#define _GNU_SOURCE
#include "nvn.h"
#include "gpu.h"
#include "gputex.h"
#include "gputrace.h"
#include "display.h"
#include "sync.h"
#include <fcntl.h>
#include <stdio.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <time.h>
#include <unistd.h>

typedef void (*NvnFunction)(void);

typedef struct {
	int flags;
} DeviceBuilder;

typedef struct {
	Device *device;
	void *memory;
	size_t size;
	int flags;
} MemoryPoolBuilder;


// Storage the game gives each object.
_Static_assert(sizeof(DeviceBuilder) <= 0x40 && sizeof(Device) <= 0x3000, "device storage");
_Static_assert(sizeof(MemoryPoolBuilder) <= 0x40 && sizeof(MemoryPool) <= 0x100, "memory pool storage");
_Static_assert(sizeof(DescriptorPool) <= 0x20 && sizeof(Sync) <= 0x40 && sizeof(Program) <= 0xc0, "object storage");
_Static_assert(sizeof(Texture) <= 0xc0 && sizeof(TextureView) <= 0x28 && sizeof(Event) <= 0x40, "object storage");
_Static_assert(sizeof(Window) <= 0x180 && sizeof(Queue) <= 0x2000, "object storage");


// --- device ---

static void device_builder_set_defaults(DeviceBuilder *builder) {
	builder->flags = 0;
}

static void device_builder_set_flags(DeviceBuilder *builder, int flags) {
	builder->flags = flags;
}

static NvnBoolean device_initialize(Device *device, const DeviceBuilder *builder) {
	*device = (Device){.magic = NVN_DEVICE_MAGIC, .flags = builder->flags};
	if (rt_config.trace) rt_trace("nvn DeviceInitialize flags=0x%x", builder->flags);
	return 1;
}

static void device_finalize(Device *device) {
	nvn_checked_device(device, "nvnDeviceFinalize")->magic = 0;
}

enum { DEVICE_INFO_API_MAJOR_VERSION = 0, DEVICE_INFO_API_MINOR_VERSION = 1 };

static void device_get_integer(const Device *device, int name, int *value) {
	nvn_checked_device(device, "nvnDeviceGetInteger");
	switch (name) {
	// The game asks for the API version at start-up and does not use the answer.
	case DEVICE_INFO_API_MAJOR_VERSION: *value = 55; break;
	case DEVICE_INFO_API_MINOR_VERSION: *value = 15; break;
	default: rt_die("nvnDeviceGetInteger: device property %d is not known to the runtime", name);
	}
}

static void device_set_window_origin_mode(Device *device, int mode) {
	nvn_checked_device(device, "nvnDeviceSetWindowOriginMode")->window_origin_mode = mode;
	if (rt_config.trace) rt_trace("nvn window origin mode %d", mode);
}

static void device_set_depth_mode(Device *device, int mode) {
	nvn_checked_device(device, "nvnDeviceSetDepthMode")->depth_mode = mode;
	if (rt_config.trace) rt_trace("nvn depth mode %d", mode);
}

// Handles name descriptors in the texture and sampler pools: a texture ID in the low 20 bits, a sampler ID
// above it. The game only passes them back to this API.
enum { TEXTURE_ID_BITS = 20 };

static uint64_t device_get_texture_handle(const Device *device, int texture_id, int sampler_id) {
	(void)device;
	return (uint64_t)(uint32_t)sampler_id << TEXTURE_ID_BITS | (uint32_t)texture_id;
}

static uint64_t device_get_texture_only_handle(const Device *device, int texture_id) {
	(void)device;
	return (uint32_t)texture_id;
}

static uint64_t device_get_separate_sampler_handle(const Device *device, int sampler_id) {
	(void)device;
	return (uint64_t)(uint32_t)sampler_id << TEXTURE_ID_BITS;
}

// --- memory pool ---
// A pool's "GPU address" is the address of its storage in this process, so every buffer address the game
// derives from it can be read directly.

// SetDefaults leaves a builder's device alone, here and in the other builders: the game sets the device on
// some of them first.
static void memory_pool_builder_set_defaults(MemoryPoolBuilder *builder) {
	*builder = (MemoryPoolBuilder){.device = builder->device};
}

static void memory_pool_builder_set_device(MemoryPoolBuilder *builder, Device *device) {
	builder->device = device;
}

static void memory_pool_builder_set_storage(MemoryPoolBuilder *builder, void *memory, size_t size) {
	builder->memory = memory;
	builder->size = size;
}

static void memory_pool_builder_set_flags(MemoryPoolBuilder *builder, int flags) {
	builder->flags = flags;
}

static int nvn_load_prof_mode = -1;
static _Atomic size_t nvn_pool_gpu_bytes, nvn_pool_cpu_bytes;

static bool nvn_load_prof_enabled(void) {
	if (nvn_load_prof_mode < 0) {
		const char *e = getenv("D2R_LOAD_PROFILE");
		nvn_load_prof_mode = (e && e[0] && atoi(e) != 0) ? 1 : 0;
	}
	return nvn_load_prof_mode != 0;
}

static NvnBoolean memory_pool_initialize(MemoryPool *pool, const MemoryPoolBuilder *builder) {
	nvn_checked_device(builder->device, "nvnMemoryPoolInitialize");
	if (builder->flags & POOL_VIRTUAL) rt_die("nvnMemoryPoolInitialize: virtual memory pools are not implemented");
	if (builder->memory == NULL || builder->size == 0) rt_die("nvnMemoryPoolInitialize: the pool has no storage");
	*pool = (MemoryPool){builder->device, builder->memory, builder->size, builder->flags};
	if (nvn_load_prof_enabled()) {
		size_t g_tot, c_tot;
		if (pool->flags & POOL_CPU_NO_ACCESS) {
			g_tot = atomic_fetch_add_explicit(&nvn_pool_gpu_bytes, pool->size, memory_order_relaxed) + pool->size;
			c_tot = atomic_load_explicit(&nvn_pool_cpu_bytes, memory_order_relaxed);
		} else {
			g_tot = atomic_load_explicit(&nvn_pool_gpu_bytes, memory_order_relaxed);
			c_tot = atomic_fetch_add_explicit(&nvn_pool_cpu_bytes, pool->size, memory_order_relaxed) + pool->size;
		}
		if (pool->size >= (4u << 20)) {
			fprintf(stderr, "LOAD_POOL init size=%zuKB flags=0x%x addr=%p total_gpu_only=%zuMB total_cpu=%zuMB\n",
					pool->size / 1024, pool->flags, (void *)pool->memory, g_tot >> 20, c_tot >> 20);
		}
	}
	if (rt_config.trace) rt_trace("nvn MemoryPoolInitialize size=0x%zx flags=0x%x at=%p", pool->size, pool->flags, (void *)pool->memory);
	return 1;
}

static void memory_pool_finalize(MemoryPool *pool) {
	nvn_render_wait();
	if (nvn_load_prof_enabled() && pool->memory && pool->size) {
		size_t g_tot, c_tot;
		if (pool->flags & POOL_CPU_NO_ACCESS) {
			g_tot = atomic_fetch_sub_explicit(&nvn_pool_gpu_bytes, pool->size, memory_order_relaxed) - pool->size;
			c_tot = atomic_load_explicit(&nvn_pool_cpu_bytes, memory_order_relaxed);
		} else {
			g_tot = atomic_load_explicit(&nvn_pool_gpu_bytes, memory_order_relaxed);
			c_tot = atomic_fetch_sub_explicit(&nvn_pool_cpu_bytes, pool->size, memory_order_relaxed) - pool->size;
		}
		if (pool->size >= (4u << 20)) {
			fprintf(stderr, "LOAD_POOL fini size=%zuKB flags=0x%x total_gpu_only=%zuMB total_cpu=%zuMB\n",
					pool->size / 1024, pool->flags, g_tot >> 20, c_tot >> 20);
		}
	}
	pool->memory = NULL;
}

static void *memory_pool_map(const MemoryPool *pool) {
	return pool->memory;
}

static uint64_t memory_pool_get_buffer_address(const MemoryPool *pool) {
	return (uint64_t)(uintptr_t)pool->memory;
}

// The pool's storage is what gets read, so there is no second copy to bring up to date.
static void memory_pool_flush_mapped_range(const MemoryPool *pool, ptrdiff_t offset, size_t size) {
	if (offset < 0 || (size_t)offset > pool->size || size > pool->size - (size_t)offset)
		rt_die("nvnMemoryPoolFlushMappedRange: range 0x%tx+0x%zx is outside the pool", offset, size);
	gpu_memory_changed(pool, (size_t)offset, size);
	gputrace_memory_changed(pool, (size_t)offset, size);
}

// --- textures ---

typedef struct {
	Device *device;
	const MemoryPool *pool;
	ptrdiff_t offset;
	TextureShape shape;
} TextureBuilder;

static void texture_builder_set_defaults(TextureBuilder *builder) {
	*builder = (TextureBuilder){.device = builder->device,
								.shape = {.target = TARGET_2D, .width = 1, .height = 1, .depth = 1, .levels = 1}};
}

static void texture_builder_set_device(TextureBuilder *builder, Device *device) {
	builder->device = device;
}

#define TEXTURE_BUILDER_INT(function, field)                   \
	static void function(TextureBuilder *builder, int value) { \
		builder->shape.field = value;                          \
	}
TEXTURE_BUILDER_INT(texture_builder_set_flags, flags)
TEXTURE_BUILDER_INT(texture_builder_set_format, format)
TEXTURE_BUILDER_INT(texture_builder_set_target, target)
TEXTURE_BUILDER_INT(texture_builder_set_width, width)
TEXTURE_BUILDER_INT(texture_builder_set_height, height)
TEXTURE_BUILDER_INT(texture_builder_set_depth, depth)
TEXTURE_BUILDER_INT(texture_builder_set_levels, levels)
TEXTURE_BUILDER_INT(texture_builder_set_samples, samples)

static void texture_builder_set_size_1d(TextureBuilder *builder, int width) {
	builder->shape.width = width;
	builder->shape.height = builder->shape.depth = 1;
}

static void texture_builder_set_stride(TextureBuilder *builder, ptrdiff_t stride) {
	builder->shape.stride = stride;
}

static void texture_builder_set_storage(TextureBuilder *builder, const MemoryPool *pool, ptrdiff_t offset) {
	builder->pool = pool;
	builder->offset = offset;
}

// The layout is eight bytes out of the game's texture files, describing how the texels that come with it
// are arranged. Kept as given.
static void texture_builder_set_packaged_texture_layout(TextureBuilder *builder, const uint64_t *layout) {
	memcpy(&builder->shape.packaged_layout, layout, sizeof builder->shape.packaged_layout);
}

static int texture_builder_get_flags(const TextureBuilder *builder) {
	return builder->shape.flags;
}

// Storage is laid out the plain way: layer after layer (a 3D texture is one layer), in each the levels one
// after another, each level as rows of blocks. The game works out where a level of a layer is from
// nvnTextureGetViewOffset, so it follows whatever layout is here. The console arranges the texels inside a
// level differently; nothing reads texture storage in the console's arrangement yet.
static void check_shape(const TextureShape *s) {
	if (s->format <= 0 || s->format >= nvn_format_count || nvn_formats[s->format].bytes == 0)
		rt_die("texture format %d is not known to the runtime", s->format);
	if (s->target < 0 || s->target >= TARGET_COUNT) rt_die("texture target %d", s->target);
	// A buffer texture is a flat run of elements, not a 2D image. The module uses 65536-element
	// views. With one row and <=16 bytes/element even INT_MAX elements fit a 64-bit size.
	if (s->target == TARGET_BUFFER && s->width > 0 && s->height == 1 && s->depth == 1 &&
		s->levels == 1 && (s->samples == 0 || s->samples == 1) && !s->stride) return;
	if (s->width < 1 || s->height < 1 || s->depth < 1 || s->levels < 1 || s->levels > 15 || s->samples < 0 || s->stride < 0 ||
		s->width > TEXTURE_EXTENT_MAX || s->height > TEXTURE_EXTENT_MAX || s->depth > TEXTURE_EXTENT_MAX || s->samples > 16 ||
		s->stride > TEXTURE_STRIDE_MAX)
		rt_die("texture of %dx%dx%d with %d levels and %d samples", s->width, s->height, s->depth, s->levels, s->samples);
}

// A buffer texture is a row of texels in memory the game also uses as a buffer, so it takes exactly the
// room of its texels.
static size_t shape_storage_size(const TextureShape *s) {
	check_shape(s);
	if (s->target == TARGET_BUFFER) return nvn_level_bytes(s, 0);
	// A texture in the layout of the game's files: the game reads the file's levels straight into the storage.
	if (s->packaged_layout && s->target != TARGET_3D) {
		size_t bytes = nvn_packaged_layer_bytes(s) * (size_t)nvn_layer_count(s);
		if (bytes) return (bytes + STORAGE_ALIGNMENT - 1) & ~(size_t)(STORAGE_ALIGNMENT - 1);
	}
	return (nvn_level_offset(s, nvn_layer_count(s), 0) + STORAGE_ALIGNMENT - 1) & ~(size_t)(STORAGE_ALIGNMENT - 1);
}

static size_t texture_builder_get_storage_size(const TextureBuilder *builder) {
	return shape_storage_size(&builder->shape);
}

static size_t texture_builder_get_storage_alignment(const TextureBuilder *builder) {
	(void)builder;
	return STORAGE_ALIGNMENT;
}

static NvnBoolean texture_initialize(Texture *texture, const TextureBuilder *b) {
	nvn_checked_device(b->device, "nvnTextureInitialize");
	size_t size = shape_storage_size(&b->shape);
	if (b->pool == NULL || b->offset < 0 || (size_t)b->offset > b->pool->size || size > b->pool->size - (size_t)b->offset)
		rt_die("nvnTextureInitialize: 0x%zx bytes of storage at 0x%tx are not inside a memory pool", size, b->offset);
	nvn_render_wait();		   // commands not carried out yet may name the texture that was here
	gpu_texture_gone(texture); // whatever was known about a texture at this address is over
	*texture = (Texture){b->device, b->pool, b->offset, size, b->shape};
	return 1;
}

static void texture_finalize(Texture *texture) {
	nvn_render_wait();
	gpu_texture_gone(texture);
	texture->device = NULL;
}

static int texture_get_width(const Texture *texture) {
	return texture->shape.width;
}

static int texture_get_height(const Texture *texture) {
	return texture->shape.height;
}

static int texture_get_depth(const Texture *texture) {
	return texture->shape.depth;
}

static int texture_get_flags(const Texture *texture) {
	return texture->shape.flags;
}

static size_t texture_get_storage_size(const Texture *texture) {
	return texture->storage_size;
}

// Where in the texture's storage the first level and layer of a view start.
static size_t texture_get_view_offset(const Texture *texture, const TextureView *view) {
	int level = view->set & VIEW_LEVELS ? view->base_level : 0, layer = view->set & VIEW_LAYERS ? view->base_layer : 0;
	if (level < 0 || level >= texture->shape.levels || layer < 0 || layer >= nvn_layer_count(&texture->shape))
		rt_die("nvnTextureGetViewOffset: level %d of layer %d is not in the texture", level, layer);
	return nvn_level_offset(&texture->shape, layer, level);
}

static void texture_view_set_defaults(TextureView *view) {
	*view = (TextureView){0};
}

static void texture_view_set_levels(TextureView *view, int base_level, int levels) {
	view->set |= VIEW_LEVELS;
	view->base_level = base_level;
	view->levels = levels;
}

static void texture_view_set_layers(TextureView *view, int base_layer, int layers) {
	view->set |= VIEW_LAYERS;
	view->base_layer = base_layer;
	view->layers = layers;
}

static void texture_view_set_format(TextureView *view, int format) {
	if (format <= 0 || format >= nvn_format_count) rt_die("nvnTextureViewSetFormat: format %d", format);
	view->set |= VIEW_FORMAT;
	view->format = (uint16_t)format;
}

static void texture_view_set_target(TextureView *view, int target) {
	if (target < 0 || target >= TARGET_COUNT) rt_die("nvnTextureViewSetTarget: target %d", target);
	view->set |= VIEW_TARGET;
	view->target = (uint8_t)target;
}

static NvnBoolean texture_view_get_layers(const TextureView *view, int *base_layer, int *layers) {
	if (!(view->set & VIEW_LAYERS)) return 0;
	*base_layer = view->base_layer;
	*layers = view->layers;
	return 1;
}

// --- texture and sampler pools ---
// A descriptor is 32 bytes of the pool's memory. A texture's holds the texture and the view it was
// registered with; a sampler's points at a copy of the sampler's settings that the runtime keeps, so the
// game may finalize the sampler afterwards.


static NvnBoolean descriptor_pool_initialize(DescriptorPool *descriptors, const MemoryPool *pool, ptrdiff_t offset,
											 int count) {
	if (offset < 0 || count < 0 || (size_t)offset > pool->size ||
		(size_t)count * DESCRIPTOR_SIZE > pool->size - (size_t)offset)
		rt_die("descriptor pool of %d entries at 0x%tx does not fit its memory pool", count, offset);
	*descriptors = (DescriptorPool){pool, offset, count};
	return 1;
}

static void descriptor_pool_finalize(DescriptorPool *descriptors) {
	nvn_render_wait();
	descriptors->pool = NULL;
}

static void *descriptor(const DescriptorPool *descriptors, int id, const char *function) {
	if (descriptors->pool == NULL || id < 0 || id >= descriptors->count)
		rt_die("%s: ID %d is outside a pool of %d", function, id, descriptors->count);
	return descriptors->pool->memory + descriptors->offset + (size_t)id * DESCRIPTOR_SIZE;
}

static void texture_pool_register_texture(const DescriptorPool *descriptors, int id, const Texture *texture,
										  const TextureView *view) {
	TextureDescriptor entry = {texture, view != NULL ? *view : (TextureView){0}};
	memcpy(descriptor(descriptors, id, "nvnTexturePoolRegisterTexture"), &entry, sizeof entry);
}


// --- samplers ---


typedef struct {
	Device *device;
	SamplerState state;
} SamplerBuilder, Sampler;

enum { MIN_NEAREST_MIPMAP_LINEAR = 4, MAG_LINEAR = 1, WRAP_REPEAT = 1, COMPARE_FUNC_LESS = 2 };

static uint8_t small(int value, const char *what) {
	if (value < 0 || value > 255) rt_die("%s %d", what, value);
	return (uint8_t)value;
}

static void sampler_builder_set_defaults(SamplerBuilder *builder) {
	*builder = (SamplerBuilder){.device = builder->device,
								.state = {.min_filter = MIN_NEAREST_MIPMAP_LINEAR, .mag_filter = MAG_LINEAR,
										  .wrap = {WRAP_REPEAT, WRAP_REPEAT, WRAP_REPEAT}, .compare_func = COMPARE_FUNC_LESS,
										  .max_anisotropy = 1, .lod_max = 1000}};
}

static void sampler_builder_set_device(SamplerBuilder *builder, Device *device) {
	builder->device = device;
}

static void sampler_builder_set_min_mag_filter(SamplerBuilder *builder, int min, int mag) {
	builder->state.min_filter = small(min, "sampler min filter");
	builder->state.mag_filter = small(mag, "sampler mag filter");
}

static void sampler_builder_set_wrap_mode(SamplerBuilder *builder, int s, int t, int r) {
	builder->state.wrap[0] = small(s, "sampler wrap mode");
	builder->state.wrap[1] = small(t, "sampler wrap mode");
	builder->state.wrap[2] = small(r, "sampler wrap mode");
}

static void sampler_builder_set_lod_clamp(SamplerBuilder *builder, float min, float max) {
	builder->state.lod_min = min;
	builder->state.lod_max = max;
}

static void sampler_builder_set_lod_snap(SamplerBuilder *builder, float snap) {
	builder->state.lod_snap = snap;
}

static void sampler_builder_set_compare(SamplerBuilder *builder, int mode, int func) {
	builder->state.compare_mode = small(mode, "sampler compare mode");
	builder->state.compare_func = small(func, "sampler compare function");
}

static void sampler_builder_set_border_color(SamplerBuilder *builder, const float *color) {
	builder->state.border_kind = BORDER_FLOAT;
	memcpy(builder->state.border.f, color, sizeof builder->state.border.f);
}

static void sampler_builder_set_border_color_i(SamplerBuilder *builder, const int32_t *color) {
	builder->state.border_kind = BORDER_INT;
	memcpy(builder->state.border.i, color, sizeof builder->state.border.i);
}

static void sampler_builder_set_border_color_ui(SamplerBuilder *builder, const uint32_t *color) {
	builder->state.border_kind = BORDER_UINT;
	memcpy(builder->state.border.i, color, sizeof builder->state.border.i);
}

static void sampler_builder_set_max_anisotropy(SamplerBuilder *builder, float max_anisotropy) {
	builder->state.max_anisotropy = max_anisotropy;
}

static void sampler_builder_set_reduction_filter(SamplerBuilder *builder, int filter) {
	builder->state.reduction_filter = small(filter, "sampler reduction filter");
}

static NvnBoolean sampler_initialize(Sampler *sampler, const SamplerBuilder *builder) {
	nvn_checked_device(builder->device, "nvnSamplerInitialize");
	*sampler = *builder;
	return 1;
}

static void sampler_finalize(Sampler *sampler) {
	nvn_render_wait();
	sampler->device = NULL;
}

// The settings registered samplers have had, each kept once. Games use a handful of distinct ones.
enum { SAMPLER_STATES_MAX = 256 };
static SamplerState *sampler_states[SAMPLER_STATES_MAX];
static int sampler_state_count;
static _Atomic uint32_t sampler_states_lock;

static void sampler_pool_register_sampler(const DescriptorPool *descriptors, int id, const Sampler *sampler) {
	void *entry = descriptor(descriptors, id, "nvnSamplerPoolRegisterSampler");
	cs_enter(&sampler_states_lock);
	int at = 0;
	while (at < sampler_state_count && memcmp(sampler_states[at], &sampler->state, sizeof sampler->state) != 0) at++;
	if (at == sampler_state_count) {
		if (at == SAMPLER_STATES_MAX) rt_die("more than %d distinct samplers", SAMPLER_STATES_MAX);
		// Compared with memcmp, so the copy starts out all zero, padding included, like the builder's.
		sampler_states[at] = calloc(1, sizeof sampler->state);
		if (sampler_states[at] == NULL) rt_die("out of memory for a sampler");
		memcpy(sampler_states[at], &sampler->state, sizeof sampler->state);
		sampler_state_count++;
	}
	const SamplerState *state = sampler_states[at];
	cs_leave(&sampler_states_lock);
	memcpy(entry, &state, sizeof state);
}

// --- sync and events ---
// Commands are carried out while the queue function that submits them runs (nvncmd.c), so a sync is
// signaled as soon as it is put in the queue. With the renderer on a thread of its own (--render-thread) it
// is signaled there, once the commands submitted before it have been carried out, and a wait is one.

enum { SYNC_ALREADY_SIGNALED = 0, SYNC_CONDITION_SATISFIED = 1, SYNC_TIMEOUT_EXPIRED = 2, SYNC_FAILED = 3 };

static NvnBoolean sync_initialize(Sync *sync, Device *device) {
	*sync = (Sync){.device = nvn_checked_device(device, "nvnSyncInitialize")};
	return 1;
}

static void sync_finalize(Sync *sync) {
	nvn_render_wait();
	sync->device = NULL;
}

static int sync_wait(const Sync *sync, uint64_t timeout_ns) {
	if (atomic_load(&sync->signaled)) return SYNC_ALREADY_SIGNALED;
	if (!nvn_render_thread()) return SYNC_FAILED;
	if (!timeout_ns) return SYNC_TIMEOUT_EXPIRED;
	// However long the game is ready to wait, the renderer gets there: a fence it was given is behind
	// commands that are being carried out, and one it was never given stays unsignaled as on the console.
	nvn_render_wait();
	return atomic_load(&sync->signaled) ? SYNC_CONDITION_SATISFIED : SYNC_TIMEOUT_EXPIRED;
}

typedef struct {
	const MemoryPool *pool;
	ptrdiff_t offset;
} EventBuilder;

static void event_builder_set_defaults(EventBuilder *builder) {
	*builder = (EventBuilder){0};
}

static void event_builder_set_storage(EventBuilder *builder, const MemoryPool *pool, ptrdiff_t offset) {
	builder->pool = pool;
	builder->offset = offset;
}

static NvnBoolean event_initialize(Event *event, const EventBuilder *builder) {
	if (builder->pool != NULL &&
		(builder->offset < 0 || builder->offset % 4 != 0 || (size_t)builder->offset + 4 > builder->pool->size))
		rt_die("nvnEventInitialize: storage at 0x%tx is not inside its memory pool", builder->offset);
	*event = (Event){.pool = builder->pool, .offset = builder->offset};
	return 1;
}

static void event_finalize(Event *event) {
	event->pool = NULL;
}


static uint32_t event_get_value(const Event *event) {
	return atomic_load(nvn_event_value(event));
}

static void event_signal(Event *event, int mode, uint32_t value) {
	if (mode == EVENT_SIGNAL_WRITE) atomic_store(nvn_event_value(event), value);
	else if (mode == EVENT_SIGNAL_ADD) atomic_fetch_add(nvn_event_value(event), value);
	else rt_die("nvnEventSignal: mode %d", mode);
}

// --- window ---
// The textures the game presents. There is no display behind it yet: acquiring hands the textures out in
// turn, and presenting (nvncmd.c) only keeps time.

typedef struct {
	Device *device;
	void *native_window;
	const Texture *const *textures;
	int texture_count, present_interval;
} WindowBuilder;

static void window_builder_set_defaults(WindowBuilder *builder) {
	*builder = (WindowBuilder){.device = builder->device, .present_interval = 1};
}

static void window_builder_set_device(WindowBuilder *builder, Device *device) {
	builder->device = device;
}

static void window_builder_set_native_window(WindowBuilder *builder, void *native_window) {
	builder->native_window = native_window;
}

static void window_builder_set_present_interval(WindowBuilder *builder, int interval) {
	builder->present_interval = interval;
}

static void window_builder_set_textures(WindowBuilder *builder, int count, const Texture *const *textures) {
	builder->texture_count = count;
	builder->textures = textures;
}

static void window_set_present_interval(Window *window, int interval) {
	if (interval < 0 || interval > 5) rt_die("window present interval %d", interval);
	window->present_interval = rt_config.present_interval ? rt_config.present_interval : interval;
}

static NvnBoolean window_initialize(Window *window, const WindowBuilder *builder) {
	if (builder->texture_count < 2 || builder->texture_count > WINDOW_TEXTURES_MAX)
		rt_die("nvnWindowInitialize: %d textures", builder->texture_count);
	*window = (Window){.device = nvn_checked_device(builder->device, "nvnWindowInitialize"),
					   .native_window = builder->native_window, .texture_count = builder->texture_count};
	for (int i = 0; i < builder->texture_count; i++) window->textures[i] = builder->textures[i];
	window->crop[2] = window->textures[0]->shape.width;
	window->crop[3] = window->textures[0]->shape.height;
	window_set_present_interval(window, builder->present_interval);
	if (rt_config.trace)
		rt_trace("nvn WindowInitialize %dx%d textures=%d interval=%d", window->crop[2], window->crop[3], window->texture_count,
				 window->present_interval);
	return 1;
}

static void window_finalize(Window *window) {
	nvn_render_wait();
	window->device = NULL;
}

static void window_set_crop(Window *window, int x, int y, int width, int height) {
	memcpy(window->crop, (int[]){x, y, width, height}, sizeof window->crop);
}

enum { WINDOW_ACQUIRE_SUCCESS = 0 };

static int window_acquire_texture(Window *window, Sync *available, int *index) {
	*index = window->next_texture;
	window->next_texture = (window->next_texture + 1) % window->texture_count;
	atomic_store(&available->signaled, 1);
	return WINDOW_ACQUIRE_SUCCESS;
}

// --- state objects ---
// Small values the game fills in and binds; binding copies them into the command buffer. Their sizes are the
// API's (4 to 24 bytes), which the game's own structures are built around.


_Static_assert(sizeof(BlendState) <= 8 && sizeof(ChannelMaskState) == 4 && sizeof(ColorState) <= 4, "state sizes");
_Static_assert(sizeof(DepthStencilState) <= 8 && sizeof(MultisampleState) <= 24 && sizeof(PolygonState) == 4, "state sizes");
_Static_assert(sizeof(VertexAttribState) == 4 && sizeof(VertexStreamState) == 8, "state sizes");

enum { BLEND_ZERO = 1, BLEND_ONE = 2, BLEND_EQUATION_ADD = 1, LOGIC_OP_COPY = 3, FUNC_LESS = 2, FUNC_ALWAYS = 8, STENCIL_KEEP = 1 };
enum { FACE_FRONT = 1, FACE_BACK = 2, FRONT_FACE_CCW = 1, POLYGON_FILL = 2 };

static void blend_state_set_defaults(BlendState *state) {
	*state = (BlendState){0, BLEND_ONE, BLEND_ZERO, BLEND_ONE, BLEND_ZERO, BLEND_EQUATION_ADD, BLEND_EQUATION_ADD};
}

static void blend_state_set_blend_target(BlendState *state, int target) {
	if (target < 0 || target > 7) rt_die("blend target %d", target);
	state->target = (uint8_t)target;
}

static void blend_state_set_blend_func(BlendState *state, int src_color, int dst_color, int src_alpha, int dst_alpha) {
	state->src_color = small(src_color, "blend function");
	state->dst_color = small(dst_color, "blend function");
	state->src_alpha = small(src_alpha, "blend function");
	state->dst_alpha = small(dst_alpha, "blend function");
}

static void blend_state_set_blend_equation(BlendState *state, int color, int alpha) {
	state->equation_color = small(color, "blend equation");
	state->equation_alpha = small(alpha, "blend equation");
}

static void channel_mask_state_set_defaults(ChannelMaskState *state) {
	state->masks = 0xffffffff;
}

static void channel_mask_state_set_channel_mask(ChannelMaskState *state, int target, NvnBoolean r, NvnBoolean g, NvnBoolean b,
												NvnBoolean a) {
	if (target < 0 || target > 7) rt_die("channel mask of target %d", target);
	uint32_t mask = (r != 0) | (g != 0) << 1 | (b != 0) << 2 | (uint32_t)(a != 0) << 3;
	state->masks = (state->masks & ~(15u << 4 * target)) | mask << 4 * target;
}

static void color_state_set_defaults(ColorState *state) {
	*state = (ColorState){0, LOGIC_OP_COPY, FUNC_ALWAYS};
}

static void color_state_set_blend_enable(ColorState *state, int target, NvnBoolean enable) {
	if (target < 0 || target > 7) rt_die("blend target %d", target);
	state->blend_enable = (uint8_t)((state->blend_enable & ~(1u << target)) | (enable ? 1u << target : 0));
}

static void depth_stencil_state_set_defaults(DepthStencilState *state) {
	uint16_t keep = STENCIL_KEEP | STENCIL_KEEP << 4 | STENCIL_KEEP << 8;
	*state = (DepthStencilState){DEPTH_WRITE, FUNC_LESS, {FUNC_ALWAYS, FUNC_ALWAYS}, {keep, keep}};
}

static void depth_stencil_state_set_depth_func(DepthStencilState *state, int func) {
	state->depth_func = small(func, "depth function");
}

static void depth_stencil_enable(DepthStencilState *state, uint8_t which, NvnBoolean enable) {
	state->enables = (uint8_t)((state->enables & ~which) | (enable ? which : 0));
}

static void depth_stencil_state_set_depth_test_enable(DepthStencilState *state, NvnBoolean enable) {
	depth_stencil_enable(state, DEPTH_TEST, enable);
}

static void depth_stencil_state_set_depth_write_enable(DepthStencilState *state, NvnBoolean enable) {
	depth_stencil_enable(state, DEPTH_WRITE, enable);
}

static void depth_stencil_state_set_stencil_test_enable(DepthStencilState *state, NvnBoolean enable) {
	depth_stencil_enable(state, STENCIL_TEST, enable);
}

static void depth_stencil_state_set_stencil_func(DepthStencilState *state, int faces, int func) {
	if (faces & FACE_FRONT) state->stencil_func[0] = small(func, "stencil function");
	if (faces & FACE_BACK) state->stencil_func[1] = small(func, "stencil function");
}

static void depth_stencil_state_set_stencil_op(DepthStencilState *state, int faces, int fail, int depth_fail, int depth_pass) {
	if ((fail | depth_fail | depth_pass) & ~15) rt_die("stencil operations %d, %d, %d", fail, depth_fail, depth_pass);
	for (int face = 0; face < 2; face++)
		if (faces & (FACE_FRONT << face)) state->stencil_ops[face] = (uint16_t)(fail | depth_fail << 4 | depth_pass << 8);
}

static void multisample_state_set_defaults(MultisampleState *state) {
	*state = (MultisampleState){.multisample = 1};
}

static void multisample_state_set_multisample_enable(MultisampleState *state, NvnBoolean enable) {
	state->multisample = enable != 0;
}

static void multisample_state_set_alpha_to_coverage_enable(MultisampleState *state, NvnBoolean enable) {
	state->alpha_to_coverage = enable != 0;
}

static void multisample_state_set_samples(MultisampleState *state, int samples) {
	if (samples < 0 || samples > 16) rt_die("%d samples", samples);
	state->samples = (uint8_t)samples;
}

static void multisample_state_set_sample_locations_enable(MultisampleState *state, NvnBoolean enable) {
	state->locations_enable = enable != 0;
}

static void multisample_state_set_sample_locations(MultisampleState *state, int first, int count, const float *xy) {
	if (first < 0 || count < 0 || first + count > 16) rt_die("sample locations %d+%d", first, count);
	for (int i = 0; i < count; i++) {
		float x = xy[2 * i], y = xy[2 * i + 1];
		if (!(x >= 0 && x < 1 && y >= 0 && y < 1)) rt_die("sample location (%f, %f) is outside the pixel", (double)x, (double)y);
		state->locations[first + i] = (uint8_t)((int)(x * 16) | (int)(y * 16) << 4);
	}
}

static void polygon_state_set_defaults(PolygonState *state) {
	*state = (PolygonState){0, FRONT_FACE_CCW, POLYGON_FILL, 0};
}

static void polygon_state_set_cull_face(PolygonState *state, int face) {
	state->cull_face = small(face, "cull face");
}

static void polygon_state_set_front_face(PolygonState *state, int face) {
	state->front_face = small(face, "front face");
}

static void polygon_state_set_polygon_mode(PolygonState *state, int mode) {
	state->polygon_mode = small(mode, "polygon mode");
}

static void polygon_state_set_polygon_offset_enables(PolygonState *state, int enables) {
	state->offset_enables = small(enables, "polygon offset enables");
}

static void vertex_attrib_state_set_defaults(VertexAttribState *state) {
	*state = (VertexAttribState){0};
}

static void vertex_attrib_state_set_format(VertexAttribState *state, int format, ptrdiff_t offset) {
	if (offset < 0 || offset > 0xffff) rt_die("vertex attribute offset %td", offset);
	state->format = small(format, "vertex attribute format");
	state->offset = (uint16_t)offset;
}

static void vertex_attrib_state_set_stream_index(VertexAttribState *state, int stream) {
	state->stream = small(stream, "vertex stream");
}

static void vertex_stream_state_set_defaults(VertexStreamState *state) {
	*state = (VertexStreamState){0};
}

static void vertex_stream_state_set_stride(VertexStreamState *state, ptrdiff_t stride) {
	if (stride < 0 || stride > 0x7fffffff) rt_die("vertex stream stride %td", stride);
	state->stride = (int32_t)stride;
}

static void vertex_stream_state_set_divisor(VertexStreamState *state, int divisor) {
	state->divisor = divisor;
}

// --- queue ---
// The game sizes the queue's working memory from what the builder reports and hands it over; the runtime
// has no use for it.

typedef struct {
	Device *device;
	void *memory;
	size_t memory_size;
	uint32_t command_size, compute_size, control_size, flush_threshold;
	int flags;
} QueueBuilder;

static void queue_builder_set_defaults(QueueBuilder *builder) {
	*builder = (QueueBuilder){.device = builder->device, .command_size = 0x10000, .compute_size = 0x40000,
							  .control_size = 0x4000, .flush_threshold = 0x10000};
}

static void queue_builder_set_device(QueueBuilder *builder, Device *device) {
	builder->device = device;
}

static void queue_builder_set_flags(QueueBuilder *builder, int flags) {
	builder->flags = flags;
}

#define QUEUE_BUILDER_SIZE(function, field)                           \
	static void function(QueueBuilder *builder, size_t size) {        \
		if (size > 0x7fffffff) rt_die("queue memory size 0x%zx", size); \
		builder->field = (uint32_t)size;                              \
	}
QUEUE_BUILDER_SIZE(queue_builder_set_command_memory_size, command_size)
QUEUE_BUILDER_SIZE(queue_builder_set_compute_memory_size, compute_size)
QUEUE_BUILDER_SIZE(queue_builder_set_control_memory_size, control_size)
QUEUE_BUILDER_SIZE(queue_builder_set_command_flush_threshold, flush_threshold)

static size_t queue_builder_get_queue_memory_size(const QueueBuilder *builder) {
	return (size_t)builder->command_size + builder->compute_size + builder->control_size;
}

static void queue_builder_set_queue_memory(QueueBuilder *builder, void *memory, size_t size) {
	builder->memory = memory;
	builder->memory_size = size;
}

static NvnBoolean queue_initialize(Queue *queue, const QueueBuilder *builder) {
	if (builder->memory != NULL && builder->memory_size < queue_builder_get_queue_memory_size(builder))
		rt_die("nvnQueueInitialize: 0x%zx bytes of queue memory is less than the builder asked for", builder->memory_size);
	*queue = (Queue){.device = nvn_checked_device(builder->device, "nvnQueueInitialize"), .flags = builder->flags};
	return 1;
}

static void queue_finalize(Queue *queue) {
	nvn_render_wait();
	queue->device = NULL;
}

// Submitted commands have been carried out by the time nvnQueueSubmitCommands returns, so there is never
// anything left to flush or to wait for; with --render-thread they are on their way, and a finish waits.
static void queue_flush(Queue *queue) {
	(void)queue;
}

static void queue_finish(Queue *queue) {
	(void)queue;
	nvn_render_wait();
}

static void signal_later(void *sync) {
	atomic_store(&((Sync *)sync)->signaled, 1);
}

static void queue_fence_sync(Queue *queue, Sync *sync, int condition, int flags) {
	(void)queue, (void)condition, (void)flags;
	if (nvn_render_thread()) {
		atomic_store(&sync->signaled, 0);
		nvn_render_post(signal_later, sync);
	} else atomic_store(&sync->signaled, 1);
}

enum { QUEUE_ERROR_NONE = 0 };

static int queue_get_error(Queue *queue, void *info) {
	(void)queue, (void)info;
	return QUEUE_ERROR_NONE;
}

// Presenting waits `interval` refreshes of 60 Hz after the previous present.
enum { REFRESH_NS = 1000000000 / 60 };

static void capture_frame(const char *path, const uint8_t *pixels, int w, int h, size_t pitch) {
	FILE *file = fopen(path, "wex");
	if (!file) rt_die("cannot create new capture file %s", path);
	fprintf(file, "P6\n%d %d\n255\n", w, h);
	uint8_t *row = malloc(3u * w);
	if (!row) rt_die("cannot allocate scanout row");
	for (int y = 0; y < h; y++) {
		for (int x = 0; x < w; x++) memcpy(row + x * 3, pixels + y * pitch + x * 4, 3);
		if (fwrite(row, 3, w, file) != (size_t)w) rt_die("cannot write captured frame");
	}
	free(row);
	if (fclose(file)) rt_die("cannot finish captured frame");
}

// A frame's present on the renderer's thread (--render-thread). The game may be one frame ahead of the
// picture and no more: it waits here for the present before the one it is giving.
typedef struct {
	Queue *queue;
	const Texture *texture;
	int crop[4];
	uint64_t frame;
	char *capture, *request; // files to write the picture to and to remove after, or NULL
	bool stop;				 // the last frame of --frames
} Presented;

static pthread_mutex_t present_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t present_done = PTHREAD_COND_INITIALIZER;
static unsigned presents_pending;

static void present_gpu(Queue *queue, const Texture *texture, const int *crop, uint64_t frame, const char *capture) {
	// The game's own commands drew the picture, movies included.
	gpu_present(queue, texture, crop);
	rt_fs_note_frame(frame);
	static long hitch_ms = -1;
	static long prev_majflt, prev_minflt;
	static bool have_ru;
	if (hitch_ms < 0) {
		const char *e = getenv("D2R_HITCH_MS");
		hitch_ms = (e && e[0]) ? strtol(e, NULL, 10) : 0;
	}
	bool lprof = nvn_load_prof_enabled();
	if (rt_config.trace || hitch_ms > 0 || lprof) {
		struct timespec now;
		clock_gettime(CLOCK_MONOTONIC, &now);
		int64_t swap_ns = (int64_t)now.tv_sec * 1000000000 + now.tv_nsec;
		int64_t interval = queue->last_swap_ns ? swap_ns - queue->last_swap_ns : 0;
		queue->last_swap_ns = swap_ns;
		const char *rep = gpu_report();
		if (rt_config.trace)
			rt_trace("nvn gpu %s frame=%llu interval_us=%lld", rep, (unsigned long long)frame, (long long)(interval / 1000));
		long cur_majflt = 0, cur_minflt = 0;
		if (hitch_ms > 0 || lprof) {
			struct rusage ru;
			getrusage(RUSAGE_SELF, &ru);
			cur_majflt = ru.ru_majflt;
			cur_minflt = ru.ru_minflt;
			if (hitch_ms > 0 && have_ru && interval >= (int64_t)hitch_ms * 1000000LL) {
				fprintf(stderr, "HITCH frame=%llu interval_ms=%.1f majflt=%ld minflt=%ld %s\n",
						(unsigned long long)frame, (double)interval / 1e6,
						cur_majflt - prev_majflt, cur_minflt - prev_minflt, rep);
			}
		}
		if (lprof) {
			static int64_t t_start_ns;
			static uint64_t p_op, p_op_us, p_rd, p_rd_b, p_rd_us, p_drd, p_drd_b, p_drd_us;
			static GpuTexProfile p_tp;
			static GpuLoadProfile p_gp;
			static long p_maj;
			if (!t_start_ns) t_start_ns = swap_ns;
			uint64_t op, op_us, rd, rd_b, rd_us, drd, drd_b, drd_us;
			rt_fs_profile_snapshot(&op, &op_us, &rd, &rd_b, &rd_us, &drd, &drd_b, &drd_us);
			GpuTexProfile tp;
			gputex_profile_snapshot(&tp);
			GpuLoadProfile gp;
			gpu_profile_load_snapshot(&gp);
			if (interval >= 500000000LL) {
				fprintf(stderr,
						"LOAD_FREEZE frame=%llu dt=%.1fms majflt=%ld fs_open=%llu/%.1fms fs_read=%llu/%zuKB/%.1fms "
						"data_read=%llu/%zuKB/%.1fms tex_sync=%llu/%.1fms tex_copyin=%llu/%.1fms etc2=%.1fms gl_up=%.1fms "
						"shader=%llu(hit=%llu,miss=%llu)/%.1fms compile=%.1fms link=%.1fms "
						"ring_hit=%llu ring_wait=%llu/%.1fms ring_fin=%llu %s\n",
						(unsigned long long)frame, (double)interval / 1e6, cur_majflt - p_maj,
						(unsigned long long)(op - p_op), (double)(op_us - p_op_us) / 1000.0,
						(unsigned long long)(rd - p_rd), (size_t)((rd_b - p_rd_b) >> 10), (double)(rd_us - p_rd_us) / 1000.0,
						(unsigned long long)(drd - p_drd), (size_t)((drd_b - p_drd_b) >> 10), (double)(drd_us - p_drd_us) / 1000.0,
						(unsigned long long)(tp.sync_cnt - p_tp.sync_cnt), (double)(tp.sync_us - p_tp.sync_us) / 1000.0,
						(unsigned long long)(tp.copy_in_cnt - p_tp.copy_in_cnt), (double)(tp.copy_in_us - p_tp.copy_in_us) / 1000.0,
						(double)(tp.etc2_us - p_tp.etc2_us) / 1000.0, (double)(tp.gl_upload_us - p_tp.gl_upload_us) / 1000.0,
						(unsigned long long)(gp.shader_load_cnt - p_gp.shader_load_cnt),
						(unsigned long long)(gp.scache_hits - p_gp.scache_hits),
						(unsigned long long)(gp.scache_misses - p_gp.scache_misses),
						(double)(gp.shader_load_us - p_gp.shader_load_us) / 1000.0,
						(double)(gp.compile_us - p_gp.compile_us) / 1000.0,
						(double)(gp.link_us - p_gp.link_us) / 1000.0,
						(unsigned long long)(gp.ring_fence_hits - p_gp.ring_fence_hits),
						(unsigned long long)(gp.ring_fence_waits - p_gp.ring_fence_waits),
						(double)(gp.ring_fence_wait_us - p_gp.ring_fence_wait_us) / 1000.0,
						(unsigned long long)(gp.ring_finish_fallbacks - p_gp.ring_finish_fallbacks), rep);
			}
			if (frame == 1 || frame == 150 || (frame > 0 && frame % 500 == 0)) {
				size_t g_mb = atomic_load_explicit(&nvn_pool_gpu_bytes, memory_order_relaxed) >> 20;
				size_t c_mb = atomic_load_explicit(&nvn_pool_cpu_bytes, memory_order_relaxed) >> 20;
				fprintf(stderr,
						"LOAD_TOTAL frame=%llu elapsed=%.1fs fs_open=%llu/%.1fms fs_read=%llu/%zuMB/%.1fms "
						"data=%llu/%zuMB/%.1fms tex_sync=%llu/%.1fms tex_copyin=%llu/%.1fms etc2=%.1fms gl_up=%.1fms "
						"reclaim=%llu/%zuMB shader=%llu(hit=%llu,miss=%llu)/%.1fms compile=%.1fms link=%.1fms "
						"ring_hit=%llu ring_wait=%llu/%.1fms ring_fin=%llu pools_gpu=%zuMB pools_cpu=%zuMB\n",
						(unsigned long long)frame, (double)(swap_ns - t_start_ns) / 1e9,
						(unsigned long long)op, (double)op_us / 1000.0,
						(unsigned long long)rd, (size_t)(rd_b >> 20), (double)rd_us / 1000.0,
						(unsigned long long)drd, (size_t)(drd_b >> 20), (double)drd_us / 1000.0,
						(unsigned long long)tp.sync_cnt, (double)tp.sync_us / 1000.0,
						(unsigned long long)tp.copy_in_cnt, (double)tp.copy_in_us / 1000.0,
						(double)tp.etc2_us / 1000.0, (double)tp.gl_upload_us / 1000.0,
						(unsigned long long)tp.reclaim_cnt, (size_t)(tp.reclaim_bytes >> 20),
						(unsigned long long)gp.shader_load_cnt, (unsigned long long)gp.scache_hits,
						(unsigned long long)gp.scache_misses, (double)gp.shader_load_us / 1000.0,
						(double)gp.compile_us / 1000.0, (double)gp.link_us / 1000.0,
						(unsigned long long)gp.ring_fence_hits, (unsigned long long)gp.ring_fence_waits,
						(double)gp.ring_fence_wait_us / 1000.0, (unsigned long long)gp.ring_finish_fallbacks, g_mb, c_mb);
			}
			p_op = op; p_op_us = op_us; p_rd = rd; p_rd_b = rd_b; p_rd_us = rd_us;
			p_drd = drd; p_drd_b = drd_b; p_drd_us = drd_us;
			p_tp = tp; p_gp = gp; p_maj = cur_majflt;
		}
		if (hitch_ms > 0 || lprof) {
			prev_majflt = cur_majflt;
			prev_minflt = cur_minflt;
			have_ru = true;
		}
	}
	if (capture && !gpu_save_ppm(texture, crop, capture)) rt_die("cannot write %s", capture);
}

static void present_later(void *argument) {
	Presented *p = argument;
	if (!gpu_active()) rt_die("--render-thread: a frame was presented before any command was submitted");
	present_gpu(p->queue, p->texture, p->crop, p->frame, p->capture);
	if (p->request) unlink(p->request);
	if (p->stop) gpu_stop();
	free(p->capture);
	free(p->request);
	free(p);
	pthread_mutex_lock(&present_lock);
	presents_pending--;
	pthread_cond_broadcast(&present_done);
	pthread_mutex_unlock(&present_lock);
}

static char *copy_of(const char *text) {
	char *copy = strdup(text);
	if (!copy) rt_die("out of memory for a file name");
	return copy;
}

static void queue_present_texture(Queue *queue, Window *window, int index) {
	if (index < 0 || index >= window->texture_count) rt_die("nvnQueuePresentTexture: texture %d of %d", index, window->texture_count);
	bool async = nvn_render_thread();
	if (!async) {
		struct timespec now;
		clock_gettime(CLOCK_MONOTONIC, &now);
		int64_t now_ns = (int64_t)now.tv_sec * 1000000000 + now.tv_nsec;
		if (queue->next_present_ns > now_ns) {
			struct timespec until = {queue->next_present_ns / 1000000000, queue->next_present_ns % 1000000000};
			while (clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &until, NULL) != 0) {}
			now_ns = queue->next_present_ns;
		}
		queue->next_present_ns = now_ns + (int64_t)window->present_interval * REFRESH_NS;
	}
	gputrace_present(queue, window->textures[index], window->crop);
	char capture_path[4096];
	bool requested = false;
	bool last = queue->frames + 1 == rt_config.frame_limit;
	bool capture = rt_config.frame_dump && (last || (rt_config.frame_dump_every && (queue->frames + 1) % rt_config.frame_dump_every == 0));
	if (capture && last) snprintf(capture_path, sizeof capture_path, "%s", rt_config.frame_dump);
	else if (capture) snprintf(capture_path, sizeof capture_path, "%s.%llu.ppm", rt_config.frame_dump, (unsigned long long)(queue->frames + 1));
	else if (rt_config.frame_dump) {
		// A picture on request: whoever creates <frame_dump>.take gets this frame as <frame_dump>.taken.ppm,
		// and the request file is removed once the picture is whole.
		char request[4096];
		snprintf(request, sizeof request, "%s.take", rt_config.frame_dump);
		if (access(request, F_OK) == 0) {
			snprintf(capture_path, sizeof capture_path, "%s.taken.ppm", rt_config.frame_dump);
			capture = requested = true;
		}
	}
	bool last_frame = rt_config.frame_limit != 0 && queue->frames + 1 >= rt_config.frame_limit;
	if (async) {
		Presented *p = malloc(sizeof *p);
		if (!p) rt_die("out of memory for a present");
		*p = (Presented){.queue = queue, .texture = window->textures[index], .frame = queue->frames, .stop = last_frame};
		memcpy(p->crop, window->crop, sizeof p->crop);
		if (capture) p->capture = copy_of(capture_path);
		if (requested) {
			char request[4096];
			snprintf(request, sizeof request, "%s.take", rt_config.frame_dump);
			p->request = copy_of(request);
			requested = false;
		}
		pthread_mutex_lock(&present_lock);
		while (presents_pending) pthread_cond_wait(&present_done, &present_lock);
		presents_pending++;
		pthread_mutex_unlock(&present_lock);
		nvn_render_post(present_later, p);
		if (last_frame) {
			nvn_render_wait();
		} else {
			struct timespec now;
			clock_gettime(CLOCK_MONOTONIC, &now);
			int64_t now_ns = (int64_t)now.tv_sec * 1000000000 + now.tv_nsec;
			if (queue->next_present_ns > now_ns) {
				struct timespec until = {queue->next_present_ns / 1000000000, queue->next_present_ns % 1000000000};
				while (clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &until, NULL) != 0) {}
				now_ns = queue->next_present_ns;
			}
			queue->next_present_ns = now_ns + (int64_t)window->present_interval * REFRESH_NS;
		}
	} else if (gpu_active()) {
		present_gpu(queue, window->textures[index], window->crop, queue->frames, capture ? capture_path : NULL);
	} else {
		// The software UI path consumes the application's unfiltered layer before the post-processing
		// chain. A frame without UI must not reuse a previous frame's attachment.
		const Texture *t = queue->ui_target ? queue->ui_target : window->textures[index];
		if (!queue->frames && rt_config.trace && t) rt_trace("nvn scanout format=%d", t->shape.format);
		bool video = rt_config.display && rt_movie_present();
		if (capture || (rt_config.display && !video)) {
			if (!t || !t->pool || !t->pool->memory || (t->shape.format != 37 && t->shape.format != 56))
				rt_die("nvnQueuePresentTexture: expected RGBA8 window storage");
			size_t pitch = nvn_shape_is_linear(&t->shape) ? (size_t)t->shape.stride : (size_t)t->shape.width * 4;
			if ((size_t)t->offset > t->pool->size || t->storage_size > t->pool->size - t->offset ||
				pitch * t->shape.height > t->storage_size) rt_die("nvnQueuePresentTexture: invalid scanout size");
			if (capture) capture_frame(capture_path, t->pool->memory + t->offset, t->shape.width, t->shape.height, pitch);
			if (rt_config.display && !video && !display_present_rgba(t->pool->memory + t->offset, t->shape.width, t->shape.height, pitch))
				rt_die("nvnQueuePresentTexture: panel output failed");
		}
	}
	if (rt_config.trace && queue->sprites) rt_trace("nvn UI quads=%u", queue->sprites);
	queue->ui_target = NULL;
	queue->sprites = 0;
	if (requested) {
		char request[4096];
		snprintf(request, sizeof request, "%s.take", rt_config.frame_dump);
		unlink(request);
	}
	queue->frames++;
	rt_pad_present(queue->frames);
	{
		// D2R_MEMREPORT=<n>: where memory is, every n pictures (a debugging aid).
		static long every = -1;
		if (every < 0) every = getenv("D2R_MEMREPORT") ? atol(getenv("D2R_MEMREPORT")) : 0;
		if (every > 0 && queue->frames % (uint64_t)every == 0) rt_memory_report("frame", 4096);
	}
	if (rt_config.trace)
		rt_trace("nvn Present frame=%llu texture=%d submits=%llu commands=%llu draws=%llu", (unsigned long long)queue->frames,
				 index, (unsigned long long)queue->submits, (unsigned long long)queue->commands, (unsigned long long)queue->draws);
	if (rt_config.frame_limit != 0 && queue->frames >= rt_config.frame_limit) {
		if (nvn_render_thread()) nvn_render_wait(); // the renderer was stopped on its thread, after the last picture
		else if (gpu_active()) gpu_stop();
		else if (rt_config.display) display_close();
		printf("FRAME_LIMIT frames=%llu\n", (unsigned long long)queue->frames);
		fflush(NULL);
		_exit(0);
	}
}

// --- debugging ---
// The callback is for messages from the API's debug layer. The runtime reports misuse itself, through
// rt_die, and never calls it.
static void device_install_debug_callback(Device *device, void *callback, void *data, NvnBoolean enable) {
	(void)callback, (void)data, (void)enable;
	nvn_checked_device(device, "nvnDeviceInstallDebugCallback");
}

// --- program ---
// Shaders arrive compiled for the console's GPU: machine code plus a control section written by the
// console's shader compiler (magic 0x98761234). There is no source. With --dump-shaders every stage is saved
// under a name derived from its contents, for translating off-line.





static void write_file(const char *path, const uint8_t *bytes, size_t size) {
	int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0666);
	if (fd < 0 || write(fd, bytes, size) != (ssize_t)size || close(fd) != 0) rt_die("cannot write %s", path);
}

static void dump_shader(const ShaderData *stage) {
	ShaderExtent extent;
	if (!nvn_shader_extent(stage, &extent)) rt_die("shader control section has no compiler magic or sizes that do not look right");
	uint64_t id = nvn_shader_id(stage);
	char path[4096];
	snprintf(path, sizeof path, "%s/%016llx.code", rt_config.shader_dump_dir, (unsigned long long)id);
	write_file(path, (const uint8_t *)(uintptr_t)stage->code, extent.whole_size);
	snprintf(path, sizeof path, "%s/%016llx.control", rt_config.shader_dump_dir, (unsigned long long)id);
	write_file(path, stage->control, extent.control_size);
	if (rt_config.trace) rt_trace("nvn shader %016llx code=0x%zx control=0x%zx", (unsigned long long)id, extent.whole_size, extent.control_size);
}

static NvnBoolean program_initialize(Program *program, Device *device) {
	*program = (Program){.device = nvn_checked_device(device, "nvnProgramInitialize")};
	return 1;
}

static void program_finalize(Program *program) {
	nvn_render_wait();
	program->device = NULL;
}

static NvnBoolean program_set_shaders(Program *program, int count, const ShaderData *stages) {
	if (count < 1 || count > SHADER_STAGES) rt_die("nvnProgramSetShaders: %d stages", count);
	program->stage_count = count;
	program->hash = NVN_FNV_SEED;
	for (int i = 0; i < count; i++) {
		if (stages[i].code == 0 || stages[i].control == NULL) rt_die("nvnProgramSetShaders: stage %d has no data", i);
		program->stages[i] = stages[i];
		program->ids[i] = nvn_shader_id(&stages[i]);
		ShaderExtent extent;
		if (nvn_shader_extent(&stages[i], &extent))
			program->hash = nvn_fnv1a(program->hash, (const uint8_t *)(uintptr_t)stages[i].code, extent.code_size);
		if (rt_config.shader_dump_dir != NULL) dump_shader(&stages[i]);
	}
	return 1;
}

// --- lookup ---

#define N(name, function) {name, (void *)(uintptr_t)(function)}
static const RtImport nvn_functions[] = {
	N("nvnDeviceBuilderSetDefaults", device_builder_set_defaults),
	N("nvnDeviceBuilderSetFlags", device_builder_set_flags),
	N("nvnDeviceInitialize", device_initialize),
	N("nvnDeviceFinalize", device_finalize),
	N("nvnDeviceGetInteger", device_get_integer),
	N("nvnDeviceSetWindowOriginMode", device_set_window_origin_mode),
	N("nvnDeviceSetDepthMode", device_set_depth_mode),
	N("nvnDeviceGetTextureHandle", device_get_texture_handle),
	N("nvnDeviceGetImageHandle", device_get_texture_only_handle),
	N("nvnDeviceGetSeparateTextureHandle", device_get_texture_only_handle),
	N("nvnDeviceGetSeparateSamplerHandle", device_get_separate_sampler_handle),
	N("nvnMemoryPoolBuilderSetDefaults", memory_pool_builder_set_defaults),
	N("nvnMemoryPoolBuilderSetDevice", memory_pool_builder_set_device),
	N("nvnMemoryPoolBuilderSetStorage", memory_pool_builder_set_storage),
	N("nvnMemoryPoolBuilderSetFlags", memory_pool_builder_set_flags),
	N("nvnMemoryPoolInitialize", memory_pool_initialize),
	N("nvnMemoryPoolFinalize", memory_pool_finalize),
	N("nvnMemoryPoolMap", memory_pool_map),
	N("nvnMemoryPoolGetBufferAddress", memory_pool_get_buffer_address),
	N("nvnMemoryPoolFlushMappedRange", memory_pool_flush_mapped_range),
	N("nvnTexturePoolInitialize", descriptor_pool_initialize),
	N("nvnTexturePoolFinalize", descriptor_pool_finalize),
	N("nvnTexturePoolRegisterTexture", texture_pool_register_texture),
	N("nvnSamplerPoolInitialize", descriptor_pool_initialize),
	N("nvnSamplerPoolFinalize", descriptor_pool_finalize),
	N("nvnSamplerPoolRegisterSampler", sampler_pool_register_sampler),
	N("nvnTextureBuilderSetDefaults", texture_builder_set_defaults),
	N("nvnTextureBuilderSetDevice", texture_builder_set_device),
	N("nvnTextureBuilderSetFlags", texture_builder_set_flags),
	N("nvnTextureBuilderSetFormat", texture_builder_set_format),
	N("nvnTextureBuilderSetTarget", texture_builder_set_target),
	N("nvnTextureBuilderSetWidth", texture_builder_set_width),
	N("nvnTextureBuilderSetHeight", texture_builder_set_height),
	N("nvnTextureBuilderSetDepth", texture_builder_set_depth),
	N("nvnTextureBuilderSetLevels", texture_builder_set_levels),
	N("nvnTextureBuilderSetSamples", texture_builder_set_samples),
	N("nvnTextureBuilderSetSize1D", texture_builder_set_size_1d),
	N("nvnTextureBuilderSetStride", texture_builder_set_stride),
	N("nvnTextureBuilderSetStorage", texture_builder_set_storage),
	N("nvnTextureBuilderSetPackagedTextureLayout", texture_builder_set_packaged_texture_layout),
	N("nvnTextureBuilderGetFlags", texture_builder_get_flags),
	N("nvnTextureBuilderGetStorageSize", texture_builder_get_storage_size),
	N("nvnTextureBuilderGetStorageAlignment", texture_builder_get_storage_alignment),
	N("nvnTextureInitialize", texture_initialize),
	N("nvnTextureFinalize", texture_finalize),
	N("nvnTextureGetWidth", texture_get_width),
	N("nvnTextureGetHeight", texture_get_height),
	N("nvnTextureGetDepth", texture_get_depth),
	N("nvnTextureGetFlags", texture_get_flags),
	N("nvnTextureGetStorageSize", texture_get_storage_size),
	N("nvnTextureGetViewOffset", texture_get_view_offset),
	N("nvnTextureViewSetDefaults", texture_view_set_defaults),
	N("nvnTextureViewSetLevels", texture_view_set_levels),
	N("nvnTextureViewSetLayers", texture_view_set_layers),
	N("nvnTextureViewSetFormat", texture_view_set_format),
	N("nvnTextureViewSetTarget", texture_view_set_target),
	N("nvnTextureViewGetLayers", texture_view_get_layers),
	N("nvnSamplerBuilderSetDefaults", sampler_builder_set_defaults),
	N("nvnSamplerBuilderSetDevice", sampler_builder_set_device),
	N("nvnSamplerBuilderSetMinMagFilter", sampler_builder_set_min_mag_filter),
	N("nvnSamplerBuilderSetWrapMode", sampler_builder_set_wrap_mode),
	N("nvnSamplerBuilderSetLodClamp", sampler_builder_set_lod_clamp),
	N("nvnSamplerBuilderSetLodSnap", sampler_builder_set_lod_snap),
	N("nvnSamplerBuilderSetCompare", sampler_builder_set_compare),
	N("nvnSamplerBuilderSetBorderColor", sampler_builder_set_border_color),
	N("nvnSamplerBuilderSetBorderColori", sampler_builder_set_border_color_i),
	N("nvnSamplerBuilderSetBorderColorui", sampler_builder_set_border_color_ui),
	N("nvnSamplerBuilderSetMaxAnisotropy", sampler_builder_set_max_anisotropy),
	N("nvnSamplerBuilderSetReductionFilter", sampler_builder_set_reduction_filter),
	N("nvnSamplerInitialize", sampler_initialize),
	N("nvnSamplerFinalize", sampler_finalize),
	N("nvnSyncInitialize", sync_initialize),
	N("nvnSyncFinalize", sync_finalize),
	N("nvnSyncWait", sync_wait),
	N("nvnEventBuilderSetDefaults", event_builder_set_defaults),
	N("nvnEventBuilderSetStorage", event_builder_set_storage),
	N("nvnEventInitialize", event_initialize),
	N("nvnEventFinalize", event_finalize),
	N("nvnEventGetValue", event_get_value),
	N("nvnEventSignal", event_signal),
	N("nvnWindowBuilderSetDefaults", window_builder_set_defaults),
	N("nvnWindowBuilderSetDevice", window_builder_set_device),
	N("nvnWindowBuilderSetNativeWindow", window_builder_set_native_window),
	N("nvnWindowBuilderSetPresentInterval", window_builder_set_present_interval),
	N("nvnWindowBuilderSetTextures", window_builder_set_textures),
	N("nvnWindowInitialize", window_initialize),
	N("nvnWindowFinalize", window_finalize),
	N("nvnWindowSetCrop", window_set_crop),
	N("nvnWindowSetPresentInterval", window_set_present_interval),
	N("nvnWindowAcquireTexture", window_acquire_texture),
	N("nvnBlendStateSetDefaults", blend_state_set_defaults),
	N("nvnBlendStateSetBlendTarget", blend_state_set_blend_target),
	N("nvnBlendStateSetBlendFunc", blend_state_set_blend_func),
	N("nvnBlendStateSetBlendEquation", blend_state_set_blend_equation),
	N("nvnChannelMaskStateSetDefaults", channel_mask_state_set_defaults),
	N("nvnChannelMaskStateSetChannelMask", channel_mask_state_set_channel_mask),
	N("nvnColorStateSetDefaults", color_state_set_defaults),
	N("nvnColorStateSetBlendEnable", color_state_set_blend_enable),
	N("nvnDepthStencilStateSetDefaults", depth_stencil_state_set_defaults),
	N("nvnDepthStencilStateSetDepthFunc", depth_stencil_state_set_depth_func),
	N("nvnDepthStencilStateSetDepthTestEnable", depth_stencil_state_set_depth_test_enable),
	N("nvnDepthStencilStateSetDepthWriteEnable", depth_stencil_state_set_depth_write_enable),
	N("nvnDepthStencilStateSetStencilTestEnable", depth_stencil_state_set_stencil_test_enable),
	N("nvnDepthStencilStateSetStencilFunc", depth_stencil_state_set_stencil_func),
	N("nvnDepthStencilStateSetStencilOp", depth_stencil_state_set_stencil_op),
	N("nvnMultisampleStateSetDefaults", multisample_state_set_defaults),
	N("nvnMultisampleStateSetMultisampleEnable", multisample_state_set_multisample_enable),
	N("nvnMultisampleStateSetAlphaToCoverageEnable", multisample_state_set_alpha_to_coverage_enable),
	N("nvnMultisampleStateSetSamples", multisample_state_set_samples),
	N("nvnMultisampleStateSetSampleLocationsEnable", multisample_state_set_sample_locations_enable),
	N("nvnMultisampleStateSetSampleLocations", multisample_state_set_sample_locations),
	N("nvnPolygonStateSetDefaults", polygon_state_set_defaults),
	N("nvnPolygonStateSetCullFace", polygon_state_set_cull_face),
	N("nvnPolygonStateSetFrontFace", polygon_state_set_front_face),
	N("nvnPolygonStateSetPolygonMode", polygon_state_set_polygon_mode),
	N("nvnPolygonStateSetPolygonOffsetEnables", polygon_state_set_polygon_offset_enables),
	N("nvnVertexAttribStateSetDefaults", vertex_attrib_state_set_defaults),
	N("nvnVertexAttribStateSetFormat", vertex_attrib_state_set_format),
	N("nvnVertexAttribStateSetStreamIndex", vertex_attrib_state_set_stream_index),
	N("nvnVertexStreamStateSetDefaults", vertex_stream_state_set_defaults),
	N("nvnVertexStreamStateSetStride", vertex_stream_state_set_stride),
	N("nvnVertexStreamStateSetDivisor", vertex_stream_state_set_divisor),
	N("nvnQueueBuilderSetDefaults", queue_builder_set_defaults),
	N("nvnQueueBuilderSetDevice", queue_builder_set_device),
	N("nvnQueueBuilderSetFlags", queue_builder_set_flags),
	N("nvnQueueBuilderSetCommandMemorySize", queue_builder_set_command_memory_size),
	N("nvnQueueBuilderSetComputeMemorySize", queue_builder_set_compute_memory_size),
	N("nvnQueueBuilderSetControlMemorySize", queue_builder_set_control_memory_size),
	N("nvnQueueBuilderSetCommandFlushThreshold", queue_builder_set_command_flush_threshold),
	N("nvnQueueBuilderGetQueueMemorySize", queue_builder_get_queue_memory_size),
	N("nvnQueueBuilderSetQueueMemory", queue_builder_set_queue_memory),
	N("nvnQueueInitialize", queue_initialize),
	N("nvnQueueFinalize", queue_finalize),
	N("nvnQueueSubmitCommands", nvn_queue_submit),
	N("nvnQueueFlush", queue_flush),
	N("nvnQueueFinish", queue_finish),
	N("nvnQueueFenceSync", queue_fence_sync),
	N("nvnQueueGetError", queue_get_error),
	N("nvnQueuePresentTexture", queue_present_texture),
	N("nvnDeviceInstallDebugCallback", device_install_debug_callback),
	N("nvnDeviceFinalizeCommandHandle", nvn_finalize_command_handle),
	N("nvnProgramInitialize", program_initialize),
	N("nvnProgramFinalize", program_finalize),
	N("nvnProgramSetShaders", program_set_shaders),
};

// The lookup function is itself one of the names the game looks up.
static NvnFunction get_proc_address(const void *device, const char *name) {
	(void)device;
	if (strcmp(name, "nvnDeviceGetProcAddress") == 0) return (NvnFunction)(uintptr_t)get_proc_address;
	for (size_t i = 0; i < sizeof nvn_functions / sizeof nvn_functions[0]; i++)
		if (strcmp(name, nvn_functions[i].name) == 0) return (NvnFunction)(uintptr_t)nvn_functions[i].addr;
	for (size_t i = 0; i < nvn_command_function_count; i++)
		if (strcmp(name, nvn_command_functions[i].name) == 0) return (NvnFunction)(uintptr_t)nvn_command_functions[i].addr;
	return (NvnFunction)(uintptr_t)rt_config.missing_function(name);
}

static NvnFunction bootstrap_loader(const char *name) {
	if (rt_config.trace) rt_trace("nvn BootstrapLoader %s", name);
	return get_proc_address(NULL, name);
}

static const RtImport nvn_entries[] = {
	N("nvnBootstrapLoader", bootstrap_loader),
};
const RtImportTable rt_nvn_imports = {nvn_entries, sizeof nvn_entries / sizeof nvn_entries[0]};
