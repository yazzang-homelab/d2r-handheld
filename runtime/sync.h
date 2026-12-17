// Lock and wait primitives that live in a single 32-bit word. The SDK's nn::os objects reserve exactly four
// bytes for each internal critical section and condition variable inside storage the game allocates, so the
// host's pthread objects (48 bytes on AArch64 glibc) cannot be placed there.
#ifndef RUNTIME_SYNC_H
#define RUNTIME_SYNC_H

#define _GNU_SOURCE
#include <errno.h>
#include <limits.h>
#include <linux/futex.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

// Blocks while *word == expected, until woken or until the absolute CLOCK_MONOTONIC deadline (NULL: no
// deadline). Returns false only when the deadline passed. errno is preserved: game code reads it after calls
// that may take a contended lock on the way.
static inline bool futex_wait(_Atomic uint32_t *word, uint32_t expected, const struct timespec *deadline) {
	int saved = errno;
	long r = syscall(SYS_futex, word, FUTEX_WAIT_BITSET | FUTEX_PRIVATE_FLAG, expected, deadline, NULL,
					 FUTEX_BITSET_MATCH_ANY);
	bool timed_out = r == -1 && errno == ETIMEDOUT;
	errno = saved;
	return !timed_out;
}

static inline void futex_wake(_Atomic uint32_t *word, int count) {
	int saved = errno;
	syscall(SYS_futex, word, FUTEX_WAKE | FUTEX_PRIVATE_FLAG, count, NULL, NULL, 0);
	errno = saved;
}

// Critical section states: 0 free, 1 held, 2 held with possible waiters. Zero-filled storage is a free lock,
// which is also what the SDK's own constructor leaves behind.
static inline bool cs_try_enter(_Atomic uint32_t *cs) {
	uint32_t state = 0;
	return atomic_compare_exchange_strong(cs, &state, 1);
}

static inline void cs_enter(_Atomic uint32_t *cs) {
	uint32_t state = 0;
	if (atomic_compare_exchange_strong(cs, &state, 1)) return;
	if (state != 2) state = atomic_exchange(cs, 2);
	while (state != 0) {
		futex_wait(cs, 2, NULL);
		state = atomic_exchange(cs, 2);
	}
}

static inline void cs_leave(_Atomic uint32_t *cs) {
	if (atomic_exchange(cs, 0) == 2) futex_wake(cs, 1);
}

// Condition variable: the word is a wake-up sequence number. Callers change the awaited state while holding
// `cs`, so a signal between the waiter's unlock and its sleep changes the sequence and the sleep returns at once.
// Returns false when the deadline passed; the caller re-checks its predicate either way.
static inline bool cv_wait(_Atomic uint32_t *cv, _Atomic uint32_t *cs, const struct timespec *deadline) {
	uint32_t sequence = atomic_load(cv);
	cs_leave(cs);
	bool woken = futex_wait(cv, sequence, deadline);
	cs_enter(cs);
	return woken;
}

static inline void cv_signal(_Atomic uint32_t *cv) {
	atomic_fetch_add(cv, 1);
	futex_wake(cv, 1);
}

static inline void cv_broadcast(_Atomic uint32_t *cv) {
	atomic_fetch_add(cv, 1);
	futex_wake(cv, INT_MAX);
}

// Absolute CLOCK_MONOTONIC deadline `ns` nanoseconds from now; a negative span is treated as zero.
static inline struct timespec deadline_after(int64_t ns) {
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	if (ns < 0) ns = 0;
	t.tv_sec += ns / 1000000000;
	t.tv_nsec += ns % 1000000000;
	if (t.tv_nsec >= 1000000000) {
		t.tv_nsec -= 1000000000;
		t.tv_sec++;
	}
	return t;
}

#endif
