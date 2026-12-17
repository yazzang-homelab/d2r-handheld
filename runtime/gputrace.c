// The trace writer; see gputrace.h.
#define _GNU_SOURCE
#include "gputrace.h"
#include "nvncmd.h"
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static struct {
	FILE *file;
	const char *path;
	uint64_t first, last;
	const DescriptorPool *textures, *samplers;
	bool started; // the pools the queue had when recording began are in the file
	uint64_t epoch; // changes whenever texture storage may have changed: once a frame and on every CHANGED
	uint64_t pages_written, bytes_written;
} T;

// --- pages already written ---

typedef struct {
	uint64_t page; // address; 0 for an empty slot
	uint64_t hash;
} Page;
static Page *pages;
static size_t page_room, page_count;

static Page *page_slot(uint64_t page) {
	if ((page_count + 1) * 2 > page_room) {
		size_t room = page_room ? page_room * 2 : 1 << 16;
		Page *grown = calloc(room, sizeof *grown);
		if (!grown) rt_die("gputrace: out of memory for %zu pages", room);
		for (size_t i = 0; i < page_room; i++) {
			if (!pages[i].page) continue;
			size_t at = (pages[i].page >> 12) * 0x9e3779b97f4a7c15ull >> 20 & (room - 1);
			while (grown[at].page) at = (at + 1) & (room - 1);
			grown[at] = pages[i];
		}
		free(pages);
		pages = grown;
		page_room = room;
	}
	size_t at = (page >> 12) * 0x9e3779b97f4a7c15ull >> 20 & (page_room - 1);
	while (pages[at].page && pages[at].page != page) at = (at + 1) & (page_room - 1);
	return &pages[at];
}

// Never 0 or 1; 1 stands for a page of zeros.
static uint64_t page_hash(const uint64_t *words) {
	uint64_t a = 0x9e3779b97f4a7c15ull, b = 0xc2b2ae3d27d4eb4full, any = 0;
	for (int i = 0; i < GPUTRACE_PAGE / 8; i += 2) {
		any |= words[i] | words[i + 1];
		a = (a ^ words[i]) * 0xff51afd7ed558ccdull;
		a = a << 29 | a >> 35;
		b = (b ^ words[i + 1]) * 0xc4ceb9fe1a85ec53ull;
		b = b << 31 | b >> 33;
	}
	if (!any) return 1;
	uint64_t hash = a ^ b * 0x9e3779b97f4a7c15ull;
	return hash < 2 ? 2 : hash;
}

static void put(const void *bytes, size_t size) {
	if (fwrite(bytes, 1, size, T.file) != size) rt_die("gputrace: cannot write %s", T.path);
}

static void record(uint64_t kind, uint64_t a, uint64_t b, uint64_t c) {
	put((uint64_t[]){kind, a, b, c}, 32);
}

// Writes the pages that hold [address, address + size) and differ from what the file has for them.
static void memory(uint64_t address, uint64_t size) {
	if (!address || !size) return;
	uint64_t at = address & ~(uint64_t)(GPUTRACE_PAGE - 1), end = (address + size + GPUTRACE_PAGE - 1) & ~(uint64_t)(GPUTRACE_PAGE - 1);
	uint64_t run = 0, run_kind = 0; // a run of adjacent pages to write as one record
	for (;; at += GPUTRACE_PAGE) {
		uint64_t kind = 0;
		if (at < end) {
			uint64_t hash = page_hash((const uint64_t *)(uintptr_t)at);
			Page *slot = page_slot(at);
			if (slot->hash != hash) {
				if (!slot->page) page_count++;
				*slot = (Page){at, hash};
				kind = hash == 1 ? GPUTRACE_ZERO : GPUTRACE_PAGES;
			}
		}
		if (run && kind != run_kind) {
			record(run_kind, run, at - run, 0);
			if (run_kind == GPUTRACE_PAGES) put((const void *)(uintptr_t)run, at - run);
			T.pages_written += (at - run) / GPUTRACE_PAGE;
			T.bytes_written += run_kind == GPUTRACE_PAGES ? at - run : 0;
			run = 0;
		}
		if (at >= end) break;
		if (kind && !run) run = at, run_kind = kind;
	}
}

