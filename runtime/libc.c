// C library imports. The game was linked against the SDK's musl; functions whose arguments have the same
// layout in the host C library are bound to the host's implementation directly. Functions that take paths,
// or sockets are not here: paths are translated in fs.c, sockets are absent until they are translated.
#define _GNU_SOURCE
#include "rt.h"
#include "sync.h"
#include <arpa/inet.h>
#include <ctype.h>
#include <dirent.h>
#include <locale.h>
#include <malloc.h>
#include <math.h>
#include <pthread.h>
#include <sched.h>
#include <setjmp.h>
#include <stdarg.h>
#include <stdio.h>
#include <sys/mman.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <unistd.h>

RtConfig rt_config;

void rt_trace(const char *fmt, ...) {
	va_list ap;
	va_start(ap, fmt);
	flockfile(stdout);
	fputs("TRACE ", stdout);
	vfprintf(stdout, fmt, ap);
	fputc('\n', stdout);
	fflush(stdout);
	funlockfile(stdout);
	va_end(ap);
}

void rt_die(const char *fmt, ...) {
	va_list ap;
	va_start(ap, fmt);
	fflush(stdout);
	fprintf(stderr, "runtime: ");
	vfprintf(stderr, fmt, ap);
	fprintf(stderr, "\n");
	va_end(ap);
	abort();
}

// --- nn::diag ---

static _Noreturn void abort_with(const char *condition, const char *function, const char *file, int line,
								 const uint32_t *result, const char *fmt, va_list ap) {
	fflush(stdout);
	fprintf(stderr, "GAME_ABORT condition=%s function=%s file=%s line=%d", condition, function, file, line);
	if (result != NULL) fprintf(stderr, " result=0x%x", *result);
	if (fmt != NULL && fmt[0] != '\0') {
		fprintf(stderr, " message=");
		vfprintf(stderr, fmt, ap);
	}
	fprintf(stderr, "\n");
	abort();
}

static _Noreturn void diag_abort_format(const char *condition, const char *function, const char *file, int line,
										const char *fmt, ...) {
	va_list ap;
	va_start(ap, fmt);
	abort_with(condition, function, file, line, NULL, fmt, ap);
}

static _Noreturn void diag_abort(const char *condition, const char *function, const char *file, int line) {
	diag_abort_format(condition, function, file, line, "");
}

static _Noreturn void diag_abort_result(const char *condition, const char *function, const char *file, int line,
										const uint32_t *result, const char *fmt, ...) {
	va_list ap;
	va_start(ap, fmt);
	abort_with(condition, function, file, line, result, fmt, ap);
}

static bool is_debugger_attached(void) {
	return false;
}

// --- nn::Result accessors ---

static int result_get_module(uint32_t result) {
	return (int)(result & 0x1ff);
}

static int result_get_description(uint32_t result) {
	return (int)(result >> 9 & 0x1fff);
}

static bool result_is_success(uint32_t result) {
	return result == 0;
}

static bool result_is_failure(uint32_t result) {
	return result != 0;
}

// --- pthread mutex ---
// The game's pthread_mutex_t is musl's 40-byte one, the host's is 48 bytes: the host functions would write
// past the game's storage. The lock lives in the first word instead; all-zero storage is an unlocked mutex,
// as with musl's static initializer.

static int mutex_init(_Atomic uint32_t *mutex, const void *attributes) {
	if (attributes != NULL) rt_die("pthread_mutex_init with attributes is not supported");
	*mutex = 0;
	return 0;
}

static int mutex_destroy(_Atomic uint32_t *mutex) {
	(void)mutex;
	return 0;
}

static int mutex_lock(_Atomic uint32_t *mutex) {
	cs_enter(mutex);
	return 0;
}

static int mutex_unlock(_Atomic uint32_t *mutex) {
	cs_leave(mutex);
	return 0;
}

