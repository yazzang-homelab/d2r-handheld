// nn::fs on host directories. Each mount name ("rom:/data/x") maps to one directory of the host file system:
// the ROM to the extracted RomFS (read-only), save data and temporary storage to directories given on the
// loader's command line. Handles are pointers to the structures below, as opaque to the game as the SDK's.
// Result values are the SDK's own (module 2); a host error with no SDK counterpart stops the process, which
// is what the SDK does with a result the called function does not document.
#define _GNU_SOURCE
#include "rt.h"
#include "sync.h"
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <ftw.h>
#include <limits.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define FS_RESULT(description) (((uint32_t)(description) << 9) | 2u)
enum {
	RESULT_PATH_NOT_FOUND = FS_RESULT(1),
	RESULT_PATH_ALREADY_EXISTS = FS_RESULT(2),
	RESULT_DIRECTORY_NOT_EMPTY = FS_RESULT(8),
	RESULT_USABLE_SPACE_NOT_ENOUGH = FS_RESULT(30),
	RESULT_MOUNT_NAME_ALREADY_EXISTS = FS_RESULT(60),
	RESULT_OUT_OF_RANGE = FS_RESULT(3005),
	RESULT_INVALID_PATH_FORMAT = FS_RESULT(6000),
	RESULT_INVALID_CHARACTER = FS_RESULT(6001),
	RESULT_TOO_LONG_PATH = FS_RESULT(6003),
	RESULT_DIRECTORY_UNOBTAINABLE = FS_RESULT(6006),
	RESULT_INVALID_OFFSET = FS_RESULT(6061),
	RESULT_INVALID_SIZE = FS_RESULT(6062),
	RESULT_NULLPTR_ARGUMENT = FS_RESULT(6063),
	RESULT_INVALID_MOUNT_NAME = FS_RESULT(6065),
	RESULT_INVALID_OPEN_MODE = FS_RESULT(6072),
	RESULT_FILE_EXTENSION_WITHOUT_ALLOW_APPEND = FS_RESULT(6201),
	RESULT_READ_NOT_PERMITTED = FS_RESULT(6202),
	RESULT_WRITE_NOT_PERMITTED = FS_RESULT(6203),
	RESULT_UNSUPPORTED_WRITE_FOR_ROM = FS_RESULT(6364),
	RESULT_NOT_MOUNTED = FS_RESULT(6905),
};

enum { OPEN_READ = 1, OPEN_WRITE = 2, OPEN_ALLOW_APPEND = 4 };
enum { LIST_DIRECTORIES = 1, LIST_FILES = 2 };
enum { ENTRY_DIRECTORY = 0, ENTRY_FILE = 1 };
enum { WRITE_OPTION_FLUSH = 1 };
enum { MOUNT_NAME_MAX = 15, ENTRY_NAME_MAX = 768, MOUNT_COUNT = 8 };

typedef struct {
	char name[ENTRY_NAME_MAX + 1];
	uint8_t attributes;
	uint8_t pad0[2];
	int8_t type;
	uint8_t pad1[3];
	int64_t size;
} DirectoryEntry;
_Static_assert(sizeof(DirectoryEntry) == 0x310 && offsetof(DirectoryEntry, type) == 0x304 &&
				   offsetof(DirectoryEntry, size) == 0x308,
			   "DirectoryEntry layout");

typedef struct {
	char name[MOUNT_NAME_MAX + 1]; // empty: slot is free
	size_t name_len;
	const char *dir;
	size_t dir_len;
	bool read_only;
} Mount;

typedef struct {
	int fd;
	int mode;
	bool check_holes;
	bool is_data;
	uint8_t chunk;
	uint16_t archive;
	char *debug_path;
} File;

static _Atomic uint32_t fs_cur_frame;

void rt_fs_note_frame(uint64_t frame) {
	atomic_store_explicit(&fs_cur_frame, (uint32_t)frame, memory_order_relaxed);
}

enum { FS_DATA_TRACE_MAX = 65536 };

typedef struct {
	uint64_t t_start_us;
	uint64_t offset;
	uint32_t size;
	uint32_t dt_us;
	uint32_t frame;
	uint16_t archive;
	uint8_t chunk;
	uint8_t tid_hash;
} FsDataTraceRec;
_Static_assert(sizeof(FsDataTraceRec) == 32, "FsDataTraceRec size");

static _Atomic int data_trace_state; // 0=uninit, 1=off, 2=on
static pthread_once_t data_trace_once = PTHREAD_ONCE_INIT;
static FsDataTraceRec *data_trace_buf;
static _Atomic uint32_t data_trace_count;
static _Atomic int data_trace_flushed;
static char data_trace_path[512];

static void fs_write_all_safe(int fd, const void *buf, size_t len) {
	const uint8_t *p = (const uint8_t *)buf;
	while (len > 0) {
		ssize_t w = write(fd, p, len);
		if (w < 0 && errno == EINTR) continue;
		if (w <= 0) break;
		p += (size_t)w;
		len -= (size_t)w;
	}
}

