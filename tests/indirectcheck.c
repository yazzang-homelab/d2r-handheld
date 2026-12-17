// Link the host replay with -Wl,--wrap=gpu_execute to exercise indirect dispatch
// on traces containing only direct commands. Compare frames with ordinary replay.
#include "../runtime/nvncmd.h"
#include "../runtime/gpu.h"
#include <stdint.h>
#include <stdio.h>

void __real_gpu_execute(Queue *, unsigned, uint32_t, const uint64_t *);
void __wrap_gpu_execute(Queue *q, unsigned op, uint32_t arg, const uint64_t *p) {
	if (op == OP_DRAW_ARRAYS || op == OP_DRAW_ELEMENTS_INSTANCED) {
		int indexed = op == OP_DRAW_ELEMENTS_INSTANCED;
		uint32_t count = 3, records[3][8] = {0};
		uint32_t *record = records[1];
		record[0] = indexed ? (uint32_t)p[0] : p[0] >> 32;
		record[1] = indexed ? p[0] >> 32 : 1;
		record[2] = indexed ? 2 : (uint32_t)p[0];
		record[3] = indexed ? (uint32_t)p[2] : 0;
		record[4] = indexed ? p[2] >> 32 : 0;
		records[2][0] = records[2][1] = 1; // must be ignored by maxDrawCount
		uint64_t args[] = {indexed ? p[1] - (2ull << (arg >> 8)) : 0, (uintptr_t)records, (uintptr_t)&count, ((uint64_t)sizeof records[0] << 32) | 2};
		__real_gpu_execute(q, indexed ? OP_MULTI_DRAW_ELEMENTS_INDIRECT_COUNT : OP_MULTI_DRAW_ARRAYS_INDIRECT_COUNT, arg, args + !indexed);
		puts(indexed ? "indirect indexed" : "indirect array");
		return;
	}
	if (op != OP_DISPATCH_COMPUTE) {
		__real_gpu_execute(q, op, arg, p);
		return;
	}
	uint32_t groups[] = {(uint32_t)p[0], (uint32_t)(p[0] >> 32), (uint32_t)p[1]};
	uint64_t address = (uintptr_t)groups;
	__real_gpu_execute(q, OP_DISPATCH_COMPUTE_INDIRECT, 0, &address);
	puts("indirect dispatch");
}
