// replay TRACE [--shaders DIR] [--shader-cache DIR] [--ppm PREFIX [--ppm-frame N]] [--loops N] [--texture-limit N]: draws the frames
// of a trace (runtime/gputrace.h) with the renderer, without the game. Prints one line per frame; with --ppm saves
// every presented picture as PREFIX<frame>.ppm, or with --ppm-frame only the one whose frame number in the trace is
// N (the whole trace is still drawn; a trace without that frame is an error); a picture that cannot be saved is an
// error. With --loops draws the whole trace N times and times each pass; pictures are saved in the first pass only.
// --texture-limit sets rt_config.texture_limit (levels of textures longer than N are left out; 0: none).
// Numbers must be plain decimal digits that fit their range.
//
// The trace's memory is mapped at the addresses it had in the game's process, which only works when nothing of
// this process is there: the tool is linked at a fixed low address and restarts itself with address space
// randomisation off. Should an address still be taken, it says so and the trace has to be recorded again.
//
// Host build (Mesa):
//   gcc -std=gnu11 -O2 -no-pie -Iruntime -Isysroot/include tools/replay.c tools/host/glctx_egl.c runtime/gpu.c runtime/gputex.c
//       runtime/gl.c runtime/nvncmd.c runtime/nvncopy.c runtime/nvnobj.c runtime/sprites.c runtime/blocks.c runtime/gputrace.c
//       -o out/host/replay -lEGL -lGLESv2 -ldl -lm -pthread
#define _GNU_SOURCE
#include "gpu.h"
#include "gl.h"
#include "gputrace.h"
#include "rt.h"
#include <errno.h>
#include <execinfo.h>
#include <limits.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/personality.h>
#include <time.h>
#include <unistd.h>

RtConfig rt_config;

_Noreturn void rt_die(const char *fmt, ...) {
	va_list args;
	va_start(args, fmt);
	fputs("replay: ", stderr);
	vfprintf(stderr, fmt, args);
	fputc('\n', stderr);
	va_end(args);
	exit(1);
}

void rt_trace(const char *fmt, ...) {
	va_list args;
	va_start(args, fmt);
	fputs("TRACE ", stdout);
	vprintf(fmt, args);
	putchar('\n');
	va_end(args);
}

// Pages of the trace that are mapped, one bit each, in 1 GiB regions found by a small table.
enum { REGION_BITS = 30, REGIONS = 256, REGION_PAGES = 1 << (REGION_BITS - 12) };
static struct {
	uint64_t base;
	uint64_t *bits;
} regions[REGIONS];

static uint64_t *region_bits(uint64_t address) {
	uint64_t base = address >> REGION_BITS << REGION_BITS;
	for (int i = 0; i < REGIONS; i++) {
		if (regions[i].bits && regions[i].base == base) return regions[i].bits;
		if (!regions[i].bits) {
			regions[i].base = base;
			regions[i].bits = calloc(REGION_PAGES / 64, 8);
			if (!regions[i].bits) rt_die("out of memory");
			return regions[i].bits;
		}
	}
	rt_die("the trace's memory is spread over more than %d GiB-sized regions", REGIONS);
}

static void map(uint64_t address, uint64_t size) {
	for (uint64_t at = address; at < address + size;) {
		uint64_t *bits = region_bits(at), page = (at & ((1ull << REGION_BITS) - 1)) >> 12;
		if (bits[page / 64] >> page % 64 & 1) {
			at += GPUTRACE_PAGE;
			continue;
		}
		// The run of unmapped pages from here, within this region.
		uint64_t end = at;
		for (uint64_t p = page; end < address + size && p < REGION_PAGES && !(bits[p / 64] >> p % 64 & 1); p++, end += GPUTRACE_PAGE) bits[p / 64] |= 1ull << p % 64;
		void *got = mmap((void *)(uintptr_t)at, end - at, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED_NOREPLACE, -1, 0);
		if (got != (void *)(uintptr_t)at) {
			if (got != MAP_FAILED) munmap(got, end - at);
			rt_die("cannot map 0x%llx bytes at 0x%llx (%s): this process has something there. Record the trace again.",
				   (unsigned long long)(end - at), (unsigned long long)at, got == MAP_FAILED ? strerror(errno) : "address in use");
		}
		at = end;
	}
}