// --- what a submission reaches ---

// Texture storage is compared once per epoch: only commands and what the game announces change it.
typedef struct {
	const Texture *texture;
	uint64_t epoch;
} Seen;
enum { SEEN = 1 << 14 };
static Seen seen[SEEN];

static void pool_object(const MemoryPool *pool) {
	if (pool) memory((uintptr_t)pool, sizeof *pool);
}

static void texture_object(const Texture *texture, bool storage) {
	if (!texture) return;
	memory((uintptr_t)texture, sizeof *texture);
	pool_object(texture->pool);
	if (!storage || !texture->pool || !texture->pool->memory) return;
	Seen *slot = &seen[((uintptr_t)texture >> 4) % SEEN];
	if (slot->texture == texture && slot->epoch == T.epoch) return;
	*slot = (Seen){texture, T.epoch};
	size_t bytes = texture->storage_size;
	if (texture->shape.packaged_layout && nvn_packaged_bytes(&texture->shape) > bytes) bytes = nvn_packaged_bytes(&texture->shape);
	if ((size_t)texture->offset <= texture->pool->size && bytes <= texture->pool->size - (size_t)texture->offset)
		memory((uintptr_t)texture->pool->memory + (size_t)texture->offset, bytes);
}

static void descriptor_pool(const DescriptorPool *descriptors) {
	if (!descriptors) return;
	memory((uintptr_t)descriptors, sizeof *descriptors);
	pool_object(descriptors->pool);
}

static const uint8_t *descriptor(const DescriptorPool *descriptors, unsigned id) {
	if (!descriptors || !descriptors->pool || !descriptors->pool->memory || id >= (unsigned)descriptors->count) return NULL;
	const uint8_t *at = descriptors->pool->memory + descriptors->offset + (size_t)id * DESCRIPTOR_SIZE;
	memory((uintptr_t)at, DESCRIPTOR_SIZE);
	return at;
}

static void ranges(const uint64_t *payload) {
	unsigned count = (unsigned)(payload[0] >> 32);
	for (unsigned i = 0; i < count; i++) memory(payload[1 + 2 * i], payload[2 + 2 * i]);
}

static void target(const uint64_t *payload, bool storage) {
	texture_object((const Texture *)(uintptr_t)payload[0], storage);
}

// The bytes a copy between a buffer and `box` of a texture can touch in the buffer, generously.
static uint64_t copy_extent(const Texture *texture, const int32_t box[6], ptrdiff_t stride) {
	int format = texture->shape.format;
	if (format <= 0 || format >= nvn_format_count || !nvn_formats[format].bytes) return 0;
	const NvnFormat *f = &nvn_formats[format];
	uint64_t row = (uint64_t)((box[3] + f->width - 1) / f->width) * f->bytes, rows = (uint64_t)(box[4] + f->height - 1) / f->height;
	if (stride > 0 && (uint64_t)stride > row) row = (uint64_t)stride;
	return row * rows * (uint64_t)(box[5] > 0 ? box[5] : 1);
}

