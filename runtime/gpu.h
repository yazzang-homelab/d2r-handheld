// The renderer: carries the game's recorded graphics commands out with OpenGL ES 3.2 (gpu.c).
#ifndef RUNTIME_GPU_H
#define RUNTIME_GPU_H

#include "nvn.h"

// Opens the context (glctx.h) on the calling thread and prepares to draw. `shader_dir` holds the translated
// shaders, <id>.glsl by nvn_shader_id. False, with the reason on stderr, when there is nothing to draw with.
// Every other function here must be called on the same thread.
bool gpu_start(const char *shader_dir);
bool gpu_active(void);
// One command of a submission, in order. The operations and payloads are those of nvncmd.h. Commands whose
// effect is on memory the game reads (copies between buffers, events, counters) are not the renderer's and
// are ignored here.
void gpu_execute(Queue *queue, unsigned op, uint32_t argument, const uint64_t *payload);
// A CopyBufferToTexture command (its payload), carried out on the driver's texture. True when the texture's
// memory does not need the texels as well: the caller then leaves it alone. False without a renderer.
bool gpu_copy_in(Queue *queue, const uint64_t *payload);
// Shows a texture on the default framebuffer, scaled to fit, and swaps.
// `crop`: x, y, width, height of the part of the texture that is the picture; NULL for all of it.
void gpu_present(Queue *queue, const Texture *texture, const int crop[4]);
// Writes the texture's first level as a binary PPM (P6), top row first. False when it cannot be read.
bool gpu_save_ppm(const Texture *texture, const int crop[4], const char *path);
// The game wrote memory (see gputex_memory_changed), or is done with a texture or program.
void gpu_memory_changed(const MemoryPool *pool, size_t offset, size_t size);
void gpu_texture_gone(const Texture *texture);
void gpu_program_gone(const Program *program);
// One line of counters since the last call (draws, skipped draws, uploads), for traces. Returns a static buffer.
const char *gpu_report(void);
void gpu_stop(void);

typedef struct GpuLoadProfile {
	uint64_t shader_load_cnt, shader_load_us;
	uint64_t scache_hits, scache_misses;
	uint64_t compile_us, link_us;
	uint64_t copy_tex_cnt, copy_tex_us;
	uint64_t buf2tex_cnt, buf2tex_us;
	uint64_t ring_fence_hits, ring_fence_waits, ring_fence_wait_us, ring_finish_fallbacks;
} GpuLoadProfile;
void gpu_profile_load_snapshot(GpuLoadProfile *out);

#endif