// A fault while replaying is nearly always memory the trace does not have: say which address.
static void on_fault(int sig, siginfo_t *info, void *context) {
	(void)context;
	char line[96];
	int n = snprintf(line, sizeof line, "replay: signal %d at address %p\n", sig, info->si_addr);
	if (write(2, line, (size_t)n) < 0) _exit(3);
	void *frames[32];
	backtrace_symbols_fd(frames, backtrace(frames, 32), 2);
	_exit(3);
}

static double now_ms(void) {
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec * 1e3 + t.tv_nsec / 1e6;
}

// Draws the trace once. Saves the presented pictures under the prefix ppm (none if NULL): all of them, or only
// those of trace frame number frame when only_frame. Returns how many pictures were saved.
static uint64_t pass(FILE *file, const char *path, const char *ppm, bool only_frame, uint64_t frame, Queue *queue, bool quiet) {
	uint64_t saved = 0;
	// D2R_REPLAY_TIMING separates command submission from the final GPU drain.
	// Exclude trace I/O and PPM readback. Submission includes any internal waits.
	bool timing = getenv("D2R_REPLAY_TIMING") != NULL;
	double submit = 0;
	char magic[8];
	rewind(file);
	if (fread(magic, 1, 8, file) != 8 || memcmp(magic, GPUTRACE_MAGIC, 8)) rt_die("%s is not a trace (%s)", path, GPUTRACE_MAGIC);
	uint64_t header[4];
	while (fread(header, 8, 4, file) == 4) {
		uint64_t a = header[1], b = header[2];
		switch (header[0]) {
		case GPUTRACE_PAGES:
		case GPUTRACE_ZERO:
			if ((a | b) % GPUTRACE_PAGE || !a || !b) rt_die("%s: memory record 0x%llx+0x%llx", path, (unsigned long long)a, (unsigned long long)b);
			map(a, b);
			if (header[0] == GPUTRACE_ZERO) memset((void *)(uintptr_t)a, 0, b);
			else if (fread((void *)(uintptr_t)a, 1, b, file) != b) rt_die("%s ends inside a record", path);
			break;
		case GPUTRACE_POOLS:
			queue->texture_pool = (const DescriptorPool *)(uintptr_t)a;
			queue->sampler_pool = (const DescriptorPool *)(uintptr_t)b;
			break;
		case GPUTRACE_SUBMIT: {
			double start = timing ? now_ms() : 0;
			nvn_queue_replay(queue, a);
			if (timing) submit += now_ms() - start;
			break;
		}
		case GPUTRACE_CHANGED: gpu_memory_changed((const MemoryPool *)(uintptr_t)a, b, header[3]); break;
		case GPUTRACE_PRESENT: {
			const Texture *texture = (const Texture *)(uintptr_t)a;
			int crop[4] = {(uint16_t)header[3], (uint16_t)(header[3] >> 16), (uint16_t)(header[3] >> 32), (uint16_t)(header[3] >> 48)};
			double start = timing ? now_ms() : 0;
			gpu_present(queue, texture, crop);
			if (timing) {
				double submitted = now_ms();
				gl.Finish();
				double finished = now_ms();
				printf("TIMING %llu submit_ms=%.3f present_ms=%.3f drain_ms=%.3f\n", (unsigned long long)b,
					   submit, submitted - start, finished - submitted);
				submit = 0;
			}
			if (ppm && (!only_frame || b == frame)) {
				char name[4096];
				int length = snprintf(name, sizeof name, "%s%llu.ppm", ppm, (unsigned long long)b);
				if (length < 0 || (size_t)length >= sizeof name) rt_die("the name of picture %llu is too long", (unsigned long long)b);
				if (!gpu_save_ppm(texture, crop, name)) rt_die("cannot save %s", name);
				saved++;
			}
			queue->frames++;
			if (!quiet) printf("FRAME %llu %s\n", (unsigned long long)b, gpu_report());
			break;
		}
		default: rt_die("%s: record kind %llu", path, (unsigned long long)header[0]);
		}
	}
	return saved;
}