static void command(unsigned op, uint32_t argument, const uint64_t *payload, ptrdiff_t *row_stride) {
	static const unsigned index_bytes[] = {1, 2, 4, 4};
	switch (op) {
	case OP_BIND_PROGRAM: {
		const Program *program = (const Program *)(uintptr_t)payload[0];
		if (!program) break;
		memory((uintptr_t)program, sizeof *program);
		for (int i = 0; i < program->stage_count && i < SHADER_STAGES; i++) {
			ShaderExtent extent;
			if (!nvn_shader_extent(&program->stages[i], &extent)) continue;
			memory(program->stages[i].code, extent.whole_size);
			memory((uintptr_t)program->stages[i].control, extent.control_size);
		}
		break;
	}
	case OP_BIND_VERTEX_BUFFERS:
	case OP_BIND_UNIFORM_BUFFERS:
	case OP_BIND_STORAGE_BUFFERS: ranges(payload); break;
	case OP_SET_TEXTURE_POOL:
		T.textures = (const DescriptorPool *)(uintptr_t)payload[0];
		descriptor_pool(T.textures);
		break;
	case OP_SET_SAMPLER_POOL:
		T.samplers = (const DescriptorPool *)(uintptr_t)payload[0];
		descriptor_pool(T.samplers);
		break;
	case OP_BIND_IMAGES:
	case OP_BIND_SEPARATE_TEXTURES:
		for (unsigned i = 0, count = (unsigned)(payload[0] >> 32); i < count; i++) {
			const uint8_t *at = descriptor(T.textures, (unsigned)payload[1 + i] & 0xfffff);
			if (!at) continue;
			TextureDescriptor entry;
			memcpy(&entry, at, sizeof entry);
			texture_object(entry.texture, true);
		}
		break;
	case OP_BIND_SEPARATE_SAMPLERS:
		for (unsigned i = 0, count = (unsigned)(payload[0] >> 32); i < count; i++) {
			const uint8_t *at = descriptor(T.samplers, (unsigned)(payload[1 + i] >> 20) & 0xfff);
			if (!at) continue;
			const SamplerState *state;
			memcpy(&state, at, sizeof state);
			if (state) memory((uintptr_t)state, sizeof *state);
		}
		break;
	case OP_SET_RENDER_TARGETS:
		// With storage: a target is first filled from its memory, which a draw that covers part of it leaves showing.
		for (unsigned i = 0; i <= argument; i++) target(payload + i * TARGET_WORDS, true);
		break;
	case OP_CLEAR_TEXTURE:
	case OP_CLEAR_TEXTURE_UI: target(payload, false); break;
	case OP_SET_COPY_ROW_STRIDE: *row_stride = (ptrdiff_t)payload[0]; break;
	case OP_COPY_BUFFER_TO_BUFFER:
		memory(payload[0], payload[2]);
		memory(payload[1], payload[2]); // as it is before the copy: replaying writes it
		break;
	case OP_UPDATE_UNIFORM_BUFFER: memory(payload[0], argument); break;
	case OP_COPY_BUFFER_TO_TEXTURE:
	case OP_COPY_TEXTURE_TO_BUFFER: {
		const Texture *texture = (const Texture *)(uintptr_t)payload[1];
		CopyRegion region;
		memcpy(&region, payload + 1 + TARGET_WORDS, sizeof region);
		texture_object(texture, true); // also the destination of a copy: replaying writes the texels to memory as well
		if (texture) memory(payload[0], copy_extent(texture, region.box, *row_stride));
		break;
	}
	case OP_COPY_TEXTURE_TO_TEXTURE:
		target(payload, true);
		target(payload + TARGET_WORDS + REGION_WORDS, true);
		break;
	case OP_DOWNSAMPLE_TEXTURE_VIEW:
	case OP_TILED_DOWNSAMPLE_TEXTURE_VIEW:
		target(payload, true);
		target(payload + TARGET_WORDS, false);
		break;
	case OP_DISPATCH_COMPUTE_INDIRECT: memory(payload[0], 12); break;
	case OP_DRAW_ELEMENTS_INSTANCED: memory(payload[1], (uint64_t)(uint32_t)payload[0] * index_bytes[argument >> 8 & 3]); break;
	case OP_MULTI_DRAW_ARRAYS_INDIRECT_COUNT:
	case OP_MULTI_DRAW_ELEMENTS_INDIRECT_COUNT: {
		IndirectBatch batch;
		if (!indirect_batch(&batch, op, argument, payload)) break;
		memory(payload[op == OP_MULTI_DRAW_ELEMENTS_INDIRECT_COUNT ? 2 : 1], 4);
		for (uint32_t i = 0; i < batch.count; i++) {
			uint32_t words[5];
			memory(indirect_record(&batch, i, words), batch.record_bytes);
			if (batch.index_bytes && words[0] && words[1])
				memory(batch.indices + (uint64_t)words[2] * batch.index_bytes, (uint64_t)words[0] * batch.index_bytes);
		}
		break;
	}
	default:
		break;
	}
}

