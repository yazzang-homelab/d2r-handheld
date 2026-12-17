// Standalone check of runtime/film.c against a known WebM (VP8 or VP9, 64x48, 4 frames at 10 fps).
// Build: cc -O2 -o filmcheck tests/filmcheck.c runtime/film.c -ldl -lpthread
// Run:   filmcheck clip.webm
#include "../runtime/film.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define W 64
#define H 48
#define FRAMES 4
#define FRAME_BYTES (W * H + 2 * (W / 2) * (H / 2))
#define CHECK(c) do { if (!(c)) { fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #c); return 1; } } while (0)

typedef struct { const uint8_t *data; int64_t size; long fail_after; long calls; } Src;

static size_t src_read(void *ctx, int64_t off, void *buf, size_t len) {
	Src *s = ctx;
	s->calls++;
	if (s->fail_after >= 0 && s->calls > s->fail_after) return 0;
	if (off < 0 || off >= s->size) return 0;
	if ((int64_t)len > s->size - off) len = (size_t)(s->size - off);
	memcpy(buf, s->data + off, len);
	return len;
}

static int pass(Film *f, uint8_t *buf, int64_t *times) {
	for (int i = 0; i < FRAMES; i++) {
		CHECK(film_decode(f, buf, FRAME_BYTES, &times[i]) == 1);
		if (i) CHECK(times[i] > times[i - 1]);
	}
	CHECK(film_decode(f, buf, FRAME_BYTES, NULL) == 0);
	CHECK(film_decode(f, buf, FRAME_BYTES, NULL) == 0); // EOF is sticky
	return 0;
}

int main(int argc, char **argv) {
	if (argc != 2) { fprintf(stderr, "usage: %s clip.webm\n", argv[0]); return 2; }
	FILE *fp = fopen(argv[1], "rb");
	if (!fp) { perror(argv[1]); return 2; }
	fseek(fp, 0, SEEK_END);
	long n = ftell(fp);
	fseek(fp, 0, SEEK_SET);
	uint8_t *data = malloc(n > 0 ? (size_t)n : 1);
	if (n <= 0 || !data || fread(data, 1, (size_t)n, fp) != (size_t)n) { fprintf(stderr, "read failed\n"); return 2; }
	fclose(fp);

	// Argument errors.
	Src s = { data, n, -1, 0 };
	CHECK(film_open(NULL, &s, n) == NULL);
	CHECK(film_open(src_read, &s, 0) == NULL);
	CHECK(film_open(src_read, &s, -1) == NULL);
	film_close(NULL);
	CHECK(film_width(NULL) == 0 && film_height(NULL) == 0 && film_duration_us(NULL) == 0 && film_mime(NULL) == NULL);
	CHECK(!film_rewind(NULL));

	// Garbage input is rejected, not crashed on.
	uint8_t junk[4096];
	memset(junk, 0xA5, sizeof junk);
	Src js = { junk, sizeof junk, -1, 0 };
	CHECK(film_open(src_read, &js, sizeof junk) == NULL);
	// Truncated header is rejected.
	Src ts = { data, 16, -1, 0 };
	CHECK(film_open(src_read, &ts, 16) == NULL);
	// I/O failure during open is rejected.
	Src fs = { data, n, 0, 0 };
	CHECK(film_open(src_read, &fs, n) == NULL);

	Src ok = { data, n, -1, 0 };
	Film *f = film_open(src_read, &ok, n);
	if (!f) { fprintf(stderr, "film_open failed (FFmpeg 6.x libs missing/incompatible or bad clip)\n"); return 1; }
	CHECK(film_width(f) == W && film_height(f) == H);
	const char *m = film_mime(f);
	CHECK(m && (!strcmp(m, "video/x-vnd.on2.vp8") || !strcmp(m, "video/x-vnd.on2.vp9")));
	int64_t dur = film_duration_us(f);
	CHECK(dur == 0 || (dur >= 300000 && dur <= 600000));

	uint8_t *buf = malloc(FRAME_BYTES + 16);
	CHECK(buf);
	// Capacity and argument errors do not consume a frame.
	CHECK(film_decode(f, buf, FRAME_BYTES - 1, NULL) == -1);
	CHECK(film_decode(f, buf, 0, NULL) == -1);
	CHECK(film_decode(f, NULL, FRAME_BYTES, NULL) == -1);
	CHECK(film_decode(NULL, buf, FRAME_BYTES, NULL) == -1);

	int64_t t1[FRAMES], t2[FRAMES];
	CHECK(pass(f, buf, t1) == 0);
	CHECK(t1[0] == 0);
	for (int i = 0; i < FRAMES; i++) CHECK(t1[i] == (int64_t)i * 100000); // 10 fps
	// Rewind yields the same sequence again, repeatedly.
	for (int round = 0; round < 2; round++) {
		CHECK(film_rewind(f));
		CHECK(pass(f, buf, t2) == 0);
		CHECK(memcmp(t1, t2, sizeof t1) == 0);
	}
	// Rewind mid-stream.
	CHECK(film_rewind(f));
	CHECK(film_decode(f, buf, FRAME_BYTES, &t2[0]) == 1 && t2[0] == 0);
	CHECK(film_rewind(f));
	CHECK(film_decode(f, buf, FRAME_BYTES, &t2[0]) == 1 && t2[0] == 0);
	// Pixels are plausible planar I420: buffer beyond the frame is untouched.
	memset(buf, 0x5A, FRAME_BYTES + 16);
	CHECK(film_rewind(f));
	CHECK(film_decode(f, buf, FRAME_BYTES, NULL) == 1);
	for (int i = 0; i < 16; i++) CHECK(buf[FRAME_BYTES + i] == 0x5A);
	film_close(f);

	// I/O error mid-stream surfaces as -1 (after open has succeeded): fail every read after open.
	Src late = { data, n, -1, 0 };
	f = film_open(src_read, &late, n);
	CHECK(f);
	late.fail_after = late.calls;
	int r = 1, got = 0;
	while (r == 1 && got < FRAMES + 1) { r = film_decode(f, buf, FRAME_BYTES, NULL); if (r == 1) got++; }
	// Small clips may be fully buffered at open; then decoding legitimately completes.
	CHECK(r == -1 || (r == 0 && got == FRAMES));
	film_close(f);

	free(buf);
	free(data);
	puts("filmcheck: ok");
	return 0;
}
