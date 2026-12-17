#include <assert.h>
#include "../runtime/gpu.c"

static unsigned finishes;
static void finish(void) { finishes++; }
GlApi gl = {.Finish = finish};
_Noreturn void rt_die(const char *fmt, ...) { (void)fmt; abort(); }

static int allocations, updates, deletions;
static void gen(GLsizei n, GLuint *id) { assert(n == 1); *id = 12; }
static void bind(GLenum target, GLuint id) { assert(target == GL_SHADER_STORAGE_BUFFER && id == 12); }
static void remove_buffer(GLsizei n, const GLuint *id) { assert(n == 1 && *id == 12); deletions++; }
static void allocate(GLenum target, GLsizeiptr size, const void *data, GLenum usage) {
	assert(target == GL_SHADER_STORAGE_BUFFER && usage == GL_DYNAMIC_COPY && size == 19573408);
	assert(((const uint8_t *)data)[size - 1] == 99);
	allocations++;
}
static void update(GLenum target, GLintptr at, GLsizeiptr size, const void *data) {
	assert(target == GL_SHADER_STORAGE_BUFFER && at == 0 && size == 19573408);
	assert(((const uint8_t *)data)[size - 1] == 88);
	updates++;
}

static void check_large(void) {
	gl.GenBuffers = gen;
	gl.BindBuffer = bind;
	gl.DeleteBuffers = remove_buffer;
	gl.BufferData = allocate;
	gl.BufferSubData = update;
	static uint8_t data[19573408];
	BufferRange range = {(uintptr_t)data, sizeof data};
	LargeStorage *slot = &large_storage[VERTEX][0];
	data[sizeof data - 1] = 99;
	assert(upload_large(slot, &range) == 12);
	assert(upload_large(slot, &range) == 12);
	assert(allocations == 1 && updates == 0);
	retire_large(false);
	assert(!deletions);
	upload_epoch++;
	data[sizeof data - 1] = 88;
	assert(upload_large(slot, &range) == 12 && updates == 1);
	retire_large(false);
	retire_large(false);
	assert(deletions == 1 && !slot->buffer);
}

int main(void) {
	check_large();
	uint8_t bytes[64], src[] = {1, 2, 3, 4};
	memset(bytes, 0xff, sizeof bytes);
	Ring ring = {.map = bytes, .size = sizeof bytes};
	uintptr_t address = (uintptr_t)src;
	assert(ring_take(&ring, 4, 4) == 0);
	assert(upload(&ring, vertex_uploads, address, 4, 4, 4) == 4);
	assert(upload(&ring, vertex_uploads, address, 4, 4, 16) == 16);
	assert(upload(&ring, vertex_uploads, address, 4, 12, 16) == 32);
	for (int i = 36; i < 44; i++) assert(bytes[i] == 0);
	assert(upload(&ring, vertex_uploads, address, 4, 8, 4) == 32);
	assert(ring_take(&ring, 20, 4) == 44 && finishes == 0);
	assert(ring_take(&ring, 32, 4) == 0 && finishes == 1);
	memset(bytes + ring_take(&ring, 12, 4), 0xcc, 12);
	assert(upload(&ring, vertex_uploads, address, 4, 4, 4) == 44);
	assert(!memcmp(bytes + 44, src, 4));
	puts("ringcheck ok");
}