// Announcements come from any thread; the file belongs to the one that submits, which writes them next.
typedef struct {
	const MemoryPool *pool;
	size_t offset, size;
} Change;
static pthread_mutex_t change_lock = PTHREAD_MUTEX_INITIALIZER;
static Change *changes;
static size_t change_count, change_room;

void gputrace_memory_changed(const MemoryPool *pool, size_t offset, size_t size) {
	if (!T.file) return;
	pthread_mutex_lock(&change_lock);
	if (change_count == change_room) {
		change_room = change_room ? change_room * 2 : 256;
		changes = realloc(changes, change_room * sizeof *changes);
		if (!changes) rt_die("gputrace: out of memory");
	}
	changes[change_count++] = (Change){pool, offset, size};
	pthread_mutex_unlock(&change_lock);
}

static void write_changes(bool keep) {
	pthread_mutex_lock(&change_lock);
	for (size_t i = 0; keep && i < change_count; i++) {
		pool_object(changes[i].pool);
		record(GPUTRACE_CHANGED, (uintptr_t)changes[i].pool, changes[i].offset, changes[i].size);
	}
	if (change_count) T.epoch++;
	change_count = 0;
	pthread_mutex_unlock(&change_lock);
}

void gputrace_start(const char *path, uint64_t first_frame, uint64_t last_frame) {
	T.file = fopen(path, "wbe");
	if (!T.file) rt_die("gputrace: cannot create %s", path);
	T.path = path;
	T.first = first_frame;
	T.last = last_frame;
	T.epoch = 1;
	setvbuf(T.file, NULL, _IOFBF, 1 << 20);
	put(GPUTRACE_MAGIC, 8);
}

bool gputrace_recording(const Queue *queue) {
	return T.file != NULL && queue->frames >= T.first && queue->frames <= T.last;
}

void gputrace_submit(const Queue *queue, int count, const uint64_t *handles) {
	if (!gputrace_recording(queue)) {
		write_changes(false);
		return;
	}
	if (!T.started) {
		T.started = true;
		T.textures = queue->texture_pool;
		T.samplers = queue->sampler_pool;
		descriptor_pool(T.textures);
		descriptor_pool(T.samplers);
		record(GPUTRACE_POOLS, (uintptr_t)T.textures, (uintptr_t)T.samplers, 0);
	}
	write_changes(true);
	for (int i = 0; i < count; i++) {
		ptrdiff_t row_stride = 0;
		for (const Node *node = (const Node *)(uintptr_t)handles[i]; node != NULL && node->magic == NODE_MAGIC; node = node->next) {
			memory((uintptr_t)node, sizeof *node);
			const uint64_t *at = node->run;
			for (; at != NULL && (uint16_t)*at != OP_END_OF_RUN; at += (uint16_t)(*at >> 16)) {
				unsigned op = (uint16_t)*at, words = (uint16_t)(*at >> 16);
				if (op >= OP_COUNT || words == 0) rt_die("gputrace: command memory was overwritten after recording");
				command(op, (uint32_t)(*at >> 32), at + 1, &row_stride);
			}
			if (node->run) memory((uintptr_t)node->run, (size_t)((const uint8_t *)(at + 1) - (const uint8_t *)node->run));
		}
		record(GPUTRACE_SUBMIT, handles[i], 0, 0);
	}
}

void gputrace_present(const Queue *queue, const Texture *texture, const int crop[4]) {
	if (!gputrace_recording(queue)) return;
	texture_object(texture, true);
	// The window's crop, 16 bits each of x, y, width, height.
	record(GPUTRACE_PRESENT, (uintptr_t)texture, queue->frames,
		   (uint64_t)(uint16_t)crop[0] | (uint64_t)(uint16_t)crop[1] << 16 | (uint64_t)(uint16_t)crop[2] << 32 | (uint64_t)(uint16_t)crop[3] << 48);
	T.epoch++;
	if (queue->frames < T.last) return;
	if (fclose(T.file) != 0) rt_die("gputrace: cannot finish %s", T.path);
	T.file = NULL;
	if (rt_config.trace) rt_trace("gputrace wrote %llu pages, %llu bytes", (unsigned long long)T.pages_written, (unsigned long long)T.bytes_written);
}