// Reads text as a decimal number from min to max: digits only (no sign, spaces or other bases).
static bool parse_number(const char *text, uint64_t min, uint64_t max, uint64_t *out) {
	if (text[0] < '0' || text[0] > '9') return false;
	errno = 0;
	char *end;
	unsigned long long value = strtoull(text, &end, 10);
	if (errno || *end || value < min || value > max) return false;
	*out = value;
	return true;
}

int main(int argc, char **argv) {
	// Randomisation off, so the libraries of this process are at the top of the address space every time.
	int persona = personality(0xffffffff);
	if (persona != -1 && !(persona & ADDR_NO_RANDOMIZE) && !getenv("REPLAY_NO_REEXEC")) {
		personality((unsigned long)persona | ADDR_NO_RANDOMIZE);
		setenv("REPLAY_NO_REEXEC", "1", 1);
		execv("/proc/self/exe", argv);
	}
	const char *path = NULL, *shaders = ".", *ppm = NULL;
	uint64_t loops = 1, frame = 0, texture_limit = 0;
	bool only_frame = false, ok = true;
	for (int i = 1; ok && i < argc; i++) {
		if (!strcmp(argv[i], "--shaders") && i + 1 < argc) shaders = argv[++i];
		else if (!strcmp(argv[i], "--shader-cache") && i + 1 < argc) rt_config.shader_cache_dir = argv[++i];
		else if (!strcmp(argv[i], "--ppm") && i + 1 < argc) ppm = argv[++i];
		else if (!strcmp(argv[i], "--ppm-frame") && i + 1 < argc) ok = parse_number(argv[++i], 0, UINT64_MAX, &frame), only_frame = true;
		else if (!strcmp(argv[i], "--loops") && i + 1 < argc) ok = parse_number(argv[++i], 1, INT_MAX, &loops);
		else if (!strcmp(argv[i], "--texture-limit") && i + 1 < argc) ok = parse_number(argv[++i], 0, INT_MAX, &texture_limit);
		else if (argv[i][0] != '-' && !path) path = argv[i];
		else ok = false;
	}
	// --ppm-frame chooses which picture --ppm saves, so it means nothing alone.
	if (!ok || !path || (only_frame && !ppm)) {
		fprintf(stderr, "usage: replay TRACE [--shaders DIR] [--shader-cache DIR] [--ppm PREFIX [--ppm-frame N]] [--loops N] [--texture-limit N]\n");
		return 2;
	}
	rt_config.texture_limit = (int)texture_limit;
	struct sigaction action = {.sa_sigaction = on_fault, .sa_flags = SA_SIGINFO};
	sigaction(SIGSEGV, &action, NULL);
	sigaction(SIGBUS, &action, NULL);
	FILE *file = fopen(path, "rbe");
	if (!file) rt_die("cannot read %s", path);
	if (!gpu_start(shaders)) rt_die("the renderer cannot start");
	static Queue queue;
	for (int loop = 0; loop < (int)loops; loop++) {
		double start = now_ms();
		uint64_t saved = pass(file, path, loop == 0 ? ppm : NULL, only_frame, frame, &queue, loop > 0);
		if (loop == 0 && only_frame && !saved) rt_die("%s has no frame %llu", path, (unsigned long long)frame);
		if (loops > 1) printf("LOOP %d %.1f ms\n", loop, now_ms() - start);
	}
	gpu_stop();
	return 0;
}
