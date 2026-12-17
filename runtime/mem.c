// nn::os memory heap, nn::mem::StandardAllocator and the nn::lmem expanded heap.
// The game sizes one heap from QueryMemoryInfo, takes all of it as a single block and hands that block to a
// StandardAllocator, which then serves every malloc/new in the game. Here the allocator is the host C library's
// instead: memory the host libraries allocate and memory the game allocates can then be freed by either side
// (strdup, the C++ runtime), and the block the game reserved is never touched, so it costs address space only.
#define _GNU_SOURCE
#include "rt.h"
#include "sync.h"
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <malloc.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#ifdef __ARM_FEATURE_CRC32
#include <arm_acle.h>
#endif

// Application memory pool of a retail Switch. Reported as-is so the game makes the sizing decisions it
// shipped with; the address space behind it is committed only as far as it is used.
#define TOTAL_MEMORY 0xCD500000ull
#define HEAP_UNIT 0x200000ull

typedef struct {
	uint64_t total_available, total_used, total_heap, allocated_heap, program_size, total_stack;
	int32_t thread_count;
} MemoryInfo;

// The SDK constructor writes 56 bytes, so at least that much storage is behind every instance.
typedef struct {
	uint8_t initialized;
	uint8_t pad0[23];
	size_t size; // bytes passed to Initialize: the budget GetTotalFreeSize reports against
	uint8_t pad1[24];
} StandardAllocator;
_Static_assert(sizeof(StandardAllocator) == 56, "StandardAllocator layout");

static struct {
	_Atomic uint32_t cs;
	uint8_t *base;
	size_t size, allocated;
} heap;
static int thread_local_allocator_set;

static void query_memory_info(MemoryInfo *info) {
	size_t stack_total;
	int thread_count;
	rt_thread_stats(&stack_total, &thread_count);
	cs_enter(&heap.cs);
	info->total_available = TOTAL_MEMORY;
	info->total_used = rt_program_size() + heap.size + stack_total;
	info->total_heap = heap.size;
	info->allocated_heap = heap.allocated;
	info->program_size = rt_program_size();
	info->total_stack = stack_total;
	info->thread_count = thread_count;
	cs_leave(&heap.cs);
}