#define F(name, function) {name, (void *)(uintptr_t)(function)}
#define H(function) F(#function, function)
static const RtImport libc_entries[] = {
	// string.h
	H(memchr), H(memcmp), H(memcpy), H(memmove), H(memset), H(strcasecmp), H(strcat), H(strchr), H(strcmp),
	H(strcpy), H(strcspn), H(strdup), H(strerror), H(strlen), H(strncasecmp), H(strncat), H(strncmp), H(strncpy),
	H(strnlen), H(strpbrk), H(strrchr), H(strspn), H(strstr), H(strtok),
	// stdlib.h
	H(abort), H(atexit), H(atof), H(atoi), H(div), H(exit), H(getenv), H(qsort), H(rand), H(strtod), H(strtof),
	H(strtol), H(strtoll), H(strtoul), H(strtoull),
	// ctype.h, locale.h
	H(isalnum), H(isalpha), H(isprint), H(ispunct), H(isspace), H(tolower), H(toupper), H(setlocale),
	// stdio.h; a FILE is the host's, from the standard streams or from fopen in fs.c
	H(fflush), H(fprintf), H(fputc), H(fputs), H(fwrite), H(printf), H(putc), H(putchar), H(snprintf), H(sprintf),
	H(sscanf), H(vfprintf), H(vprintf), H(vsnprintf), H(vsprintf),
	H(fclose), H(fgets), H(fread), H(fseek), H(fseeko), H(ftell), H(ftello),
	// descriptors and directory streams, likewise the host's: 0-2, or from open and opendir in fs.c
	H(close), H(fstat), H(read), H(write), H(readdir), H(closedir),
	F("stdin", &stdin), F("stdout", &stdout), F("stderr", &stderr),
	// math.h
	H(acosf), H(asinf), H(atan2), H(atan2f), H(atanf), H(cbrtf), H(cos), H(cosf), H(exp2), H(exp2f), H(expf),
	H(fmodf), H(frexp), H(ldexp), H(ldexpf), H(log), H(log10), H(log10f), H(log2), H(log2f), H(logf), H(lroundf),
	H(modff), H(pow), H(powf), H(sin), H(sinf), H(sqrtf), H(tanf),
	// time.h, sys/time.h
	H(clock_gettime), H(gettimeofday), H(gmtime), H(gmtime_r), H(localtime), H(localtime_r), H(mktime),
	H(strftime), H(time),
	// misc
	H(__errno_location), H(getentropy), H(getpid), H(htons), H(ntohl), H(ntohs), H(sched_yield), H(usleep),
	// musl's setjmp does not save the signal mask; the host's plain setjmp would, with a system call.
	F("setjmp", _setjmp), H(longjmp),
	F("pthread_mutex_init", mutex_init), F("pthread_mutex_destroy", mutex_destroy),
	F("pthread_mutex_lock", mutex_lock), F("pthread_mutex_unlock", mutex_unlock),
	F("_ZN2nn4diag6detail9AbortImplEPKcS3_S3_i", diag_abort),
	F("_ZN2nn4diag6detail9AbortImplEPKcS3_S3_iPKNS_6ResultES3_z", diag_abort_result),
	F("nndetailDiagAbortFormatImpl", diag_abort_format),
	F("_ZN2nn4diag18IsDebuggerAttachedEv", is_debugger_attached),
	F("nnResultGetModule", result_get_module), F("nnResultGetDescription", result_get_description),
	F("nnResultIsSuccess", result_is_success), F("nnResultIsFailure", result_is_failure),
};
const RtImportTable rt_libc_imports = {libc_entries, sizeof libc_entries / sizeof libc_entries[0]};

// A debugging aid: where the process's resident memory is, by mapping (the device's kernel has no smaps).
// Lines for mappings with at least `least_kb` resident, and a total.
void rt_memory_report(const char *why, size_t least_kb) {
	FILE *maps = fopen("/proc/self/maps", "re");
	if (!maps) return;
	static unsigned char vec[1 << 16]; // 256 MiB of pages at a time
	char line[512];
	size_t total = 0;
	while (fgets(line, sizeof line, maps)) {
		unsigned long low, high;
		char perms[8], name[256] = "";
		if (sscanf(line, "%lx-%lx %7s %*s %*s %*s %255[^\n]", &low, &high, perms, name) < 3 || perms[0] != 'r') continue;
		size_t resident = 0;
		for (unsigned long at = low; at < high;) {
			size_t pages = (high - at) / 4096;
			if (pages > sizeof vec) pages = sizeof vec;
			if (mincore((void *)at, pages * 4096, vec) != 0) break;
			for (size_t i = 0; i < pages; i++) resident += vec[i] & 1;
			at += pages * 4096;
		}
		total += resident * 4;
		if (resident * 4 >= least_kb) printf("MEMORY %s %lx-%lx %s size=%luk resident=%zuk %s\n", why, low, high, perms, (high - low) / 1024, resident * 4, name);
	}
	fclose(maps);
	rt_large_report(why);
	struct mallinfo2 info = mallinfo2();
	printf("MEMORY %s malloc used=%zuk free=%zuk mapped=%zuk\n", why, info.uordblks / 1024, info.fordblks / 1024, info.hblkhd / 1024);
	printf("MEMORY %s total resident=%zuk\n", why, total);
	fflush(stdout);
}

static void *memory_reporter(void *arg) {
	unsigned seconds = (unsigned)(uintptr_t)arg;
	for (;;) {
		sleep(seconds);
		rt_memory_report("timer", 8192);
	}
	return NULL;
}

// D2R_MEMREPORT_S=<n>: a memory report every n seconds, from a thread of its own (a debugging aid).
void rt_memory_report_start(void) {
	const char *every = getenv("D2R_MEMREPORT_S");
	pthread_t thread;
	if (every && atoi(every) > 0 && pthread_create(&thread, NULL, memory_reporter, (void *)(uintptr_t)atoi(every)) == 0) pthread_detach(thread);
}
