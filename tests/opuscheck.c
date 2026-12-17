// Calls the nn::codec decoder through its vtable, as the game does, on a known Opus silence packet.
// Build: cc -o opuscheck tests/opuscheck.c runtime/opus.c -ldl -lpthread   (needs libopus.so.0 at run time)
#include "../runtime/rt.h"
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

extern const RtImportTable rt_opus_imports;
RtConfig rt_config;
void rt_trace(const char *fmt, ...) { (void)fmt; }
_Noreturn void rt_die(const char *fmt, ...) {
	va_list ap;
	va_start(ap, fmt);
	vfprintf(stderr, fmt, ap);
	va_end(ap);
	fputc('\n', stderr);
	exit(2);
}

#define CHECK(c) do { if (!(c)) { fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #c); return 1; } } while (0)

typedef void *(*Method)();
static void *find(const char *name) {
	for (size_t i = 0; i < rt_opus_imports.count; i++)
		if (!strcmp(rt_opus_imports.entries[i].name, name)) return rt_opus_imports.entries[i].addr;
	return NULL;
}

static int run(void *object, int channels) {
	Method *vt = *(Method **)object;
	CHECK(!(uintptr_t)vt[3](object));
	long size = (long)vt[2](object, 48000, channels);
	CHECK(size > 0);
	CHECK((long)vt[2](object, 44100, channels) == 0);
	void *work = aligned_alloc(4096, (size + 4095) & ~4095L);
	CHECK(work);
	CHECK((uint32_t)(uintptr_t)vt[4](object, 44100, channels, work, size) != 0);
	CHECK((uint32_t)(uintptr_t)vt[4](object, 48000, channels, work, size - 16) != 0);
	CHECK(!(uint32_t)(uintptr_t)vt[4](object, 48000, channels, work, size));
	CHECK((uint8_t)(uintptr_t)vt[3](object));

	// 8-byte header (payload size, final range; big-endian) + 3-byte CELT fullband 20 ms silence frame.
	const uint8_t packet[] = {0, 0, 0, 3, 0, 0, 0, 0, 0xF8, 0xFF, 0xFE};
	int16_t pcm[960 * 2];
	memset(pcm, 0x5a, sizeof pcm);
	size_t consumed = 0;
	int samples = 0;
	CHECK(!(uint32_t)(uintptr_t)vt[9](object, &consumed, &samples, pcm, sizeof pcm, packet, sizeof packet));
	CHECK(consumed == sizeof packet);
	CHECK(samples == 960);
	for (int i = 0; i < 960 * channels; i++) CHECK(pcm[i] == 0);
	// Bytes past the decoded frames are untouched.
	if (channels == 1) CHECK(pcm[960] == 0x5a5a);
	// Truncated payload and an empty payload are errors that leave outputs alone.
	consumed = 77;
	CHECK((uint32_t)(uintptr_t)vt[9](object, &consumed, &samples, pcm, sizeof pcm, packet, sizeof packet - 1) != 0);
	CHECK(consumed == 77);
	const uint8_t empty[] = {0, 0, 0, 0, 0, 0, 0, 0};
	CHECK((uint32_t)(uintptr_t)vt[9](object, &consumed, &samples, pcm, sizeof pcm, empty, sizeof empty) != 0);
	vt[8](object);
	CHECK(!(uint32_t)(uintptr_t)vt[9](object, &consumed, &samples, pcm, sizeof pcm, packet, sizeof packet));
	CHECK(samples == 960);

	vt[5](object);
	CHECK(!(uint8_t)(uintptr_t)vt[3](object));
	CHECK((uint32_t)(uintptr_t)vt[9](object, &consumed, &samples, pcm, sizeof pcm, packet, sizeof packet) != 0);
	vt[0](object);
	free(work);
	return 0;
}

int main(void) {
	void *(*hw)(void *, int) = find("_ZN2nn5codec19HardwareOpusDecoderC1Ei");
	void *(*sw)(void *) = find("_ZN2nn5codec11OpusDecoderC1Ev");
	CHECK(hw && sw);
	for (int channels = 1; channels <= 2; channels++) {
		uint64_t hw_storage[8] = {0xdead}, sw_storage[6] = {0xdead};
		CHECK(hw(hw_storage, 0) == hw_storage);
		CHECK(run(hw_storage, channels) == 0);
		CHECK(sw(sw_storage) == sw_storage);
		CHECK(run(sw_storage, channels) == 0);
	}
	puts("opuscheck ok");
	return 0;
}
