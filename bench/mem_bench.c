// Standalone host + aarch64 microbenchmark for cold_mix hashing throughput and
// sparse 256 MiB mmap block resident page behavior (mincore, resident-only hash
// vs full-block hash minor-fault impact, and MADV_DONTNEED reclamation).
//
// Host build:
//   gcc -O2 -std=gnu11 -Wall -Wextra bench/mem_bench.c -o out/host/mem_bench
// AArch64 build:
//   aarch64-linux-gnu-gcc -O2 -std=gnu11 -march=armv8-a+crc+simd -mcpu=cortex-a53 -Wall -Wextra bench/mem_bench.c -o out/mem_bench
#define _GNU_SOURCE
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <time.h>
#include <unistd.h>

#if defined(__ARM_FEATURE_CRC32)
#include <arm_acle.h>
#endif

static double now_ms(void) {
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (double)ts.tv_sec * 1e3 + (double)ts.tv_nsec * 1e-6;
}

static long minor_faults(void) {
	struct rusage ru;
	if (getrusage(RUSAGE_SELF, &ru) != 0) return -1;
	return ru.ru_minflt;
}

// Baseline cold_mix from runtime/mem.c
static uint64_t cold_mix_scalar(uint64_t h, const uint8_t *p, size_t n) {
	for (; n >= 8; p += 8, n -= 8) {
		uint64_t w;
		memcpy(&w, p, 8);
		h = (h ^ w) * 0x9e3779b97f4a7c15ull;
		h ^= h >> 29;
	}
	for (; n; p++, n--) h = (h ^ *p) * 0x100000001b3ull;
	return h;
}

#if defined(__ARM_FEATURE_CRC32)
static uint64_t cold_mix_crc32(uint64_t h, const uint8_t *p, size_t n) {
	uint32_t c0 = (uint32_t)h, c1 = (uint32_t)(h >> 32);
	for (; n >= 16; p += 16, n -= 16) {
		uint64_t w0, w1;
		memcpy(&w0, p, 8);
		memcpy(&w1, p + 8, 8);
		c0 = __crc32cd(c0, w0);
		c1 = __crc32cd(c1, w1);
	}
	for (; n >= 8; p += 8, n -= 8) {
		uint64_t w;
		memcpy(&w, p, 8);
		c0 = __crc32cd(c0, w);
	}
	for (; n; p++, n--) c0 = __crc32cb(c0, *p);
	return ((uint64_t)c1 << 32) | c0;
}
#endif

static size_t count_resident(const uint8_t *base, size_t size, unsigned char *vec, double *scan_ms) {
	size_t page_size = (size_t)sysconf(_SC_PAGESIZE);
	size_t pages = (size + page_size - 1) / page_size;
	double t0 = now_ms();
	if (mincore((void *)(uintptr_t)base, pages * page_size, vec) != 0) {
		perror("mincore");
		exit(1);
	}
	size_t res = 0;
	for (size_t i = 0; i < pages; i++) res += (vec[i] & 1u);
	if (scan_ms) *scan_ms = now_ms() - t0;
	return res;
}

