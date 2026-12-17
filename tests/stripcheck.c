#include <assert.h>
#include "../runtime/gputex.c"

enum { W = 1023, H = 1031, PITCH = 2048 };
static int next_row, calls;
static uint8_t data[288 * PITCH];

static void pixel_store(GLenum name, GLint value) {
	assert((name == GL_UNPACK_ALIGNMENT && (value == 1 || value == 4)) || (name == GL_UNPACK_ROW_LENGTH && !value));
}

static void capture(GLenum target, GLint level, GLint x, GLint y, GLsizei w, GLsizei h, GLenum format, GLenum type, const void *pixels) {
	assert(target == GL_TEXTURE_2D && level == 1 && x == 4 && y == 8 + next_row);
	assert(w == W && h > 0 && h + next_row <= H && w * h * 4 <= 512 * 1024);
	assert(format == GL_RGBA && type == GL_UNSIGNED_BYTE);
	const uint8_t *p = pixels;
	for (int r = 0; r < h; r++) for (int c = 0; c < W; c++, p += 4) {
		int red = ((r + next_row) / 4 + c / 4) % 3 == 0;
		assert(p[0] == red * 255 && !p[1] && p[2] == !red * 255 && p[3] == 255);
	}
	next_row += h;
	calls++;
}

static void capture_norm(GLenum target, GLint level, GLint x, GLint y, GLsizei w, GLsizei h, GLenum format, GLenum type, const void *pixels) {
	assert(target == GL_TEXTURE_2D && !x && !y && w == 33 && h == 9);
	assert(format == GL_RED && type == GL_HALF_FLOAT);
	const uint16_t *p = pixels;
	for (int i = 0; i < w * h; i++) assert(p[i] == (i % 2 ? 0 : level ? 0xbc00 : 0x3c00));
	calls++;
}

GlApi gl = {.PixelStorei = pixel_store, .TexSubImage2D = capture};
_Noreturn void rt_die(const char *fmt, ...) { (void)fmt; abort(); }

static void bind_test(GLenum target, GLuint texture) { assert(target == GL_TEXTURE_2D && texture == 5); }
static GLenum no_error(void) { return GL_NO_ERROR; }
static void capture_mip(GLenum target, GLint level, GLint x, GLint y, GLsizei w, GLsizei h, GLenum format, GLenum type, const void *pixels) {
	assert(target == GL_TEXTURE_2D && level == 0 && !x && !y && w == 8 && h == 8);
	assert(format == GL_RGBA && type == GL_UNSIGNED_BYTE && *(const uint8_t *)pixels == 123);
	calls++;
}

static void check_mip_tail(void) {
	MemoryPool pool = {.memory = data, .size = sizeof data};
	Entry e = {.pool = &pool, .storage_size = sizeof data, .format = &formats[37],
		.shape = {.target = TARGET_2D, .width = 16, .height = 16, .depth = 1, .format = 37, .levels = 3, .packaged_layout = 1},
		.g = {.target = GL_TEXTURE_2D, .name = 5, .dirty = true, .copied_levels = 1u << 2, .skipped_levels = 1}};
	size_t pitch;
	unsigned gobs;
	data[nvn_packaged_level(&e.shape, 0, &pitch, &gobs)] = 123;
	gl.BindTexture = bind_test;
	gl.GetError = no_error;
	gl.TexSubImage2D = capture_mip;
	calls = 0;
	gputex_sync(&e.g);
	assert(calls == 1 && !e.g.dirty && e.g.gpu_written && !e.g.copied_levels);
	gputex_sync(&e.g);
	assert(calls == 1);
}

int main(void) {
	Entry e = {.shape.format = 65, .format = &formats[65], .g.target = GL_TEXTURE_2D};
	for (unsigned bh = 0; bh <= 4; bh += 4) {
		Source src = {data, 0, PITCH, bh};
		for (int r = 0; r < H; r += 4) for (int c = 0; c < W; c += 4) {
			size_t at = bh ? swizzled(c * 2, r / 4, PITCH, bh) : (size_t)r / 4 * PITCH + c * 2;
			uint16_t color = (r / 4 + c / 4) % 3 == 0 ? 0xf800 : 31;
			memcpy(data + at, &color, 2);
			src.bytes = at + 8;
		}
		calls = next_row = 0;
		src.bytes--;
		assert(!put_box(&e, 1, 4, 8, 0, W, H, &src) && !calls);
		src.bytes++;
		assert(put_box(&e, 1, 4, 8, 0, W, H, &src));
		assert(next_row == H && calls > 1 && scratch_room <= 768 * 1024);
	}
	printf("stripcheck ok: %d calls per texture, %zu scratch bytes\n", calls, scratch_room);
	gl.TexSubImage2D = capture_norm;
	calls = 0;
	for (int sign = 0; sign <= 1; sign++) {
		e.shape.format = 6 + sign;
		e.format = &formats[6 + sign];
		Source src = {data, 2048, 128, 2};
		for (int i = 0; i < 33 * 9; i++) {
			uint16_t value = i % 2 ? 0 : sign ? 0x8000 : 0xffff;
			memcpy(data + swizzled(i % 33 * 2, i / 33, 128, 2), &value, 2);
		}
		assert(put_box(&e, sign, 0, 0, 0, 33, 9, &src));
	}
	assert(calls == 2);
	check_mip_tail();
	gputex_reset();
	assert(!scratch && !scratch_room);
	assert(scratch_for(64));
	gputex_reset();
	gputex_reset();
}