static void fs_data_trace_flush(void) {
	if (!data_trace_buf || !data_trace_path[0]) return;
	if (atomic_exchange_explicit(&data_trace_flushed, 1, memory_order_acq_rel) != 0) return;
	uint32_t total = atomic_load_explicit(&data_trace_count, memory_order_acquire);
	uint32_t count = total <= FS_DATA_TRACE_MAX ? total : FS_DATA_TRACE_MAX;
	uint32_t dropped = total > FS_DATA_TRACE_MAX ? (total - FS_DATA_TRACE_MAX) : 0;
	int fd = open(data_trace_path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
	if (fd < 0) return;
	uint8_t hdr[16];
	memcpy(hdr, "D2DT0001", 8);
	memcpy(hdr + 8, &count, 4);
	memcpy(hdr + 12, &dropped, 4);
	fs_write_all_safe(fd, hdr, sizeof hdr);
	if (count > 0) fs_write_all_safe(fd, data_trace_buf, (size_t)count * sizeof(FsDataTraceRec));
	close(fd);
}

static void fs_data_trace_sig(int sig) {
	fs_data_trace_flush();
	raise(sig);
}

static void fs_data_trace_init_once(void) {
	const char *p = getenv("D2R_DATA_TRACE");
	if (!p || !p[0]) {
		atomic_store_explicit(&data_trace_state, 1, memory_order_release);
		return;
	}
	size_t plen = strlen(p);
	if (plen >= sizeof data_trace_path) {
		atomic_store_explicit(&data_trace_state, 1, memory_order_release);
		return;
	}
	size_t bytes = (size_t)FS_DATA_TRACE_MAX * sizeof(FsDataTraceRec);
	void *buf = mmap(NULL, bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (buf == MAP_FAILED) {
		atomic_store_explicit(&data_trace_state, 1, memory_order_release);
		return;
	}
	memset(buf, 0, bytes);
	memcpy(data_trace_path, p, plen + 1);
	data_trace_buf = (FsDataTraceRec *)buf;
	atexit(fs_data_trace_flush);
	struct sigaction sa;
	memset(&sa, 0, sizeof sa);
	sa.sa_handler = fs_data_trace_sig;
	sa.sa_flags = SA_RESETHAND;
	sigaction(SIGTERM, &sa, NULL);
	sigaction(SIGINT, &sa, NULL);
	atomic_store_explicit(&data_trace_state, 2, memory_order_release);
}

static inline bool fs_data_trace_enabled(void) {
	int st = atomic_load_explicit(&data_trace_state, memory_order_relaxed);
	if (__builtin_expect(st == 0, 0)) {
		pthread_once(&data_trace_once, fs_data_trace_init_once);
		st = atomic_load_explicit(&data_trace_state, memory_order_acquire);
	}
	return st == 2;
}

static int fs_load_prof_mode = -1;
static struct {
	_Atomic uint64_t opens, open_us;
	_Atomic uint64_t reads, read_bytes, read_us;
	_Atomic uint64_t data_reads, data_bytes, data_us;
} fs_prof;

static bool fs_load_prof_enabled(void) {
	if (fs_load_prof_mode < 0) {
		const char *e = getenv("D2R_LOAD_PROFILE");
		fs_load_prof_mode = (e && e[0] && atoi(e) != 0) ? 1 : 0;
	}
	return fs_load_prof_mode != 0;
}

static uint64_t fs_now_us(void) {
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000000ull + (uint64_t)ts.tv_nsec / 1000ull;
}

void rt_fs_profile_snapshot(uint64_t *opens, uint64_t *open_us, uint64_t *reads, uint64_t *read_bytes,
							uint64_t *read_us, uint64_t *data_reads, uint64_t *data_bytes, uint64_t *data_us) {
	if (opens) *opens = atomic_load_explicit(&fs_prof.opens, memory_order_relaxed);
	if (open_us) *open_us = atomic_load_explicit(&fs_prof.open_us, memory_order_relaxed);
	if (reads) *reads = atomic_load_explicit(&fs_prof.reads, memory_order_relaxed);
	if (read_bytes) *read_bytes = atomic_load_explicit(&fs_prof.read_bytes, memory_order_relaxed);
	if (read_us) *read_us = atomic_load_explicit(&fs_prof.read_us, memory_order_relaxed);
	if (data_reads) *data_reads = atomic_load_explicit(&fs_prof.data_reads, memory_order_relaxed);
	if (data_bytes) *data_bytes = atomic_load_explicit(&fs_prof.data_bytes, memory_order_relaxed);
	if (data_us) *data_us = atomic_load_explicit(&fs_prof.data_us, memory_order_relaxed);
}

static int fs_check_holes_mode = -1;
static _Atomic uint64_t fs_hole_reads;

static void fs_hole_report_exit(void) {
	uint64_t n = atomic_load(&fs_hole_reads);
	fprintf(stderr, "FS_HOLE_AUDIT total_hole_reads=%llu\n", (unsigned long long)n);
}

static bool fs_check_holes_enabled(void) {
	if (fs_check_holes_mode < 0) {
		const char *e = getenv("D2R_CHECK_HOLES");
		fs_check_holes_mode = (e && e[0] == '1' && e[1] == '\0') ? 1 : 0;
		if (fs_check_holes_mode) atexit(fs_hole_report_exit);
	}
	return fs_check_holes_mode != 0;
}

static void fs_audit_hole_read(const File *f, int64_t offset, size_t len) {
#if defined(SEEK_DATA) && defined(SEEK_HOLE)
	if (!len) return;
	off_t d = lseek(f->fd, (off_t)offset, SEEK_DATA);
	off_t h = (d == (off_t)offset) ? lseek(f->fd, (off_t)offset, SEEK_HOLE) : d;
	bool hit_hole = (d == (off_t)-1 && errno == ENXIO) || (d != (off_t)-1 && d != (off_t)offset) ||
					(h != (off_t)-1 && h < (off_t)(offset + (int64_t)len));
	if (hit_hole) {
		uint64_t n = atomic_fetch_add(&fs_hole_reads, 1) + 1;
		if (n <= 64) {
			fprintf(stderr, "HOLE_READ #%llu path=%s off=0x%llx len=%zu data=0x%llx hole=0x%llx\n",
					(unsigned long long)n, f->debug_path ? f->debug_path : "?",
					(unsigned long long)offset, len,
					(unsigned long long)(d < 0 ? 0 : d), (unsigned long long)(h < 0 ? 0 : h));
		}
	}
#else
	(void)f, (void)offset, (void)len;
#endif
}

typedef struct {
	DIR *dir;
	DIR *fallback_dir;
	bool in_fallback;
	int mode;
} Directory;

static Mount mounts[MOUNT_COUNT];
static _Atomic uint32_t mounts_cs;
static _Atomic uint32_t mounts_seq; // seqlock: odd while mounts[] is being modified
static _Atomic int rom_mount_slot = -1;
static const char *overlay_dir;
static size_t overlay_dir_len;

static uint32_t host_error(const char *operation, const char *path) {
	switch (errno) {
	case ENOENT:
	case ENOTDIR: return RESULT_PATH_NOT_FOUND;
	case EEXIST: return RESULT_PATH_ALREADY_EXISTS;
	case ENOTEMPTY: return RESULT_DIRECTORY_NOT_EMPTY;
	case ENOSPC:
	case EDQUOT: return RESULT_USABLE_SPACE_NOT_ENOUGH;
	case ENAMETOOLONG: return RESULT_TOO_LONG_PATH;
	}
	rt_die("nn::fs::%s %s: %s", operation, path, strerror(errno));
}

static uint32_t traced(const char *operation, const char *path, uint32_t result) {
	if (rt_config.trace) rt_trace("fs %s %s -> 0x%x", operation, path != NULL ? path : "(null)", result);
	return result;
}

// --- mounts and paths ---

static Mount *find_mount(const char *name, size_t length) {
	for (int i = 0; i < MOUNT_COUNT; i++)
		if (mounts[i].name_len == length && memcmp(mounts[i].name, name, length) == 0) return &mounts[i];
	return NULL;
}

static const char *lookup_mount(const char *name, size_t length, size_t *dir_len, bool *read_only) {
	// Lock-free seqlock fast path (checks the immutable ROM mount first).
	uint32_t seq = atomic_load_explicit(&mounts_seq, memory_order_acquire);
	if ((seq & 1u) == 0) {
		const char *dir = NULL;
		size_t dlen = 0;
		bool ro = false;
		int rs = atomic_load_explicit(&rom_mount_slot, memory_order_relaxed);
		if (rs >= 0 && rs < MOUNT_COUNT && mounts[rs].name_len == length && memcmp(mounts[rs].name, name, length) == 0) {
			dir = mounts[rs].dir;
			dlen = mounts[rs].dir_len;
			ro = mounts[rs].read_only;
		} else {
			for (int i = 0; i < MOUNT_COUNT; i++) {
				if (mounts[i].name_len == length && memcmp(mounts[i].name, name, length) == 0) {
					dir = mounts[i].dir;
					dlen = mounts[i].dir_len;
					ro = mounts[i].read_only;
					break;
				}
			}
		}
		atomic_thread_fence(memory_order_acquire);
		if (atomic_load_explicit(&mounts_seq, memory_order_relaxed) == seq) {
			*dir_len = dlen;
			*read_only = ro;
			return dir;
		}
	}
	cs_enter(&mounts_cs);
	Mount *m = find_mount(name, length);
	const char *dir = m != NULL ? m->dir : NULL;
	if (m != NULL) {
		*dir_len = m->dir_len;
		*read_only = m->read_only;
	}
	cs_leave(&mounts_cs);
	return dir;
}

static uint32_t mount(const char *name, const char *dir, bool read_only, bool create, const char *what,
					  const char *option) {
	if (name == NULL) return RESULT_NULLPTR_ARGUMENT;
	size_t length = strlen(name);
	if (length == 0 || length > MOUNT_NAME_MAX || strchr(name, ':') != NULL || strchr(name, '/') != NULL)
		return RESULT_INVALID_MOUNT_NAME;
	if (dir == NULL) rt_die("the game mounts its %s as \"%s:\": pass %s <directory> to the loader", what, name, option);
	struct stat st;
	if (create && mkdir(dir, 0777) != 0 && errno != EEXIST) rt_die("%s %s: %s", option, dir, strerror(errno));
	if (stat(dir, &st) != 0 || !S_ISDIR(st.st_mode)) rt_die("%s %s: not a directory", option, dir);
	uint32_t result = 0;
	cs_enter(&mounts_cs);
	Mount *slot = find_mount("", 0);
	if (find_mount(name, length) != NULL) {
		result = RESULT_MOUNT_NAME_ALREADY_EXISTS;
	} else if (slot == NULL) {
		rt_die("more than %d mounted file systems", MOUNT_COUNT);
	} else {
		uint32_t seq = atomic_load_explicit(&mounts_seq, memory_order_relaxed);
		atomic_store_explicit(&mounts_seq, seq + 1, memory_order_release);
		atomic_thread_fence(memory_order_acq_rel);
		memcpy(slot->name, name, length + 1);
		slot->name_len = length;
		slot->dir = dir;
		slot->dir_len = strlen(dir);
		slot->read_only = read_only;
		if (read_only) atomic_store_explicit(&rom_mount_slot, (int)(slot - mounts), memory_order_relaxed);
		atomic_store_explicit(&mounts_seq, seq + 2, memory_order_release);
	}
	cs_leave(&mounts_cs);
	return traced("Mount", name, result);
}

// The ROM needs no cache here: files are read straight from the host file system.
static uint32_t query_mount_rom_cache_size(size_t *size) {
	*size = 0;
	return 0;
}

static uint32_t mount_rom(const char *name, void *cache, size_t cache_size) {
	(void)cache, (void)cache_size;
	overlay_dir = NULL;
	overlay_dir_len = 0;
	const char *ov = getenv("D2R_OVERLAY_DIR");
	if (ov != NULL && ov[0] != '\0') {
		struct stat st;
		if (stat(ov, &st) == 0 && S_ISDIR(st.st_mode)) {
			overlay_dir = ov;
			overlay_dir_len = strlen(ov);
			while (overlay_dir_len > 1 && overlay_dir[overlay_dir_len - 1] == '/') overlay_dir_len--;
		}
	}
	return mount(name, rt_config.rom_dir, true, false, "ROM file system", "--rom");
}

// On the console temporary storage starts out empty on every launch. The directory is left as it is here,
// because deleting the contents of a directory named on a command line is not something to do implicitly.
static uint32_t mount_temporary_storage(const char *name) {
	return mount(name, rt_config.temp_dir, false, true, "temporary storage", "--temp");
}

// One save directory serves every account: the runtime has a single user.
static uint32_t ensure_save_data(const void *user) {
	(void)user;
	if (rt_config.save_dir == NULL) rt_die("the game creates its save data: pass --save <directory> to the loader");
	if (mkdir(rt_config.save_dir, 0777) != 0 && errno != EEXIST)
		rt_die("--save %s: %s", rt_config.save_dir, strerror(errno));
	return 0;
}

static uint32_t mount_save_data(const char *name, const void *user) {
	(void)user;
	return mount(name, rt_config.save_dir, false, true, "save data", "--save");
}

static void unmount(const char *name) {
	cs_enter(&mounts_cs);
	Mount *m = name != NULL && name[0] != '\0' ? find_mount(name, strlen(name)) : NULL;
	if (m != NULL) {
		uint32_t seq = atomic_load_explicit(&mounts_seq, memory_order_relaxed);
		atomic_store_explicit(&mounts_seq, seq + 1, memory_order_release);
		atomic_thread_fence(memory_order_acq_rel);
		m->name[0] = '\0';
		m->name_len = 0;
		m->dir = NULL;
		m->dir_len = 0;
		if (atomic_load_explicit(&rom_mount_slot, memory_order_relaxed) == (int)(m - mounts))
			atomic_store_explicit(&rom_mount_slot, -1, memory_order_relaxed);
		atomic_store_explicit(&mounts_seq, seq + 2, memory_order_release);
	}
	cs_leave(&mounts_cs);
	traced("Unmount", name, m != NULL ? 0 : RESULT_NOT_MOUNTED);
}

// "name:/a/./b/../c" -> "<mount directory>/a/c". The part after the colon must be absolute, "." and ".."
// are resolved lexically and may not climb above the mount's root.
static uint32_t resolve_ex(const char *path, char host[PATH_MAX], bool *read_only, size_t *root_len) {
	if (path == NULL) return RESULT_NULLPTR_ARGUMENT;
	const char *colon = path;
	while (*colon != '\0' && *colon != ':' && *colon != '/' && colon - path <= MOUNT_NAME_MAX) colon++;
	if (*colon != ':' || colon == path || colon - path > MOUNT_NAME_MAX) return RESULT_INVALID_MOUNT_NAME;
	size_t root = 0;
	const char *dir = lookup_mount(path, (size_t)(colon - path), &root, read_only);
	if (dir == NULL) return RESULT_NOT_MOUNTED;

	const char *p = colon + 1;
	if (*p != '/') return RESULT_INVALID_PATH_FORMAT;
	size_t plen = strlen(p);
	if (plen > ENTRY_NAME_MAX) return RESULT_TOO_LONG_PATH;
	size_t length = root;
	if (root + plen + 2 > PATH_MAX) return RESULT_TOO_LONG_PATH;
	memcpy(host, dir, root);
	while (*p != '\0') {
		while (*p == '/') p++;
		const char *start = p;
		while (*p != '\0' && *p != '/') {
			unsigned char c = (unsigned char)*p;
			if (c == ':' || c == '*' || c == '?' || c == '<' || c == '>' || c == '|' || c == '\\')
				return RESULT_INVALID_CHARACTER;
			p++;
		}
		size_t n = (size_t)(p - start);
		if (n == 2 && start[0] == '.' && start[1] == '.') {
			if (length == root) return RESULT_DIRECTORY_UNOBTAINABLE;
			while (host[--length] != '/') {}
		} else if (n != 0 && !(n == 1 && start[0] == '.')) {
			host[length++] = '/';
			memcpy(host + length, start, n);
			length += n;
		}
	}
	host[length] = '\0';
	if (root_len != NULL) *root_len = root;
	return 0;
}

static uint32_t resolve(const char *path, char host[PATH_MAX], bool *read_only) {
	return resolve_ex(path, host, read_only, NULL);
}

static bool overlay_path_for(const char *rom_host, size_t root, char out[PATH_MAX]) {
	if (overlay_dir == NULL) return false;
	const char *rel = rom_host + root;
	if (overlay_dir_len == 1 && overlay_dir[0] == '/' && rel[0] == '/') rel++;
	size_t rel_len = strlen(rel);
	if (overlay_dir_len + rel_len >= PATH_MAX) return false;
	memcpy(out, overlay_dir, overlay_dir_len);
	memcpy(out + overlay_dir_len, rel, rel_len + 1);
	return true;
}

static uint32_t resolve_with_overlay(const char *path, char host[PATH_MAX], bool *read_only) {
	size_t root = 0;
	uint32_t result = resolve_ex(path, host, read_only, &root);
	if (result == 0 && *read_only && overlay_dir != NULL) {
		char cand[PATH_MAX];
		struct stat st;
		if (overlay_path_for(host, root, cand) && stat(cand, &st) == 0)
			memcpy(host, cand, strlen(cand) + 1);
	}
	return result;
}

// --- entries ---

static uint32_t get_entry_type(int32_t *type, const char *path) {
	char host[PATH_MAX];
	bool read_only;
	struct stat st;
	uint32_t result = resolve_with_overlay(path, host, &read_only);
	if (result == 0 && stat(host, &st) != 0) result = host_error("GetEntryType", path);
	if (result == 0) *type = S_ISDIR(st.st_mode) ? ENTRY_DIRECTORY : ENTRY_FILE;
	return traced("GetEntryType", path, result);
}

static uint32_t create_file(const char *path, int64_t size) {
	char host[PATH_MAX];
	bool read_only;
	uint32_t result = resolve(path, host, &read_only);
	if (result == 0 && read_only) result = RESULT_UNSUPPORTED_WRITE_FOR_ROM;
	if (result == 0 && size < 0) result = RESULT_INVALID_SIZE;
	if (result == 0) {
		int fd = open(host, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0666);
		if (fd < 0) {
			result = host_error("CreateFile", path);
		} else {
			if (ftruncate(fd, size) != 0) {
				result = host_error("CreateFile", path);
				unlink(host);
			}
			close(fd);
		}
	}
	return traced("CreateFile", path, result);
}

static uint32_t delete_file(const char *path) {
	char host[PATH_MAX];
	bool read_only;
	uint32_t result = resolve(path, host, &read_only);
	if (result == 0 && read_only) result = RESULT_UNSUPPORTED_WRITE_FOR_ROM;
	// A directory is not a file to this call: the host reports EISDIR for it.
	if (result == 0 && unlink(host) != 0) result = errno == EISDIR ? RESULT_PATH_NOT_FOUND : host_error("DeleteFile", path);
	return traced("DeleteFile", path, result);
}

static uint32_t rename_file(const char *from, const char *to) {
	char host_from[PATH_MAX], host_to[PATH_MAX];
	bool from_read_only, to_read_only;
	struct stat st;
	uint32_t result = resolve(from, host_from, &from_read_only);
	if (result == 0) result = resolve(to, host_to, &to_read_only);
	if (result == 0 && (from_read_only || to_read_only)) result = RESULT_UNSUPPORTED_WRITE_FOR_ROM;
	if (result == 0 && stat(host_from, &st) != 0) result = host_error("RenameFile", from);
	if (result == 0 && S_ISDIR(st.st_mode)) result = RESULT_PATH_NOT_FOUND;
	// Unlike rename(2), the SDK refuses to replace an existing entry.
	if (result == 0 && lstat(host_to, &st) == 0) result = RESULT_PATH_ALREADY_EXISTS;
	if (result == 0 && rename(host_from, host_to) != 0) result = host_error("RenameFile", to);
	return traced("RenameFile", from, result);
}

static uint32_t create_directory(const char *path) {
	char host[PATH_MAX];
	bool read_only;
	uint32_t result = resolve(path, host, &read_only);
	if (result == 0 && read_only) result = RESULT_UNSUPPORTED_WRITE_FOR_ROM;
	if (result == 0 && mkdir(host, 0777) != 0) result = host_error("CreateDirectory", path);
	return traced("CreateDirectory", path, result);
}

static int remove_entry(const char *host, const struct stat *st, int type, struct FTW *ftw) {
	(void)st, (void)type, (void)ftw;
	return remove(host);
}

static uint32_t delete_directory_recursively(const char *path) {
	char host[PATH_MAX];
	bool read_only;
	struct stat st;
	uint32_t result = resolve(path, host, &read_only);
	if (result == 0 && read_only) result = RESULT_UNSUPPORTED_WRITE_FOR_ROM;
	if (result == 0 && stat(host, &st) != 0) result = host_error("DeleteDirectoryRecursively", path);
	if (result == 0 && !S_ISDIR(st.st_mode)) result = RESULT_PATH_NOT_FOUND;
	if (result == 0 && nftw(host, remove_entry, 16, FTW_DEPTH | FTW_PHYS) != 0)
		result = host_error("DeleteDirectoryRecursively", path);
	return traced("DeleteDirectoryRecursively", path, result);
}

// Save data on the console is journaled: writes become durable at Commit. The host equivalent of that point
// is flushing the file system the mount lives on.
static uint32_t commit(const char *name) {
	cs_enter(&mounts_cs);
	Mount *m = name != NULL && name[0] != '\0' ? find_mount(name, strlen(name)) : NULL;
	const char *dir = m != NULL ? m->dir : NULL;
	cs_leave(&mounts_cs);
	if (dir == NULL) return traced("Commit", name, RESULT_NOT_MOUNTED);
	int fd = open(dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	if (fd < 0 || syncfs(fd) != 0) rt_die("nn::fs::Commit %s: %s", name, strerror(errno));
	close(fd);
	return traced("Commit", name, 0);
}

// --- files ---

static uint32_t open_file(File **handle, const char *path, int mode) {
	char host[PATH_MAX];
	bool read_only;
	struct stat st;
	uint32_t result = resolve_with_overlay(path, host, &read_only);
	if (result == 0 && ((mode & (OPEN_READ | OPEN_WRITE)) == 0 || (mode & ~7) != 0)) result = RESULT_INVALID_OPEN_MODE;
	if (result == 0 && read_only && mode != OPEN_READ) result = RESULT_INVALID_OPEN_MODE;
	if (result == 0) {
		bool prof = fs_load_prof_enabled();
		uint64_t t0 = prof ? fs_now_us() : 0;
		int access = (mode & 3) == 3 ? O_RDWR : (mode & OPEN_WRITE) ? O_WRONLY : O_RDONLY;
		int fd = open(host, access | O_CLOEXEC);
		if (fd < 0) {
			result = errno == EISDIR ? RESULT_PATH_NOT_FOUND : host_error("OpenFile", path);
		} else if (fstat(fd, &st) != 0 || S_ISDIR(st.st_mode)) {
			close(fd);
			result = RESULT_PATH_NOT_FOUND;
		} else {
			File *f = malloc(sizeof *f);
			if (f == NULL) rt_die("out of memory opening %s", path);
			f->fd = fd;
			f->mode = mode;
			f->check_holes = false;
			f->is_data = false;
			f->chunk = 0;
			f->archive = 0;
			f->debug_path = NULL;
			size_t plen = strlen(host);
			bool ends_data = plen >= 5 && strcmp(host + plen - 5, ".data") == 0;
			if (ends_data) {
				f->is_data = true;
				const char *base = strrchr(host, '/');
				base = base ? base + 1 : host;
				unsigned ch = 0, ar = 0;
				if (sscanf(base, "%u-%u.data", &ch, &ar) == 2) {
					f->chunk = (uint8_t)ch;
					f->archive = (uint16_t)ar;
				}
			}
			if (read_only && fs_check_holes_enabled() && ends_data) {
				f->check_holes = true;
				f->debug_path = strdup(path);
			}
			*handle = f;
		}
		if (prof) {
			uint64_t dt = fs_now_us() - t0;
			atomic_fetch_add_explicit(&fs_prof.opens, 1, memory_order_relaxed);
			atomic_fetch_add_explicit(&fs_prof.open_us, dt, memory_order_relaxed);
		}
	}
	return traced("OpenFile", path, result);
}

static void close_file(File *f) {
	close(f->fd);
	free(f->debug_path);
	free(f);
}

static int get_file_open_mode(const File *f) {
	return f->mode;
}

static uint32_t get_file_size(int64_t *size, const File *f) {
	struct stat st;
	if (fstat(f->fd, &st) != 0) rt_die("nn::fs::GetFileSize: %s", strerror(errno));
	*size = st.st_size;
	return 0;
}

static uint32_t set_file_size(File *f, int64_t size) {
	if (!(f->mode & OPEN_WRITE)) return RESULT_WRITE_NOT_PERMITTED;
	if (size < 0) return RESULT_INVALID_SIZE;
	if (ftruncate(f->fd, size) != 0) return host_error("SetFileSize", "(open file)");
	return 0;
}

// Reads up to `size` bytes; fewer when the file ends first. An offset past the end is an error, the end
// itself is not.
static uint32_t read_file(size_t *read_size, File *f, int64_t offset, void *buffer, size_t size) {
	if (!(f->mode & OPEN_READ)) return RESULT_READ_NOT_PERMITTED;
	if (offset < 0) return RESULT_INVALID_OFFSET;
	bool prof = fs_load_prof_enabled();
	bool dtrace = f->is_data && fs_data_trace_enabled();
	uint64_t t0 = (prof || dtrace) ? fs_now_us() : 0;
	size_t done = 0;
	bool retried = false;
	while (done < size) {
		ssize_t n = pread(f->fd, (char *)buffer + done, size - done, offset + (off_t)done);
		if (n < 0 && errno == EINTR) continue;
		// The buffer is in a block that was write-protected for a moment (mem.c, cold blocks).
		if (n < 0 && errno == EFAULT && !retried && rt_cold_fault((uintptr_t)buffer + done, size - done)) {
			retried = true;
			continue;
		}
		if (n < 0) rt_die("nn::fs::ReadFile: %s", strerror(errno));
		if (n == 0) break;
		done += (size_t)n;
	}
	uint64_t t1 = (prof || dtrace) ? fs_now_us() : 0;
	if (prof) {
		uint64_t dt = t1 - t0;
		atomic_fetch_add_explicit(&fs_prof.reads, 1, memory_order_relaxed);
		atomic_fetch_add_explicit(&fs_prof.read_bytes, done, memory_order_relaxed);
		atomic_fetch_add_explicit(&fs_prof.read_us, dt, memory_order_relaxed);
		if (f->is_data) {
			atomic_fetch_add_explicit(&fs_prof.data_reads, 1, memory_order_relaxed);
			atomic_fetch_add_explicit(&fs_prof.data_bytes, done, memory_order_relaxed);
			atomic_fetch_add_explicit(&fs_prof.data_us, dt, memory_order_relaxed);
		}
	}
	if (dtrace && done > 0) {
		uint32_t idx = atomic_fetch_add_explicit(&data_trace_count, 1, memory_order_relaxed);
		if (idx < FS_DATA_TRACE_MAX) {
			uintptr_t tid = (uintptr_t)pthread_self();
			uint64_t dt64 = t1 >= t0 ? (t1 - t0) : 0;
			FsDataTraceRec rec = {
				.t_start_us = t0,
				.offset = (uint64_t)offset,
				.size = (uint32_t)done,
				.dt_us = dt64 > UINT32_MAX ? UINT32_MAX : (uint32_t)dt64,
				.frame = atomic_load_explicit(&fs_cur_frame, memory_order_relaxed),
				.archive = f->archive,
				.chunk = f->chunk,
				.tid_hash = (uint8_t)((tid >> 12) ^ (tid >> 4)),
			};
			data_trace_buf[idx] = rec;
		}
	}
	if (done == 0) {
		int64_t file_size;
		get_file_size(&file_size, f);
		if (offset > file_size) return RESULT_OUT_OF_RANGE;
	}
	if (f->check_holes && done > 0) fs_audit_hole_read(f, offset, done);
	*read_size = done;
	return 0;
}

// Data written is in the host's page cache as soon as write returns, which is as far as the SDK's flush
// takes it; durability is Commit's job.
static uint32_t flush_file(File *f) {
	(void)f;
	return 0;
}

static uint32_t write_file(File *f, int64_t offset, const void *buffer, size_t size, const int32_t *option) {
	(void)option; // WRITE_OPTION_FLUSH: see flush_file
	if (!(f->mode & OPEN_WRITE)) return RESULT_WRITE_NOT_PERMITTED;
	if (offset < 0) return RESULT_INVALID_OFFSET;
	if (!(f->mode & OPEN_ALLOW_APPEND)) {
		int64_t file_size;
		get_file_size(&file_size, f);
		if (offset > file_size || size > (uint64_t)(file_size - offset)) return RESULT_FILE_EXTENSION_WITHOUT_ALLOW_APPEND;
	}
	size_t done = 0;
	while (done < size) {
		ssize_t n = pwrite(f->fd, (const char *)buffer + done, size - done, offset + (off_t)done);
		if (n < 0 && errno == EINTR) continue;
		if (n < 0) return host_error("WriteFile", "(open file)");
		done += (size_t)n;
	}
	return 0;
}

// --- directories ---

static uint32_t open_directory(Directory **handle, const char *path, int mode) {
	char host[PATH_MAX];
	bool read_only;
	size_t root = 0;
	uint32_t result = resolve_ex(path, host, &read_only, &root);
	if (result == 0 && ((mode & (LIST_DIRECTORIES | LIST_FILES)) == 0 || (mode & ~3) != 0))
		result = RESULT_INVALID_OPEN_MODE;
	if (result == 0) {
		DIR *primary = NULL;
		DIR *fallback = NULL;
		if (read_only && overlay_dir != NULL) {
			char ov_host[PATH_MAX];
			DIR *ov_dir = overlay_path_for(host, root, ov_host) ? opendir(ov_host) : NULL;
			DIR *rom_dir = opendir(host);
			if (ov_dir != NULL) {
				primary = ov_dir;
				fallback = rom_dir;
			} else {
				primary = rom_dir;
			}
		} else {
			primary = opendir(host);
		}
		if (primary == NULL) {
			result = host_error("OpenDirectory", path);
		} else {
			Directory *d = malloc(sizeof *d);
			if (d == NULL) rt_die("out of memory opening %s", path);
			d->dir = primary;
			d->fallback_dir = fallback;
			d->in_fallback = false;
			d->mode = mode;
			*handle = d;
		}
	}
	return traced("OpenDirectory", path, result);
}

// Fills up to `capacity` entries and continues where the previous call stopped; zero entries means the end.
static uint32_t read_directory(int64_t *count, DirectoryEntry *entries, Directory *d, int64_t capacity) {
	int64_t n = 0;
	while (n < capacity) {
		DIR *cur = d->in_fallback ? d->fallback_dir : d->dir;
		if (cur == NULL) break;
		errno = 0;
		struct dirent *e = readdir(cur);
		if (e == NULL) {
			if (errno != 0) rt_die("nn::fs::ReadDirectory: %s", strerror(errno));
			if (!d->in_fallback && d->fallback_dir != NULL) {
				d->in_fallback = true;
				continue;
			}
			break;
		}
		size_t length = strlen(e->d_name);
		if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0 || length > ENTRY_NAME_MAX) continue;
		struct stat st;
		if (d->in_fallback && fstatat(dirfd(d->dir), e->d_name, &st, 0) == 0) continue;
		if (fstatat(dirfd(cur), e->d_name, &st, 0) != 0) continue; // removed since readdir, or a dangling link
		bool is_directory = S_ISDIR(st.st_mode);
		if (!(d->mode & (is_directory ? LIST_DIRECTORIES : LIST_FILES))) continue;
		DirectoryEntry *entry = &entries[n++];
		memset(entry, 0, sizeof *entry);
		memcpy(entry->name, e->d_name, length);
		entry->type = is_directory ? ENTRY_DIRECTORY : ENTRY_FILE;
		entry->size = is_directory ? 0 : st.st_size;
	}
	*count = n;
	return 0;
}

static void close_directory(Directory *d) {
	if (d->dir != NULL) closedir(d->dir);
	if (d->fallback_dir != NULL) closedir(d->fallback_dir);
	free(d);
}

// --- C library functions that take a path ---
// The SDK's C library hands paths to nn::fs, so they name the same mounts: "rom:/x" opens, "/dev/urandom"
// does not exist. What these return (FILE, descriptor, DIR, struct stat, struct dirent) is the host's own
// object, which the functions bound in libc.c then operate on; the layouts the game reads directly (stat,
// dirent) are the same in both C libraries on AArch64.

static bool c_path(const char *path, char host[PATH_MAX], bool writes) {
	bool read_only;
	uint32_t result = writes ? resolve(path, host, &read_only) : resolve_with_overlay(path, host, &read_only);
	if (result != 0) errno = result == RESULT_TOO_LONG_PATH ? ENAMETOOLONG : ENOENT;
	else if (writes && read_only) errno = EROFS;
	else return true;
	return false;
}

static void trace_c(const char *function, const char *path, bool ok) {
	if (!rt_config.trace) return;
	int saved = errno;
	rt_trace("fs %s %s -> %s", function, path != NULL ? path : "(null)", ok ? "ok" : strerror(saved));
	errno = saved;
}

static FILE *c_fopen(const char *path, const char *mode) {
	char host[PATH_MAX];
	FILE *f = c_path(path, host, mode[0] != 'r' || strchr(mode, '+') != NULL) ? fopen(host, mode) : NULL;
	trace_c("fopen", path, f != NULL);
	return f;
}

// The mode argument of the C function is variadic; a third integer argument arrives the same way.
static int c_open(const char *path, int flags, unsigned mode) {
	char host[PATH_MAX];
	bool writes = (flags & O_ACCMODE) != O_RDONLY || (flags & (O_CREAT | O_TRUNC)) != 0;
	int fd = c_path(path, host, writes) ? open(host, flags | O_CLOEXEC, mode) : -1;
	trace_c("open", path, fd >= 0);
	return fd;
}

static int c_stat(const char *path, struct stat *st) {
	char host[PATH_MAX];
	int r = c_path(path, host, false) ? stat(host, st) : -1;
	trace_c("stat", path, r == 0);
	return r;
}

static DIR *c_opendir(const char *path) {
	char host[PATH_MAX];
	DIR *dir = c_path(path, host, false) ? opendir(host) : NULL;
	trace_c("opendir", path, dir != NULL);
	return dir;
}

// The SDK keeps a current directory that only chdir sets; the game never calls it, and with none set the
// SDK's getcwd fails this way.
static char *c_getcwd(char *buffer, size_t size) {
	(void)buffer, (void)size;
	errno = ENOENT;
	return NULL;
}

#define F(name, function) {name, (void *)(uintptr_t)(function)}
static const RtImport fs_entries[] = {
	F("_ZN2nn2fs22QueryMountRomCacheSizeEPm", query_mount_rom_cache_size),
	F("_ZN2nn2fs8MountRomEPKcPvm", mount_rom),
	F("_ZN2nn2fs21MountTemporaryStorageEPKc", mount_temporary_storage),
	F("_ZN2nn2fs14EnsureSaveDataERKNS_7account3UidE", ensure_save_data),
	F("_ZN2nn2fs13MountSaveDataEPKcRKNS_7account3UidE", mount_save_data),
	F("_ZN2nn2fs7UnmountEPKc", unmount),
	F("_ZN2nn2fs6CommitEPKc", commit),
	F("_ZN2nn2fs12GetEntryTypeEPNS0_18DirectoryEntryTypeEPKc", get_entry_type),
	F("_ZN2nn2fs10CreateFileEPKcl", create_file),
	F("_ZN2nn2fs10DeleteFileEPKc", delete_file),
	F("_ZN2nn2fs10RenameFileEPKcS2_", rename_file),
	F("_ZN2nn2fs15CreateDirectoryEPKc", create_directory),
	F("_ZN2nn2fs26DeleteDirectoryRecursivelyEPKc", delete_directory_recursively),
	F("_ZN2nn2fs8OpenFileEPNS0_10FileHandleEPKci", open_file),
	F("_ZN2nn2fs9CloseFileENS0_10FileHandleE", close_file),
	F("_ZN2nn2fs15GetFileOpenModeENS0_10FileHandleE", get_file_open_mode),
	F("_ZN2nn2fs11GetFileSizeEPlNS0_10FileHandleE", get_file_size),
	F("_ZN2nn2fs11SetFileSizeENS0_10FileHandleEl", set_file_size),
	F("_ZN2nn2fs8ReadFileEPmNS0_10FileHandleElPvm", read_file),
	F("_ZN2nn2fs9WriteFileENS0_10FileHandleElPKvmRKNS0_11WriteOptionE", write_file),
	F("_ZN2nn2fs9FlushFileENS0_10FileHandleE", flush_file),
	F("_ZN2nn2fs13OpenDirectoryEPNS0_15DirectoryHandleEPKci", open_directory),
	F("_ZN2nn2fs13ReadDirectoryEPlPNS0_14DirectoryEntryENS0_15DirectoryHandleEl", read_directory),
	F("_ZN2nn2fs14CloseDirectoryENS0_15DirectoryHandleE", close_directory),
	F("fopen", c_fopen),
	F("open", c_open),
	F("stat", c_stat),
	F("opendir", c_opendir),
	F("getcwd", c_getcwd),
};
const RtImportTable rt_fs_imports = {fs_entries, sizeof fs_entries / sizeof fs_entries[0]};