static void bench_hash(size_t mb) {
	size_t bytes = mb << 20;
	uint8_t *buf = mmap(NULL, bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (buf == MAP_FAILED) {
		perror("mmap");
		exit(1);
	}
	// Touch every page so we measure pure hashing throughput without demand-paging.
	for (size_t i = 0; i < bytes; i += 4096) buf[i] = (uint8_t)(i >> 12);

	// Warmup
	volatile uint64_t sink = cold_mix_scalar(bytes, buf, bytes);
	(void)sink;

	double t0 = now_ms();
	uint64_t h = cold_mix_scalar(bytes, buf, bytes);
	double ms = now_ms() - t0;
	double mbps = (double)mb / (ms / 1000.0);
	printf("HASH scalar %3zuMiB  ms=%7.2f  MBps=%8.1f  hash=%016llx\n",
		   mb, ms, mbps, (unsigned long long)h);

#if defined(__ARM_FEATURE_CRC32)
	sink = cold_mix_crc32(bytes, buf, bytes);
	t0 = now_ms();
	h = cold_mix_crc32(bytes, buf, bytes);
	ms = now_ms() - t0;
	mbps = (double)mb / (ms / 1000.0);
	printf("HASH crc32  %3zuMiB  ms=%7.2f  MBps=%8.1f  hash=%016llx\n",
		   mb, ms, mbps, (unsigned long long)h);
#endif

	munmap(buf, bytes);
}

static void bench_sparse_256m(void) {
	const size_t block_mb = 256;
	const size_t block_size = block_mb << 20;
	const size_t page_size = (size_t)sysconf(_SC_PAGESIZE);
	const size_t total_pages = block_size / page_size;

	unsigned char *vec = malloc(total_pages);
	if (!vec) exit(1);

	uint8_t *base = mmap(NULL, block_size, PROT_READ | PROT_WRITE,
						 MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
	if (base == MAP_FAILED) {
		perror("mmap 256MiB");
		exit(1);
	}

	double scan_ms = 0;
	size_t res_init = count_resident(base, block_size, vec, &scan_ms);

	// Touch 8 scattered 2 MiB regions (= 16 MiB resident = 6.25% of 256 MiB).
	const size_t region_size = 2u << 20;
	const size_t regions = 8;
	const size_t stride = block_size / regions;
	for (size_t r = 0; r < regions; r++) {
		uint8_t *p = base + r * stride;
		for (size_t off = 0; off < region_size; off += page_size) {
			p[off] = (uint8_t)(r * 31 + (off >> 12));
			p[off + 64] = (uint8_t)(off >> 8);
		}
	}

	size_t res_touched = count_resident(base, block_size, vec, &scan_ms);

	// 1) Resident-only 64B sample (cold_sample style)
	long flt0 = minor_faults();
	double t0 = now_ms();
	if (mincore(base, block_size, vec) != 0) exit(1);
	uint64_t h_sample = block_size;
	size_t sample_pages = 0;
	for (size_t i = 0; i < total_pages; i++) {
		if (vec[i] & 1u) {
			h_sample = cold_mix_scalar(h_sample + i, base + i * page_size + ((i * 64) & (page_size - 64)), 64);
			sample_pages++;
		}
	}
	double sample_ms = now_ms() - t0;
	long sample_flt = minor_faults() - flt0;

	// 2) Resident-only full-page hash (mincore-guided: hashes only resident 16 MiB)
	flt0 = minor_faults();
	t0 = now_ms();
	if (mincore(base, block_size, vec) != 0) exit(1);
	uint64_t h_res = block_size;
	size_t res_hashed_bytes = 0;
	for (size_t i = 0; i < total_pages; i++) {
		if (vec[i] & 1u) {
			h_res = cold_mix_scalar(h_res ^ i, base + i * page_size, page_size);
			res_hashed_bytes += page_size;
		}
	}
	double res_hash_ms = now_ms() - t0;
	long res_hash_flt = minor_faults() - flt0;
	size_t res_after_res_hash = count_resident(base, block_size, vec, NULL);

	// 3) Naive full-block hash (touches all 256 MiB including unmapped holes)
	flt0 = minor_faults();
	t0 = now_ms();
	uint64_t h_full = cold_mix_scalar(block_size, base, block_size);
	double full_hash_ms = now_ms() - t0;
	long full_hash_flt = minor_faults() - flt0;
	size_t res_after_full_hash = count_resident(base, block_size, vec, NULL);

	// 4) MADV_DONTNEED reclamation
	t0 = now_ms();
	if (madvise(base, block_size, MADV_DONTNEED) != 0) {
		perror("madvise(MADV_DONTNEED)");
		exit(1);
	}
	double dontneed_ms = now_ms() - t0;
	size_t res_after_dontneed = count_resident(base, block_size, vec, NULL);

	printf("=== mem_bench: sparse 256 MiB mmap block (16 MiB touched across 8x2 MiB) ===\n");
	printf("SPARSE_INIT     pages=%zu/%zu mincore_ms=%.2f\n", res_init, total_pages, scan_ms);
	printf("SPARSE_TOUCHED  pages=%zu/%zu (%.1f MiB) mincore_ms=%.2f\n",
		   res_touched, total_pages, (double)res_touched * page_size / (1024.0 * 1024.0), scan_ms);
	printf("SPARSE_SAMPLE   pages=%zu ms=%.2f minflt=%ld hash=%016llx\n",
		   sample_pages, sample_ms, sample_flt, (unsigned long long)h_sample);
	printf("SPARSE_RESHASH  bytes=%.1fMiB ms=%.2f MBps=%.1f minflt=%ld res_after=%zu hash=%016llx\n",
		   (double)res_hashed_bytes / (1024.0 * 1024.0), res_hash_ms,
		   ((double)res_hashed_bytes / (1024.0 * 1024.0)) / (res_hash_ms / 1000.0),
		   res_hash_flt, res_after_res_hash, (unsigned long long)h_res);
	printf("SPARSE_FULLHASH bytes=256.0MiB ms=%.2f MBps=%.1f minflt=%ld res_after=%zu hash=%016llx\n",
		   full_hash_ms, 256.0 / (full_hash_ms / 1000.0),
		   full_hash_flt, res_after_full_hash, (unsigned long long)h_full);
	printf("SPARSE_DONTNEED ms=%.2f res_after=%zu/%zu\n", dontneed_ms, res_after_dontneed, total_pages);

	munmap(base, block_size);
	free(vec);
}

int main(void) {
	printf("=== mem_bench: cold_mix hashing throughput ===\n");
	bench_hash(16);
	bench_hash(64);
	bench_hash(128);
	bench_sparse_256m();
	return 0;
}
