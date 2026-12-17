// The renderer's textures: an OpenGL ES texture for each of the game's textures that a command uses, filled
// from the game's memory when that is where the texels are.
//
// A texture's texels start out in its memory pool (the game loads files there, or copies in with commands).
// Once a command has drawn or copied into the texture on the GPU the GL texture is the only current copy
// (`gpu_written`) and the memory is never read again.
#ifndef RUNTIME_GPUTEX_H
#define RUNTIME_GPUTEX_H

#include "gl.h"
#include <stdio.h>
#include "nvn.h"

typedef struct GpuTexture {
	const Texture *owner;
	GLuint name;
	GLuint buffer;			// of a GL_TEXTURE_BUFFER: where its elements are
	GLenum target;			// GL_TEXTURE_2D, _2D_ARRAY, _3D, _CUBE_MAP, _CUBE_MAP_ARRAY, _2D_MULTISAMPLE, _BUFFER
	GLenum internal_format; // sized, as given to glTexStorage*
	GLenum attachment;		// GL_COLOR_ATTACHMENT0, GL_DEPTH_ATTACHMENT, GL_STENCIL_ATTACHMENT or GL_DEPTH_STENCIL_ATTACHMENT
	int format;				// the game's format number the storage was made for
	int width, height, depth, levels, samples; // of the GL storage; depth counts layers or slices (6 for a cube map)
	int skipped_levels;		// leading levels of the game's texture the GL storage leaves out
	bool integer;			// sampled and written as integers (isampler/usampler)
	bool is_signed;			// of an integer format
	bool srgb;
	bool dirty;				// the memory has texels the GL texture does not: gputex_sync uploads them
	bool gpu_written;
	uint32_t copied_levels; // complete 2D mips already uploaded before first sampling
	uint16_t drawn;			// the renderer's: where it keeps what it knows of a texture commands draw into, 0 before any has
	uint32_t undrawn;		// the renderer's: how many places had been given out when it last found this texture has none
} GpuTexture;

// Textures whose longer side is more than this many texels leave out leading levels until it is not, as long
// as the game's texture has the smaller levels. 0 (the default): never. Applies to textures created afterwards.
void gputex_set_extent_limit(int texels);

// The GL texture of a game texture, created with storage for every level on first use and marked dirty.
// NULL, after one line on stderr naming the format or target, for a texture this cannot represent.
GpuTexture *gputex_get(const Texture *texture);
// The same when the GL texture has been made already and NULL when not: nothing is made, for asking about a texture.
GpuTexture *gputex_find(const Texture *texture);

// Uploads from the texture's memory when it is dirty and not gpu_written (a buffer texture: whenever the
// memory differs from what was last uploaded; nothing tells of writes to a buffer). Leaves GL_TEXTURE_2D etc. bound to
// whatever it needs on the active unit; callers bind afterwards.
void gputex_sync(GpuTexture *texture);

// The game's memory may have changed since the previous epoch (a new submission, or a command that writes
// memory): the next gputex_sync of a buffer texture compares its memory again, later ones in the epoch do not.
void gputex_memory_epoch(uint64_t epoch);

// The CopyBufferToTexture command: texels of `box` (x, y, z, width, height, depth; z and depth count layers or
// slices) of the level and layer `view` starts at come from `data`, rows `stride` bytes apart (0: packed).
// Compressed formats come as blocks. Marks nothing dirty: the caller has also updated the memory, or not, as
// it sees fit. False when it could not be done exactly.
bool gputex_copy_in(GpuTexture *texture, const TextureView *view, const int32_t box[6], const void *data, ptrdiff_t stride);

// Reads one level of one layer back as 8-bit RGBA, top row first, into `rgba` (4 * width * height bytes of that
// level). For captures and tests: floats are clamped to 0..1, depth is written as gray.
bool gputex_read_rgba(GpuTexture *texture, int level, int layer, uint8_t *rgba);

// The game wrote `size` bytes at `offset` of `pool` (nvnMemoryPoolFlushMappedRange, or a command that copied
// into memory): every known texture whose storage overlaps becomes dirty unless it is gpu_written.
void gputex_memory_changed(const MemoryPool *pool, size_t offset, size_t size);

// The game finalized the texture or is about to initialize one in the same storage: deletes the GL texture.
void gputex_forget(const Texture *texture);
// Deletes everything (the context is going away).
void gputex_reset(void);

// Bytes of GL storage in use by all textures, for reports.
size_t gputex_bytes(void);
// One line per texture the driver holds, for looking at where memory goes.
void gputex_list(FILE *out);

// Enables or disables hardware-compressed BCn -> ETC2/EAC transcoding for eligible packaged textures.
// Can also be controlled via the D2R_ETC2 environment variable (0 = off, 1 = on; default on).
void gputex_set_etc2(bool enable);
// Optional directory for content-addressed transcoded ETC2 disk cache (also settable via D2R_TEX_CACHE).
void gputex_set_cache_dir(const char *dir);
// Marks a texture as used in `frame` for LRU eviction ordering.
void gputex_touch(GpuTexture *g, uint64_t frame);
// Sets a soft VRAM budget in bytes (0 = unlimited). When non-zero, clean packaged textures keep their
// CPU backing pages intact so gputex_evict_lru() can evict and transparently re-upload them on demand.
void gputex_set_vram_budget(size_t bytes);
// Evicts least-recently-used clean packaged textures unused for at least `min_age` frames until VRAM is
// within budget. Returns total bytes reclaimed.
size_t gputex_evict_lru(uint64_t current_frame, uint64_t min_age);

typedef struct GpuTexProfile {
	uint64_t sync_cnt, sync_us;
	uint64_t copy_in_cnt, copy_in_us;
	uint64_t etc2_cnt, etc2_us;
	uint64_t gl_upload_us;
	uint64_t reclaim_cnt, reclaim_bytes;
	uint64_t cache_hits, cache_misses;
} GpuTexProfile;
void gputex_profile_snapshot(GpuTexProfile *out);

#endif
