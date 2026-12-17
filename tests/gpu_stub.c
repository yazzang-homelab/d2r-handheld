// gpu.h without a renderer: counts what it is given. For tools and tests that only need to link.
#include "../runtime/gpu.h"
#include <stdio.h>

static unsigned long commands, presents;

bool gpu_start(const char *shader_dir) { (void)shader_dir; return true; }
bool gpu_active(void) { return true; }
void gpu_execute(Queue *queue, unsigned op, uint32_t argument, const uint64_t *payload) {
	(void)queue, (void)op, (void)argument, (void)payload;
	commands++;
}
void gpu_present(Queue *queue, const Texture *texture, const int crop[4]) { (void)queue, (void)texture, (void)crop; presents++; }
bool gpu_copy_in(Queue *queue, const uint64_t *payload) { (void)queue, (void)payload; return false; }
bool gpu_save_ppm(const Texture *texture, const int crop[4], const char *path) { (void)texture, (void)crop, (void)path; return false; }
void gpu_memory_changed(const MemoryPool *pool, size_t offset, size_t size) { (void)pool, (void)offset, (void)size; }
void gpu_texture_gone(const Texture *texture) { (void)texture; }
void gpu_program_gone(const Program *program) { (void)program; }
const char *gpu_report(void) {
	static char line[96];
	snprintf(line, sizeof line, "stub commands=%lu presents=%lu", commands, presents);
	return line;
}
void gpu_stop(void) {}
