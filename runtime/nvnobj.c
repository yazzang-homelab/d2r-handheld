// Readers of the graphics API's objects that need nothing from the rest of the runtime: the renderer, the
// trace writer and the host tools that replay traces use them as well as nvn.c.
#include "nvn.h"
#include <string.h>

enum { CONTROL_MAGIC = 0x98761234, CONTROL_SIZE_FIELD = 0x14, CONTROL_SIZE_BASE = 0x20, CONTROL_CONSTANT_BYTES_FIELD = 0x6fc,
	   CONTROL_CODE_SIZE_FIELD = 0x700, CONTROL_WHOLE_SIZE_FIELD = 0x704, SHADER_SIZE_MAX = 16 << 20 };

static uint32_t control_u32(const uint8_t *control, size_t offset) {
	uint32_t value;
	memcpy(&value, control + offset, sizeof value);
	return value;
}

uint64_t nvn_fnv1a(uint64_t hash, const uint8_t *bytes, size_t size) {
	for (size_t i = 0; i < size; i++) hash = (hash ^ bytes[i]) * 0x100000001b3ull;
	return hash;
}

bool nvn_shader_extent(const ShaderData *stage, ShaderExtent *extent) {
	if (stage->code == 0 || stage->control == NULL || control_u32(stage->control, 0) != CONTROL_MAGIC) return false;
	extent->control_size = (size_t)control_u32(stage->control, CONTROL_SIZE_FIELD) + CONTROL_SIZE_BASE;
	extent->code_size = control_u32(stage->control, CONTROL_CODE_SIZE_FIELD);
	extent->whole_size = control_u32(stage->control, CONTROL_WHOLE_SIZE_FIELD);
	extent->constant_bytes = control_u32(stage->control, CONTROL_CONSTANT_BYTES_FIELD);
	if (extent->whole_size < extent->code_size) extent->whole_size = extent->code_size;
	return extent->control_size <= SHADER_SIZE_MAX && extent->code_size != 0 && extent->whole_size <= SHADER_SIZE_MAX &&
		   extent->constant_bytes <= extent->whole_size - extent->code_size;
}

uint64_t nvn_shader_id(const ShaderData *stage) {
	ShaderExtent extent;
	if (!nvn_shader_extent(stage, &extent)) return 0;
	return nvn_fnv1a(NVN_FNV_SEED, (const uint8_t *)(uintptr_t)stage->code, extent.whole_size);
}

uint64_t nvn_program_hash(const void *program) {
	return program ? ((const Program *)program)->hash : 0;
}

static const void *entry_of(const DescriptorPool *pool, unsigned id) {
	if (!pool || !pool->pool || !pool->pool->memory || id >= (unsigned)pool->count || id == 0xfffff) return NULL;
	return pool->pool->memory + pool->offset + (size_t)id * DESCRIPTOR_SIZE;
}

const Texture *nvn_lookup_texture(const DescriptorPool *pool, unsigned id, TextureView *view) {
	const void *at = entry_of(pool, id);
	if (!at) return NULL;
	TextureDescriptor entry;
	memcpy(&entry, at, sizeof entry);
	*view = entry.view;
	return entry.texture;
}

const SamplerState *nvn_lookup_sampler(const DescriptorPool *pool, unsigned id) {
	const void *at = entry_of(pool, id);
	if (!at) return NULL;
	const SamplerState *state;
	memcpy(&state, at, sizeof state);
	return state;
}

Device *nvn_checked_device(const Device *device, const char *function) {
	if (device == NULL || device->magic != NVN_DEVICE_MAGIC) rt_die("%s: not an initialized device", function);
	return (Device *)(uintptr_t)device;
}

_Atomic uint32_t *nvn_event_value(const Event *event) {
	if (event->pool == NULL) return (_Atomic uint32_t *)(uintptr_t)&event->own_value;
	return (_Atomic uint32_t *)(void *)(event->pool->memory + event->offset);
}