// As on the console, the heap has to fit next to the program itself; the game retries with smaller sizes.
static uint32_t set_memory_heap_size(size_t size) {
	if (size % HEAP_UNIT != 0) rt_die("heap size 0x%zx is not a multiple of 0x%llx", size, HEAP_UNIT);
	if (heap.base != NULL) rt_die("the memory heap cannot be resized");
	if (size > TOTAL_MEMORY || rt_program_size() > TOTAL_MEMORY - size) return RT_RESULT_OUT_OF_MEMORY;
	// Reserve one unit more than asked and give back the unaligned ends.
	size_t span = size + HEAP_UNIT;
	uint8_t *raw = mmap(NULL, span, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
	if (raw == MAP_FAILED) return RT_RESULT_OUT_OF_MEMORY;
	uint8_t *base = (uint8_t *)(((uintptr_t)raw + HEAP_UNIT - 1) & ~(uintptr_t)(HEAP_UNIT - 1));
	if (base != raw) munmap(raw, (size_t)(base - raw));
	munmap(base + size, (size_t)(raw + span - (base + size)));
	heap.base = base;
	heap.size = size;
	return 0;
}

static uint32_t allocate_memory_block(uintptr_t *address, size_t size) {
	uint32_t result = RT_RESULT_OUT_OF_MEMORY;
	cs_enter(&heap.cs);
	if (size % HEAP_UNIT == 0 && size <= heap.size - heap.allocated) {
		*address = (uintptr_t)heap.base + heap.allocated;
		heap.allocated += size;
		result = 0;
	}
	cs_leave(&heap.cs);
	return result;
}

// The SDK allocates per-thread bookkeeping through these callbacks. Thread-local storage comes from the host
// here, so they are only checked the way the SDK checks them.
static void set_memory_allocator_for_thread_local(void *allocate, void *deallocate) {
	if (allocate == NULL || deallocate == NULL || thread_local_allocator_set)
		rt_die("invalid SetMemoryAllocatorForThreadLocal call");
	thread_local_allocator_set = 1;
}

static void allocator_construct(StandardAllocator *a) {
	memset(a, 0, sizeof *a);
}

static void allocator_initialize(StandardAllocator *a, void *address, size_t size) {
	(void)address;
	a->size = size;
	a->initialized = 1;
}

// Blocks of LARGE_BLOCK bytes and more are address space of their own, set aside without being counted
// against the machine's memory: the game's graphics memory pools and static >=512 KiB allocations add up
// to more than a small device has, and most of the giant pools is storage it never touches.
#define LARGE_BLOCK 0x80000ull
enum { LARGE_MAX = 4096, LARGE_HASH_SIZE = 8192, LARGE_HASH_MASK = LARGE_HASH_SIZE - 1, PAGE_SIZE = 4096 };

typedef struct {
	uint64_t sample;  // checksum of the last look at the chunk
	uint8_t stable;	  // looks in a row that found the same contents
	uint8_t setbacks; // times the contents changed after having been found the same
	uint8_t settled;  // nothing more to do: backed by a file now, or given up on
} ColdChunk;

static struct {
	_Atomic uint32_t cs;
	_Atomic uintptr_t low, high; // every large block is inside [low, high); a quick "not one of them"
	size_t total;
	int count;
	int free_top;
	bool init_done;
	int16_t free_slots[LARGE_MAX];
	int16_t hash[LARGE_HASH_SIZE]; // slot index, or -1 if empty
	struct {
		uint8_t *block, *raw;
		size_t size, span;
		void *caller; // the address in the game that asked for the block
		ColdChunk *chunks;
		size_t chunk_count;
		uint8_t settled; // all chunks settled
		uint8_t busy;	 // being looked at or converted: releasing it waits
	} blocks[LARGE_MAX];
} large = {.low = UINTPTR_MAX};

static size_t large_hash_idx(const void *p) {
	uintptr_t x = (uintptr_t)p >> 12;
	x ^= x >> 16;
	x *= 0x45d9f3bu;
	x ^= x >> 16;
	return (size_t)(x & LARGE_HASH_MASK);
}

static void large_init_locked(void) {
	if (large.init_done) return;
	for (int i = 0; i < LARGE_HASH_SIZE; i++) large.hash[i] = -1;
	for (int i = 0; i < LARGE_MAX; i++) large.free_slots[i] = (int16_t)(LARGE_MAX - 1 - i);
	large.free_top = LARGE_MAX;
	large.init_done = true;
}

static int large_find_slot_locked(const void *p) {
	if (!large.init_done) return -1;
	size_t idx = large_hash_idx(p);
	for (;;) {
		int16_t slot = large.hash[idx];
		if (slot < 0) return -1;
		if (large.blocks[slot].block == p) return slot;
		idx = (idx + 1) & LARGE_HASH_MASK;
	}
}

static void large_hash_insert_locked(const void *p, int slot) {
	size_t idx = large_hash_idx(p);
	while (large.hash[idx] >= 0) idx = (idx + 1) & LARGE_HASH_MASK;
	large.hash[idx] = (int16_t)slot;
}

static void large_hash_remove_locked(const void *p) {
	size_t idx = large_hash_idx(p);
	while (large.hash[idx] >= 0) {
		int16_t slot = large.hash[idx];
		if (large.blocks[slot].block == p) {
			size_t hole = idx;
			size_t cur = (hole + 1) & LARGE_HASH_MASK;
			while (large.hash[cur] >= 0) {
				int16_t s = large.hash[cur];
				size_t home = large_hash_idx(large.blocks[s].block);
				if (((cur - home) & LARGE_HASH_MASK) >= ((cur - hole) & LARGE_HASH_MASK)) {
					large.hash[hole] = s;
					hole = cur;
				}
				cur = (cur + 1) & LARGE_HASH_MASK;
			}
			large.hash[hole] = -1;
			return;
		}
		idx = (idx + 1) & LARGE_HASH_MASK;
	}
}

static void *large_allocate(size_t size, size_t alignment, void *caller) {
	if (alignment < PAGE_SIZE) alignment = PAGE_SIZE;
	if ((alignment & (alignment - 1)) != 0 || size > SIZE_MAX - alignment) return NULL;
	cs_enter(&large.cs);
	large_init_locked();
	if (large.free_top == 0) {
		cs_leave(&large.cs);
		return NULL;
	}
	int slot = large.free_slots[--large.free_top];
	large.count++;
	cs_leave(&large.cs);

	size_t span = ((size + PAGE_SIZE - 1) & ~(size_t)(PAGE_SIZE - 1)) + alignment;
	uint8_t *raw = mmap(NULL, span, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
	if (raw == MAP_FAILED) {
		cs_enter(&large.cs);
		large.free_slots[large.free_top++] = (int16_t)slot;
		large.count--;
		cs_leave(&large.cs);
		return NULL;
	}
	uint8_t *block = (uint8_t *)(((uintptr_t)raw + alignment - 1) & ~(uintptr_t)(alignment - 1));
	cs_enter(&large.cs);
	large.blocks[slot].block = block;
	large.blocks[slot].raw = raw;
	large.blocks[slot].size = size;
	large.blocks[slot].span = span;
	large.blocks[slot].caller = caller;
	large.blocks[slot].chunks = NULL;
	large.blocks[slot].chunk_count = 0;
	large.blocks[slot].settled = 0;
	large.blocks[slot].busy = 0;
	large_hash_insert_locked(block, slot);
	large.total += size;
	if ((uintptr_t)block < large.low) large.low = (uintptr_t)block;
	if ((uintptr_t)block + size > large.high) large.high = (uintptr_t)block + size;
	cs_leave(&large.cs);
	return block;
}

// The size of the large block at `p`, 0 when `p` is not one. With `release` the block is given back.
static _Atomic uintptr_t cold_low[LARGE_MAX], cold_high[LARGE_MAX]; // blocks that have been write-protected at some time
static _Atomic int cold_high_water;
static _Atomic int cold_converting = -1; // the slot that is write-protected right now

static size_t large_size(const void *p, bool release) {
	if ((uintptr_t)p < large.low || (uintptr_t)p >= large.high) return 0;
	for (;;) {
		size_t size = 0;
		bool busy = false;
		ColdChunk *chunks_to_free = NULL;
		cs_enter(&large.cs);
		int slot = large_find_slot_locked(p);
		if (slot >= 0) {
			size = large.blocks[slot].size;
			if (release && large.blocks[slot].busy) busy = true;
			else if (release) {
				atomic_store_explicit(&cold_high[slot], 0, memory_order_release);
				atomic_store_explicit(&cold_low[slot], 0, memory_order_release);
				large_hash_remove_locked(p);
				munmap(large.blocks[slot].raw, large.blocks[slot].span);
				chunks_to_free = large.blocks[slot].chunks;
				large.blocks[slot].chunks = NULL;
				large.blocks[slot].chunk_count = 0;
				large.blocks[slot].block = NULL;
				large.total -= size;
				large.count--;
				large.free_slots[large.free_top++] = (int16_t)slot;
			}
		}
		cs_leave(&large.cs);
		if (chunks_to_free != NULL) free(chunks_to_free);
		if (!busy) return size;
		nanosleep(&(struct timespec){0, 1000000}, NULL);
	}
}

// --- cold blocks ---
// Much of what the game keeps in large blocks is written once and then only read, some of it hardly ever again:
// compiled shaders, static >=512 KiB allocations, and sparse >128 MiB graphics memory pools. Without swap those
// pages can never leave memory, and with it they leave only by being written out. Each large block is swept in
// independent COLD_SLICE (8 MiB) chunks; any chunk whose pages in memory stop changing is written sparsely to a
// file named after its contents, mapped privately in place, and immediately advised MADV_DONTNEED so the kernel
// can take its pages back and read them from the file again.
enum {
	COLD_LEAST = (int)LARGE_BLOCK,
	COLD_SLICE = 8 << 20,
	COLD_RESIDENT_MIN = 2 << 20,
	COLD_SWEEP_SECONDS = 2,
	COLD_STABLE = 3,
	COLD_SETBACKS = 3,
	COLD_IO_CHUNK = 4 << 20,
};
static const char *cold_dir;
static int cold_index = -1; // names of the files this run uses, for the next run to tell which are no longer used

// A fault at `addr` (or a system call's EFAULT on `size` bytes there) that write-protecting a block caused:
// waits until the block can be written again. False when that is not what happened.
bool rt_cold_fault(uintptr_t addr, size_t size) {
	if (size == 0) return false;
	int n = atomic_load_explicit(&cold_high_water, memory_order_acquire);
	for (int slot = 0; slot < n; slot++) {
		uintptr_t low = atomic_load_explicit(&cold_low[slot], memory_order_acquire);
		uintptr_t high = atomic_load_explicit(&cold_high[slot], memory_order_acquire);
		if (low >= high || addr >= high || addr + size <= low) continue;
		while (atomic_load_explicit(&cold_converting, memory_order_acquire) == slot)
			nanosleep(&(struct timespec){0, 1000000}, NULL);
		return true;
	}
	return false;
}

static uint64_t cold_mix(uint64_t h, const uint8_t *p, size_t n) {
#ifdef __ARM_FEATURE_CRC32
	uint32_t c0 = (uint32_t)h;
	uint32_t c1 = (uint32_t)(h >> 32) ^ 0x9e3779b9u;
	for (; n >= 32; p += 32, n -= 32) {
		uint64_t w0, w1, w2, w3;
		memcpy(&w0, p, 8);
		memcpy(&w1, p + 8, 8);
		memcpy(&w2, p + 16, 8);
		memcpy(&w3, p + 24, 8);
		c0 = __crc32cd(c0, w0);
		c1 = __crc32cd(c1, w1);
		c0 = __crc32cd(c0, w2);
		c1 = __crc32cd(c1, w3);
	}
	for (; n >= 8; p += 8, n -= 8) {
		uint64_t w;
		memcpy(&w, p, 8);
		c0 = __crc32cd(c0, w);
	}
	for (; n; p++, n--) c0 = __crc32cb(c0, *p);
	uint64_t out = (uint64_t)c0 | ((uint64_t)c1 << 32);
	out ^= out >> 33;
	out *= 0xff51afd7ed558ccdull;
	out ^= out >> 33;
	return out;
#else
	const uint64_t k1 = 0x9e3779b97f4a7c15ull;
	const uint64_t k2 = 0xbf58476d1ce4e5b9ull;
	uint64_t h0 = h, h1 = h ^ k1, h2 = h ^ k2, h3 = h ^ (k1 ^ k2);
	for (; n >= 32; p += 32, n -= 32) {
		uint64_t w0, w1, w2, w3;
		memcpy(&w0, p, 8);
		memcpy(&w1, p + 8, 8);
		memcpy(&w2, p + 16, 8);
		memcpy(&w3, p + 24, 8);
		h0 = (h0 ^ w0) * k1;
		h1 = (h1 ^ w1) * k2;
		h2 = (h2 ^ w2) * k1;
		h3 = (h3 ^ w3) * k2;
	}
	h = h0 ^ (h1 >> 17) ^ (h1 << 47) ^ (h2 >> 31) ^ (h2 << 33) ^ (h3 >> 23) ^ (h3 << 41);
	for (; n >= 8; p += 8, n -= 8) {
		uint64_t w;
		memcpy(&w, p, 8);
		h = (h ^ w) * k1;
		h ^= h >> 29;
	}
	for (; n; p++, n--) h = (h ^ *p) * 0x100000001b3ull;
	h ^= h >> 33;
	h *= 0xff51afd7ed558ccdull;
	h ^= h >> 33;
	return h;
#endif
}

// A checksum of 64 bytes of every resident page of a chunk (<= COLD_SLICE), and how many pages are resident.
static uint64_t cold_sample(const uint8_t *chunk, size_t size, size_t *resident) {
	unsigned char vec[COLD_SLICE / PAGE_SIZE];
	size_t pages = (size + PAGE_SIZE - 1) / PAGE_SIZE;
	uint64_t h = size;
	*resident = 0;
	if (pages == 0 || pages > sizeof vec) return 0;
	if (mincore((void *)(uintptr_t)chunk, pages * PAGE_SIZE, vec) != 0) return 0;
	for (size_t i = 0; i < pages; i++) {
		if (vec[i] & 1) {
			h = cold_mix(h + i, chunk + i * PAGE_SIZE + ((i * 64) & (PAGE_SIZE - 64)), 64);
			++*resident;
		}
	}
	return h;
}

typedef uint64_t __attribute__((may_alias)) ColdWord;

static bool cold_page_is_zero(const uint8_t *page) {
	const ColdWord *w = (const ColdWord *)page;
	for (size_t i = 0; i < PAGE_SIZE / sizeof *w; i += 4)
		if (w[i] | w[i + 1] | w[i + 2] | w[i + 3]) return false;
	return true;
}

// A checksum of the pages of `p` that are not all zeros, and of where they are. Every page is read: one that was
// never written reads as zeros without being given memory, and one that went to swap comes back. (Which pages are
// in memory says nothing here: a page in swap is not, and it is not a page of zeros.)
static uint64_t cold_hash(const uint8_t *p, size_t span, size_t *filled) {
	uint64_t h = span ^ 0x2545f4914f6cdd1dull;
	size_t n = 0;
	for (size_t i = 0; i < span / PAGE_SIZE; i++) {
		if (cold_page_is_zero(p + i * PAGE_SIZE)) continue;
		h ^= (uint64_t)(i + 1) * 0xbf58476d1ce4e5b9ull;
		h = cold_mix(h, p + i * PAGE_SIZE, PAGE_SIZE);
		n++;
	}
	if (filled) *filled = n;
	return h;
}

// Writes the pages of `copy` that are not all zeros into a sparse file of length `span`.
static bool cold_write_sparse(const char *path, const uint8_t *copy, size_t span) {
	char tmp[600];
	snprintf(tmp, sizeof tmp, "%s.tmp", path);
	int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
	if (fd < 0) return false;
	bool ok = ftruncate(fd, (off_t)span) == 0;
	size_t pages = span / PAGE_SIZE;
	for (size_t i = 0; ok && i < pages;) {
		if (cold_page_is_zero(copy + i * PAGE_SIZE)) {
			i++;
			continue;
		}
		size_t start = i;
		size_t max_pages = COLD_IO_CHUNK / PAGE_SIZE;
		while (i < pages && i - start < max_pages && !cold_page_is_zero(copy + i * PAGE_SIZE)) i++;
		size_t off = start * PAGE_SIZE;
		size_t len = (i - start) * PAGE_SIZE;
		size_t done = 0;
		while (ok && done < len) {
			ssize_t n = pwrite(fd, copy + off + done, len - done, (off_t)(off + done));
			if (n < 0 && errno == EINTR) continue;
			if (n <= 0) ok = false;
			else done += (size_t)n;
		}
		if (ok) {
			// Written out and dropped as it goes: the copy in the page cache would be the chunk a second time.
			ok = fdatasync(fd) == 0;
			posix_fadvise(fd, (off_t)off, (off_t)len, POSIX_FADV_DONTNEED);
		}
	}
	ok = close(fd) == 0 && ok;
	if (ok) ok = rename(tmp, path) == 0;
	if (!ok) unlink(tmp);
	return ok;
}

// A chunk's contents have not changed for a while: map them privately from a sparse file in place.
// The file is made of a copy of the chunk, taken while the game may still be writing to it, and is named after
// what the copy holds. The chunk is then write-protected and takes the file's place only if it holds, at that
// moment, exactly what the file does: whatever was written while the copy was taken or the file written, and
// whatever was put back afterwards, the chunk never becomes anything it was not. MADV_DONTNEED runs before
// PROT_WRITE is restored, so that a write can neither be lost nor thrown away.
static bool cold_convert_chunk(int slot, uint8_t *block, size_t block_span, uint8_t *chunk, size_t csize) {
	size_t span = (csize + PAGE_SIZE - 1) & ~(size_t)(PAGE_SIZE - 1);
	uint8_t *copy = mmap(NULL, span, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (copy == MAP_FAILED) return false;
	for (size_t off = 0; off < span; off += PAGE_SIZE)
		if (!cold_page_is_zero(chunk + off)) memcpy(copy + off, chunk + off, PAGE_SIZE);
	size_t filled = 0;
	uint64_t made_of = cold_hash(copy, span, &filled);
	char name[64], path[560];
	snprintf(name, sizeof name, "cold-2-%016llx-%zx.bin", (unsigned long long)made_of, span);
	snprintf(path, sizeof path, "%s/%s", cold_dir, name);
	struct stat st;
	bool have = filled != 0 && ((stat(path, &st) == 0 && (size_t)st.st_size == span) || cold_write_sparse(path, copy, span));
	munmap(copy, span);
	if (!have) return false;
	int fd = open(path, O_RDONLY | O_CLOEXEC);
	if (fd < 0) return false;
	bool done = false;
	atomic_store_explicit(&cold_low[slot], (uintptr_t)block, memory_order_release);
	atomic_store_explicit(&cold_high[slot], (uintptr_t)block + block_span, memory_order_release);
	int hw = atomic_load_explicit(&cold_high_water, memory_order_relaxed);
	while (slot + 1 > hw && !atomic_compare_exchange_weak_explicit(&cold_high_water, &hw, slot + 1, memory_order_release, memory_order_relaxed)) {}
	atomic_store_explicit(&cold_converting, slot, memory_order_seq_cst);
	if (mprotect(chunk, span, PROT_READ) == 0) {
		if (cold_hash(chunk, span, NULL) == made_of) {
			if (mmap(chunk, span, PROT_READ, MAP_PRIVATE | MAP_FIXED, fd, 0) == MAP_FAILED)
				rt_die("cold block: mapping %s: %s", path, strerror(errno));
			madvise(chunk, span, MADV_DONTNEED);
			if (mprotect(chunk, span, PROT_READ | PROT_WRITE) != 0)
				rt_die("cold block: restoring write access: %s", strerror(errno));
			done = true;
		} else {
			mprotect(chunk, span, PROT_READ | PROT_WRITE);
		}
	}
	atomic_store_explicit(&cold_converting, -1, memory_order_seq_cst);
	close(fd);
	if (done && cold_index >= 0) dprintf(cold_index, "%s\n", name);
	return done;
}

static void *cold_sweeper(void *arg) {
	(void)arg;
	for (;;) {
		sleep(COLD_SWEEP_SECONDS);
		for (int slot = 0; slot < LARGE_MAX; slot++) {
			cs_enter(&large.cs);
			uint8_t *block = large.blocks[slot].block;
			size_t size = large.blocks[slot].size;
			ColdChunk *chunks = large.blocks[slot].chunks;
			size_t chunk_count = large.blocks[slot].chunk_count;
			bool look = block && !large.blocks[slot].settled && size >= COLD_LEAST;
			if (look) large.blocks[slot].busy = 1;
			cs_leave(&large.cs);
			if (!look) continue;

			if (chunks == NULL) {
				chunk_count = (size + COLD_SLICE - 1) / COLD_SLICE;
				chunks = calloc(chunk_count, sizeof *chunks);
				if (chunks == NULL) {
					cs_enter(&large.cs);
					large.blocks[slot].busy = 0;
					cs_leave(&large.cs);
					continue;
				}
				cs_enter(&large.cs);
				large.blocks[slot].chunks = chunks;
				large.blocks[slot].chunk_count = chunk_count;
				cs_leave(&large.cs);
			}

			size_t block_span = (size + PAGE_SIZE - 1) & ~(size_t)(PAGE_SIZE - 1);
			bool all_settled = true;
			for (size_t c = 0; c < chunk_count; c++) {
				if (chunks[c].settled) continue;
				size_t off = c * COLD_SLICE;
				size_t csize = size - off < COLD_SLICE ? size - off : COLD_SLICE;
				if (csize < COLD_LEAST) {
					chunks[c].settled = 1;
					continue;
				}
				size_t min_res = csize / 2;
				if (min_res > COLD_RESIDENT_MIN) min_res = COLD_RESIDENT_MIN;
				uint8_t *caddr = block + off;
				size_t resident = 0;
				uint64_t sample = cold_sample(caddr, csize, &resident);
				if (resident * PAGE_SIZE < min_res) {
					chunks[c].stable = 0;
					chunks[c].sample = sample;
					all_settled = false;
					continue;
				}
				if (sample != chunks[c].sample) {
					if (chunks[c].stable && ++chunks[c].setbacks >= COLD_SETBACKS) chunks[c].settled = 1;
					chunks[c].stable = 0;
					chunks[c].sample = sample;
				} else if (++chunks[c].stable >= COLD_STABLE) {
					bool converted = cold_convert_chunk(slot, block, block_span, caddr, csize);
					if (rt_config.trace)
						rt_trace("mem cold chunk block=%zuk off=%zuk size=%zuk resident=%zuk %s", size / 1024, off / 1024,
								 csize / 1024, resident * 4, converted ? "now mapped from its file" : "left as it is");
					chunks[c].settled = converted;
					chunks[c].stable = 0;
					if (!converted && ++chunks[c].setbacks >= COLD_SETBACKS) chunks[c].settled = 1;
				}
				if (!chunks[c].settled) all_settled = false;
			}

			cs_enter(&large.cs);
			if (all_settled) large.blocks[slot].settled = 1;
			large.blocks[slot].busy = 0;
			cs_leave(&large.cs);
		}
	}
	return NULL;
}

// Starts keeping cold blocks in files in `dir` (an existing directory). The files the previous run did not use
// are removed first.
void rt_cold_start(const char *dir) {
	char path[560], line[64];
	enum { KEEP_MAX = 4096 };
	char (*keep)[64] = malloc((size_t)KEEP_MAX * sizeof *keep);
	int kept = 0;
	snprintf(path, sizeof path, "%s/cold.idx", dir);
	FILE *index = fopen(path, "re");
	if (index && keep) {
		while (kept < KEEP_MAX && fgets(line, sizeof line, index)) {
			line[strcspn(line, "\n")] = 0;
			snprintf(keep[kept++], sizeof keep[0], "%s", line);
		}
	}
	if (index) fclose(index);
	DIR *d = opendir(dir);
	if (!d) rt_die("--cold-cache %s: %s", dir, strerror(errno));
	for (struct dirent *e; (e = readdir(d)) != NULL;) {
		if (strncmp(e->d_name, "cold-", 5) != 0) continue;
		int at = 0;
		while (at < kept && strcmp(keep[at], e->d_name) != 0) at++;
		if (at < kept) continue;
		snprintf(path, sizeof path, "%s/%s", dir, e->d_name);
		unlink(path);
	}
	closedir(d);
	free(keep);
	snprintf(path, sizeof path, "%s/cold.idx", dir);
	cold_index = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_APPEND | O_CLOEXEC, 0644);
	cold_dir = dir;
	pthread_t thread;
	if (pthread_create(&thread, NULL, cold_sweeper, NULL) != 0) rt_die("cold blocks: no thread");
	pthread_detach(thread);
}

// --- the host allocator on a small machine ---
// The game frees most of what it allocates while it loads. The C library keeps such memory for later: once a
// large block has been freed, blocks up to 32 MB come out of its heaps, and free memory inside a heap stays
// with the process. On a machine with 1 GB that is memory the textures need. Blocks of TRIM_MAPPED bytes and
// more therefore always get a mapping of their own, which goes back when they are freed, and a thread gives
// the free pages of the heaps back whenever TRIM_STEP more bytes have become free since it last did.
enum { TRIM_MAPPED = 256 << 10, TRIM_THRESHOLD = 1 << 20, TRIM_STEP = 4 << 20, TRIM_SECONDS = 2, TRIM_ARENAS = 4 };

static void *trimmer(void *arg) {
	(void)arg;
	size_t last = 0;
	for (;;) {
		sleep(TRIM_SECONDS);
		size_t now = mallinfo2().fordblks;
		if (now >= last + TRIM_STEP) {
			malloc_trim(0);
			last = now;
		} else if (now < last) last = now;
	}
	return NULL;
}

void rt_malloc_frugal(void) {
	if (!mallopt(M_MMAP_THRESHOLD, TRIM_MAPPED) || !mallopt(M_TRIM_THRESHOLD, TRIM_THRESHOLD) || !mallopt(M_ARENA_MAX, TRIM_ARENAS))
		rt_die("the C library does not take the allocator settings");
	pthread_t thread;
	if (pthread_create(&thread, NULL, trimmer, NULL) != 0) rt_die("allocator: no thread");
	pthread_detach(thread);
}

// D2R_MEMTRACE: one line per large block the game asks for, with the address in the game that asked.
static void note_large(size_t size, void *caller, void *block) {
	static int on = -1;
	if (on < 0) on = getenv("D2R_MEMTRACE") != NULL;
	if (on && size >= (8u << 20)) rt_trace("mem block size=%zuk at=%p caller=%p", size / 1024, block, caller);
}

// D2R_MEMTRACE also keeps a list of the live blocks of CENSUS_LEAST bytes and more that the C library holds,
// for the memory report: which places in the game the memory went to.
enum { CENSUS_LEAST = 256 << 10, CENSUS_SLOTS = 1 << 14 };
static struct {
	pthread_mutex_t lock;
	int known, on;
	struct { void *block, *caller; size_t size; } slots[CENSUS_SLOTS];
} census;

static bool census_on(void) {
	if (!census.known) {
		census.on = getenv("D2R_MEMTRACE") != NULL;
		census.known = 1;
	}
	return census.on;
}

static void census_add(void *block, size_t size, void *caller) {
	if (!block || size < CENSUS_LEAST || !census_on()) return;
	pthread_mutex_lock(&census.lock);
	size_t at = ((uintptr_t)block >> 12) % CENSUS_SLOTS;
	for (int tries = 0; tries < CENSUS_SLOTS && census.slots[at].block; tries++) at = (at + 1) % CENSUS_SLOTS;
	if (!census.slots[at].block) {
		census.slots[at].block = block;
		census.slots[at].caller = caller;
		census.slots[at].size = size;
	}
	pthread_mutex_unlock(&census.lock);
}

static void census_remove(void *block) {
	if (!block || !census_on()) return;
	pthread_mutex_lock(&census.lock);
	size_t at = ((uintptr_t)block >> 12) % CENSUS_SLOTS;
	// Removed entries stay as tombstones (size 0) so that later ones on the same chain are still found.
	for (int tries = 0; tries < CENSUS_SLOTS && census.slots[at].block; tries++, at = (at + 1) % CENSUS_SLOTS)
		if (census.slots[at].block == block && census.slots[at].size) {
			census.slots[at].size = 0;
			break;
		}
	pthread_mutex_unlock(&census.lock);
}

static void census_report(const char *why) {
	if (!census_on()) return;
	enum { CALLERS = 512 };
	static struct { void *caller; size_t bytes, count; } by[CALLERS];
	int callers = 0;
	pthread_mutex_lock(&census.lock);
	for (int i = 0; i < CENSUS_SLOTS; i++) {
		if (!census.slots[i].size) continue;
		int at = 0;
		while (at < callers && by[at].caller != census.slots[i].caller) at++;
		if (at == CALLERS) continue;
		if (at == callers) {
			by[at].caller = census.slots[i].caller;
			by[at].bytes = by[at].count = 0;
			callers++;
		}
		by[at].bytes += census.slots[i].size;
		by[at].count++;
	}
	pthread_mutex_unlock(&census.lock);
	for (int i = 0; i < callers; i++)
		if (by[i].bytes >= (1u << 20)) printf("MEMORY %s held size=%zuk blocks=%zu caller=%p\n", why, by[i].bytes / 1024, by[i].count, by[i].caller);
}

// A debugging aid, part of the memory report: the large blocks, with how much of each is resident.
void rt_large_report(const char *why) {
	census_report(why);
	static unsigned char vec[1 << 16];
	cs_enter(&large.cs);
	for (int slot = 0; slot < LARGE_MAX; slot++) {
		if (!large.blocks[slot].block) continue;
		uint8_t *at = large.blocks[slot].block, *end = at + large.blocks[slot].size;
		size_t resident = 0;
		while (at < end) {
			size_t pages = ((size_t)(end - at) + PAGE_SIZE - 1) / PAGE_SIZE;
			if (pages > sizeof vec) pages = sizeof vec;
			if (mincore(at, pages * PAGE_SIZE, vec) != 0) break;
			for (size_t i = 0; i < pages; i++) resident += vec[i] & 1;
			at += pages * PAGE_SIZE;
		}
		printf("MEMORY %s block size=%zuk resident=%zuk caller=%p\n", why, large.blocks[slot].size / 1024, resident * 4, large.blocks[slot].caller);
	}
	cs_leave(&large.cs);
}

static void *allocator_allocate_aligned(StandardAllocator *a, size_t size, size_t alignment) {
	(void)a;
	if (size >= LARGE_BLOCK) {
		void *block = large_allocate(size, alignment, __builtin_return_address(0));
		if (block != NULL) {
			note_large(size, __builtin_return_address(0), block);
			return block;
		}
	}
	void *p;
	if (alignment <= _Alignof(max_align_t)) p = malloc(size);
	else if (posix_memalign(&p, alignment, size) != 0) p = NULL;
	census_add(p, size, __builtin_return_address(0));
	return p;
}

static void *allocator_allocate(StandardAllocator *a, size_t size) {
	(void)a;
	if (size >= LARGE_BLOCK) {
		void *block = large_allocate(size, PAGE_SIZE, __builtin_return_address(0));
		if (block != NULL) {
			note_large(size, __builtin_return_address(0), block);
			return block;
		}
	}
	void *p = malloc(size);
	census_add(p, size, __builtin_return_address(0));
	return p;
}

static void allocator_free(StandardAllocator *a, void *p) {
	(void)a;
	if (large_size(p, true) == 0) {
		census_remove(p);
		free(p);
	}
}

static void *allocator_reallocate(StandardAllocator *a, void *p, size_t size) {
	if ((int64_t)size < 0) return NULL;
	if (size == 0) {
		allocator_free(a, p);
		return NULL;
	}
	size_t old = large_size(p, false);
	if (old == 0 && size < LARGE_BLOCK) {
		census_remove(p);
		void *q = realloc(p, size);
		census_add(q ? q : p, q ? size : malloc_usable_size(p), __builtin_return_address(0));
		return q;
	}
	// Into or out of a block of its own: move the contents.
	void *moved = allocator_allocate(a, size);
	if (moved == NULL) return NULL;
	if (p != NULL) {
		if (old == 0) old = malloc_usable_size(p);
		memcpy(moved, p, old < size ? old : size);
		allocator_free(a, p);
	}
	return moved;
}

static size_t allocator_get_size_of(const StandardAllocator *a, const void *p) {
	(void)a;
	size_t size = large_size(p, false);
	return size != 0 ? size : malloc_usable_size((void *)(uintptr_t)p);
}

static size_t allocator_get_total_free_size(const StandardAllocator *a) {
	struct mallinfo2 info = mallinfo2();
	size_t used = info.uordblks + info.hblkhd + large.total;
	return used < a->size ? a->size - used : 0;
}

// --- nn::lmem expanded heap ---
// The game builds one in a buffer of its own. Only the head lives in that buffer here: blocks come from the
// host allocator and are charged against the buffer's size, so the heap still runs out where its creator
// sized it to. Blocks are linked so that destroying the heap releases them.

typedef struct ExpBlock {
	struct ExpBlock *prev, *next;
	size_t size, pad; // 32 bytes: the block that follows keeps the host allocator's alignment
} ExpBlock;

typedef struct {
	_Atomic uint32_t cs;
	size_t capacity, used;
	ExpBlock blocks; // list head
} ExpHeap;

static ExpHeap *create_exp_heap(void *address, size_t size, int option) {
	(void)option; // thread safety is requested through it; the heap is always locked here
	if (address == NULL || (uintptr_t)address % _Alignof(ExpHeap) != 0 || size < sizeof(ExpHeap)) return NULL;
	ExpHeap *h = address;
	memset(h, 0, sizeof *h);
	h->capacity = size - sizeof *h;
	h->blocks.prev = h->blocks.next = &h->blocks;
	return h;
}

static void destroy_exp_heap(ExpHeap *h) {
	for (ExpBlock *b = h->blocks.next, *next; b != &h->blocks; b = next) {
		next = b->next;
		free(b);
	}
}

static void *allocate_from_exp_heap(ExpHeap *h, size_t size) {
	if (size == 0) size = 1;
	if (size > SIZE_MAX - sizeof(ExpBlock)) return NULL;
	size_t charge = size + sizeof(ExpBlock);
	ExpBlock *b = NULL;
	cs_enter(&h->cs);
	if (charge <= h->capacity - h->used && (b = malloc(charge)) != NULL) {
		h->used += charge;
		b->size = charge;
		b->prev = h->blocks.prev;
		b->next = &h->blocks;
		b->prev->next = b->next->prev = b;
	}
	cs_leave(&h->cs);
	return b != NULL ? b + 1 : NULL;
}

static void free_to_exp_heap(ExpHeap *h, void *p) {
	if (p == NULL) return;
	ExpBlock *b = (ExpBlock *)p - 1;
	cs_enter(&h->cs);
	b->prev->next = b->next;
	b->next->prev = b->prev;
	h->used -= b->size;
	cs_leave(&h->cs);
	free(b);
}

#define F(name, function) {name, (void *)(uintptr_t)(function)}
static const RtImport mem_entries[] = {
	F("_ZN2nn2os15QueryMemoryInfoEPNS0_10MemoryInfoE", query_memory_info),
	F("_ZN2nn2os17SetMemoryHeapSizeEm", set_memory_heap_size),
	F("_ZN2nn2os19AllocateMemoryBlockEPmm", allocate_memory_block),
	F("_ZN2nn2os32SetMemoryAllocatorForThreadLocalEPFPvmmEPFvS1_mE", set_memory_allocator_for_thread_local),
	F("_ZN2nn3mem17StandardAllocatorC1Ev", allocator_construct),
	F("_ZN2nn3mem17StandardAllocator10InitializeEPvm", allocator_initialize),
	F("_ZN2nn3mem17StandardAllocator8AllocateEm", allocator_allocate),
	F("_ZN2nn3mem17StandardAllocator8AllocateEmm", allocator_allocate_aligned),
	F("_ZN2nn3mem17StandardAllocator4FreeEPv", allocator_free),
	F("_ZN2nn3mem17StandardAllocator10ReallocateEPvm", allocator_reallocate),
	F("_ZNK2nn3mem17StandardAllocator9GetSizeOfEPKv", allocator_get_size_of),
	F("_ZNK2nn3mem17StandardAllocator16GetTotalFreeSizeEv", allocator_get_total_free_size),
	F("_ZN2nn4lmem13CreateExpHeapEPvmi", create_exp_heap),
	F("_ZN2nn4lmem14DestroyExpHeapEPNS0_6detail8HeapHeadE", destroy_exp_heap),
	F("_ZN2nn4lmem19AllocateFromExpHeapEPNS0_6detail8HeapHeadEm", allocate_from_exp_heap),
	F("_ZN2nn4lmem13FreeToExpHeapEPNS0_6detail8HeapHeadEPv", free_to_exp_heap),
};
const RtImportTable rt_mem_imports = {mem_entries, sizeof mem_entries / sizeof mem_entries[0]};
