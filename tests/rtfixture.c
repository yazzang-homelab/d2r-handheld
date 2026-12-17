// Synthetic module that exercises the native runtime (runtime/) the way a game does: through imports, with
// objects in storage of the size the SDK headers give them. fixture_main(mode) runs one group of checks and
// returns 1, or the negated number of the first check that failed. The module also has the three start-up
// entry points of a real game (nninitStartup, DT_INIT, nnMain) for the loader's --run mode.
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define IMPORT(name) __asm__(name)
#define OBJECT(type, size) typedef union { uint64_t align; uint8_t bytes[size]; } type
OBJECT(Thread, 448);
OBJECT(Mutex, 32);
OBJECT(CondVar, 8);
OBJECT(Event, 40);
OBJECT(Semaphore, 40);
OBJECT(RwLock, 48);
OBJECT(MultiWait, 48);
OBJECT(Holder, 64);
OBJECT(Allocator, 56);
typedef struct {
	uint64_t total_available, total_used, total_heap, allocated_heap, program_size, total_stack;
	int32_t thread_count;
} MemoryInfo;
typedef void ThreadFunction(void *);

extern Thread *GetCurrentThread(void) IMPORT("_ZN2nn2os16GetCurrentThreadEv");
extern uint32_t CreateThread(Thread *, ThreadFunction *, void *, void *, size_t, int)
	IMPORT("_ZN2nn2os12CreateThreadEPNS0_10ThreadTypeEPFvPvES3_S3_mi");
extern uint32_t CreateThreadOnCore(Thread *, ThreadFunction *, void *, void *, size_t, int, int)
	IMPORT("_ZN2nn2os12CreateThreadEPNS0_10ThreadTypeEPFvPvES3_S3_mii");
extern void StartThread(Thread *) IMPORT("_ZN2nn2os11StartThreadEPNS0_10ThreadTypeE");
extern void WaitThread(Thread *) IMPORT("_ZN2nn2os10WaitThreadEPNS0_10ThreadTypeE");
extern void DestroyThread(Thread *) IMPORT("_ZN2nn2os13DestroyThreadEPNS0_10ThreadTypeE");
extern void SetThreadName(Thread *, const char *) IMPORT("_ZN2nn2os13SetThreadNameEPNS0_10ThreadTypeEPKc");
extern int ChangeThreadPriority(Thread *, int) IMPORT("_ZN2nn2os20ChangeThreadPriorityEPNS0_10ThreadTypeEi");
extern int GetThreadPriority(const Thread *) IMPORT("_ZN2nn2os17GetThreadPriorityEPKNS0_10ThreadTypeE");
extern uint64_t GetThreadId(const Thread *) IMPORT("_ZN2nn2os11GetThreadIdEPKNS0_10ThreadTypeE");
extern uint64_t GetThreadAvailableCoreMask(void) IMPORT("_ZN2nn2os26GetThreadAvailableCoreMaskEv");
extern void GetThreadCoreMask(int *, uint64_t *, const Thread *) IMPORT("_ZN2nn2os17GetThreadCoreMaskEPiPmPKNS0_10ThreadTypeE");
extern void SetThreadCoreMask(Thread *, int, uint64_t) IMPORT("_ZN2nn2os17SetThreadCoreMaskEPNS0_10ThreadTypeEim");
extern void SleepThread(int64_t) IMPORT("_ZN2nn2os11SleepThreadENS_8TimeSpanE");
extern int64_t GetSystemTick(void) IMPORT("_ZN2nn2os13GetSystemTickEv");
extern int64_t GetSystemTickFrequency(void) IMPORT("_ZN2nn2os22GetSystemTickFrequencyEv");
extern int64_t ConvertToTimeSpan(int64_t) IMPORT("_ZN2nn2os17ConvertToTimeSpanENS0_4TickE");
extern int GetHostArgc(void) IMPORT("_ZN2nn2os11GetHostArgcEv");
extern char **GetHostArgv(void) IMPORT("_ZN2nn2os11GetHostArgvEv");

extern void InitializeMutex(Mutex *, bool, int) IMPORT("_ZN2nn2os15InitializeMutexEPNS0_9MutexTypeEbi");
extern void LockMutex(Mutex *) IMPORT("_ZN2nn2os9LockMutexEPNS0_9MutexTypeE");
extern bool TryLockMutex(Mutex *) IMPORT("_ZN2nn2os12TryLockMutexEPNS0_9MutexTypeE");
extern void UnlockMutex(Mutex *) IMPORT("_ZN2nn2os11UnlockMutexEPNS0_9MutexTypeE");
extern bool IsMutexLockedByCurrentThread(const Mutex *) IMPORT("_ZN2nn2os28IsMutexLockedByCurrentThreadEPKNS0_9MutexTypeE");

extern void InitializeConditionVariable(CondVar *) IMPORT("_ZN2nn2os27InitializeConditionVariableEPNS0_21ConditionVariableTypeE");
extern void SignalConditionVariable(CondVar *) IMPORT("_ZN2nn2os23SignalConditionVariableEPNS0_21ConditionVariableTypeE");
extern void BroadcastConditionVariable(CondVar *) IMPORT("_ZN2nn2os26BroadcastConditionVariableEPNS0_21ConditionVariableTypeE");
extern void WaitConditionVariable(CondVar *, Mutex *)
	IMPORT("_ZN2nn2os21WaitConditionVariableEPNS0_21ConditionVariableTypeEPNS0_9MutexTypeE");
extern int TimedWaitConditionVariable(CondVar *, Mutex *, int64_t)
	IMPORT("_ZN2nn2os26TimedWaitConditionVariableEPNS0_21ConditionVariableTypeEPNS0_9MutexTypeENS_8TimeSpanE");

extern void InitializeEvent(Event *, bool, int) IMPORT("_ZN2nn2os15InitializeEventEPNS0_9EventTypeEbNS0_14EventClearModeE");
extern void SignalEvent(Event *) IMPORT("_ZN2nn2os11SignalEventEPNS0_9EventTypeE");
extern void ClearEvent(Event *) IMPORT("_ZN2nn2os10ClearEventEPNS0_9EventTypeE");
extern void WaitEvent(Event *) IMPORT("_ZN2nn2os9WaitEventEPNS0_9EventTypeE");
extern bool TryWaitEvent(Event *) IMPORT("_ZN2nn2os12TryWaitEventEPNS0_9EventTypeE");
extern bool TimedWaitEvent(Event *, int64_t) IMPORT("_ZN2nn2os14TimedWaitEventEPNS0_9EventTypeENS_8TimeSpanE");

extern void InitializeSemaphore(Semaphore *, int, int) IMPORT("_ZN2nn2os19InitializeSemaphoreEPNS0_13SemaphoreTypeEii");
extern void AcquireSemaphore(Semaphore *) IMPORT("_ZN2nn2os16AcquireSemaphoreEPNS0_13SemaphoreTypeE");
extern bool TryAcquireSemaphore(Semaphore *) IMPORT("_ZN2nn2os19TryAcquireSemaphoreEPNS0_13SemaphoreTypeE");
extern bool TimedAcquireSemaphore(Semaphore *, int64_t) IMPORT("_ZN2nn2os21TimedAcquireSemaphoreEPNS0_13SemaphoreTypeENS_8TimeSpanE");
extern void ReleaseSemaphore(Semaphore *) IMPORT("_ZN2nn2os16ReleaseSemaphoreEPNS0_13SemaphoreTypeE");
extern void ReleaseSemaphoreCount(Semaphore *, int) IMPORT("_ZN2nn2os16ReleaseSemaphoreEPNS0_13SemaphoreTypeEi");

extern void InitializeReaderWriterLock(RwLock *) IMPORT("_ZN2nn2os26InitializeReaderWriterLockEPNS0_20ReaderWriterLockTypeE");
extern void AcquireReadLock(RwLock *) IMPORT("_ZN2nn2os15AcquireReadLockEPNS0_20ReaderWriterLockTypeE");
extern void ReleaseReadLock(RwLock *) IMPORT("_ZN2nn2os15ReleaseReadLockEPNS0_20ReaderWriterLockTypeE");
extern void AcquireWriteLock(RwLock *) IMPORT("_ZN2nn2os16AcquireWriteLockEPNS0_20ReaderWriterLockTypeE");
extern void ReleaseWriteLock(RwLock *) IMPORT("_ZN2nn2os16ReleaseWriteLockEPNS0_20ReaderWriterLockTypeE");

extern void InitializeMultiWait(MultiWait *) IMPORT("_ZN2nn2os19InitializeMultiWaitEPNS0_13MultiWaitTypeE");
extern void InitializeMultiWaitHolderEvent(Holder *, Event *)
	IMPORT("_ZN2nn2os25InitializeMultiWaitHolderEPNS0_19MultiWaitHolderTypeEPNS0_9EventTypeE");
extern void InitializeMultiWaitHolderThread(Holder *, Thread *)
	IMPORT("_ZN2nn2os25InitializeMultiWaitHolderEPNS0_19MultiWaitHolderTypeEPNS0_10ThreadTypeE");
extern void LinkMultiWaitHolder(MultiWait *, Holder *)
	IMPORT("_ZN2nn2os19LinkMultiWaitHolderEPNS0_13MultiWaitTypeEPNS0_19MultiWaitHolderTypeE");
extern void UnlinkMultiWaitHolder(Holder *) IMPORT("_ZN2nn2os21UnlinkMultiWaitHolderEPNS0_19MultiWaitHolderTypeE");
extern uintptr_t GetMultiWaitHolderUserData(const Holder *) IMPORT("_ZN2nn2os26GetMultiWaitHolderUserDataEPKNS0_19MultiWaitHolderTypeE");
extern void SetMultiWaitHolderUserData(Holder *, uintptr_t) IMPORT("_ZN2nn2os26SetMultiWaitHolderUserDataEPNS0_19MultiWaitHolderTypeEm");
extern Holder *WaitAny(MultiWait *) IMPORT("_ZN2nn2os7WaitAnyEPNS0_13MultiWaitTypeE");
extern Holder *TimedWaitAny(MultiWait *, int64_t) IMPORT("_ZN2nn2os12TimedWaitAnyEPNS0_13MultiWaitTypeENS_8TimeSpanE");

extern void QueryMemoryInfo(MemoryInfo *) IMPORT("_ZN2nn2os15QueryMemoryInfoEPNS0_10MemoryInfoE");
extern uint32_t SetMemoryHeapSize(size_t) IMPORT("_ZN2nn2os17SetMemoryHeapSizeEm");
extern uint32_t AllocateMemoryBlock(uintptr_t *, size_t) IMPORT("_ZN2nn2os19AllocateMemoryBlockEPmm");
extern void SetMemoryAllocatorForThreadLocal(void *(*)(size_t, size_t), void (*)(void *, size_t))
	IMPORT("_ZN2nn2os32SetMemoryAllocatorForThreadLocalEPFPvmmEPFvS1_mE");
extern void AllocatorConstruct(Allocator *) IMPORT("_ZN2nn3mem17StandardAllocatorC1Ev");
extern void AllocatorInitialize(Allocator *, void *, size_t) IMPORT("_ZN2nn3mem17StandardAllocator10InitializeEPvm");
extern void *Allocate(Allocator *, size_t) IMPORT("_ZN2nn3mem17StandardAllocator8AllocateEm");
extern void *AllocateAligned(Allocator *, size_t, size_t) IMPORT("_ZN2nn3mem17StandardAllocator8AllocateEmm");
extern void Free(Allocator *, void *) IMPORT("_ZN2nn3mem17StandardAllocator4FreeEPv");
extern void *Reallocate(Allocator *, void *, size_t) IMPORT("_ZN2nn3mem17StandardAllocator10ReallocateEPvm");
extern size_t GetSizeOf(const Allocator *, const void *) IMPORT("_ZNK2nn3mem17StandardAllocator9GetSizeOfEPKv");
extern size_t GetTotalFreeSize(const Allocator *) IMPORT("_ZNK2nn3mem17StandardAllocator16GetTotalFreeSizeEv");

extern void AbortImpl(const char *, const char *, const char *, int) IMPORT("_ZN2nn4diag6detail9AbortImplEPKcS3_S3_i")
	__attribute__((noreturn));
extern int __nnmusl_init_dso(void *, void *, const uint8_t *, const uint8_t *, uintptr_t, const uint8_t *,
							 const uint8_t *, const uint8_t *, uintptr_t, const uint8_t *);
extern int printf(const char *, ...);
extern int snprintf(char *, size_t, const char *, ...);
extern int strcmp(const char *, const char *);
extern void *memset(void *, int, size_t);
extern void *memcpy(void *, const void *, size_t);
extern char *strdup(const char *);
extern long strtol(const char *, char **, int);
extern float sqrtf(float);
extern void qsort(void *, size_t, size_t, int (*)(const void *, const void *));
extern int setjmp(uint64_t *);
extern void longjmp(uint64_t *, int) __attribute__((noreturn));
extern int pthread_mutex_init(void *, const void *);
extern int pthread_mutex_lock(void *);
extern int pthread_mutex_unlock(void *);

#define CHECK(n, condition) do { if (!(condition)) return -(n); } while (0)
#define MS 1000000LL
#define TICKS_PER_MS 19200
#define CANARY 0x5a5aa5a5c3c33c3cull
#define THREADS 4

// Each object the runtime writes to is followed by a canary: the runtime must stay inside the SDK's size.
static struct { Thread thread; uint64_t canary; } threads[THREADS];
static struct { Mutex mutex; uint64_t canary; } m;
static struct { CondVar cv; uint64_t canary; } c;
static struct { Event event; uint64_t canary; } e, done;
static struct { Semaphore semaphore; uint64_t canary; } s;
static struct { RwLock lock; uint64_t canary; } rw;
static struct { MultiWait wait; uint64_t canary; } mw;
static struct { Holder holder; uint64_t canary; } holders[3];
static struct { Allocator allocator; uint64_t canary; } heap;
static uint8_t stacks[THREADS][0x4000];
static volatile long shared, shared2, mismatches;
static volatile int flag;

static void arm_canaries(void) {
	for (int i = 0; i < THREADS; i++) threads[i].canary = CANARY;
	for (int i = 0; i < 3; i++) holders[i].canary = CANARY;
	m.canary = c.canary = e.canary = done.canary = s.canary = rw.canary = mw.canary = heap.canary = CANARY;
}

static bool canaries_intact(void) {
	for (int i = 0; i < THREADS; i++)
		if (threads[i].canary != CANARY) return false;
	for (int i = 0; i < 3; i++)
		if (holders[i].canary != CANARY) return false;
	return m.canary == CANARY && c.canary == CANARY && e.canary == CANARY && done.canary == CANARY &&
		   s.canary == CANARY && rw.canary == CANARY && mw.canary == CANARY && heap.canary == CANARY;
}

static void spawn(int i, ThreadFunction *function, void *argument) {
	CreateThread(&threads[i].thread, function, argument, stacks[i], sizeof stacks[i], 44);
	StartThread(&threads[i].thread);
}

static void join(int i) {
	WaitThread(&threads[i].thread);
	DestroyThread(&threads[i].thread);
}

static int64_t elapsed_ms(int64_t since) {
	return (GetSystemTick() - since) / TICKS_PER_MS;
}

// --- 0: mutex ---

static void locked_increment(void *argument) {
	(void)argument;
	for (int i = 0; i < 20000; i++) {
		LockMutex(&m.mutex);
		shared = shared + 1;
		UnlockMutex(&m.mutex);
	}
}

static void try_lock(void *result) {
	bool locked = TryLockMutex(&m.mutex);
	if (locked) UnlockMutex(&m.mutex);
	*(volatile int *)result = locked;
}

static int try_lock_from_other_thread(void) {
	volatile int result = -1;
	spawn(0, try_lock, (void *)&result);
	join(0);
	return result;
}

static int test_mutex(void) {
	InitializeMutex(&m.mutex, true, 0);
	for (int i = 0; i < THREADS; i++) spawn(i, locked_increment, NULL);
	for (int i = 0; i < THREADS; i++) join(i);
	CHECK(1, shared == THREADS * 20000);
	CHECK(2, !IsMutexLockedByCurrentThread(&m.mutex));
	LockMutex(&m.mutex);
	LockMutex(&m.mutex); // recursive: must not block
	CHECK(3, IsMutexLockedByCurrentThread(&m.mutex));
	CHECK(4, try_lock_from_other_thread() == 0);
	UnlockMutex(&m.mutex);
	CHECK(5, try_lock_from_other_thread() == 0); // one level is still held
	UnlockMutex(&m.mutex);
	CHECK(6, !IsMutexLockedByCurrentThread(&m.mutex));
	CHECK(7, try_lock_from_other_thread() == 1);
	CHECK(8, TryLockMutex(&m.mutex) && TryLockMutex(&m.mutex));
	return 1;
}

// --- 1: event ---

static void wait_then_report(void *argument) {
	(void)argument;
	WaitEvent(&e.event);
	flag = 1;
	SignalEvent(&done.event);
}

static void signal_after_delay(void *argument) {
	(void)argument;
	SleepThread(20 * MS);
	SignalEvent(&e.event);
}

static int test_event(void) {
	InitializeEvent(&e.event, false, 1);
	CHECK(1, !TryWaitEvent(&e.event));
	SignalEvent(&e.event);
	CHECK(2, TryWaitEvent(&e.event));
	CHECK(3, !TryWaitEvent(&e.event)); // auto-clear: the first wait consumed the signal

	InitializeEvent(&done.event, false, 0);
	SignalEvent(&done.event);
	CHECK(4, TryWaitEvent(&done.event) && TryWaitEvent(&done.event)); // manual-clear: stays signaled
	ClearEvent(&done.event);
	CHECK(5, !TryWaitEvent(&done.event));
	InitializeEvent(&done.event, true, 0);
	CHECK(6, TryWaitEvent(&done.event)); // initially signaled
	ClearEvent(&done.event);

	int64_t start = GetSystemTick();
	CHECK(7, !TimedWaitEvent(&e.event, 30 * MS));
	CHECK(8, elapsed_ms(start) >= 30);
	CHECK(9, !TimedWaitEvent(&e.event, 0));

	spawn(0, wait_then_report, NULL);
	SleepThread(20 * MS);
	CHECK(10, flag == 0); // still blocked
	SignalEvent(&e.event);
	WaitEvent(&done.event);
	CHECK(11, flag == 1);
	join(0);

	spawn(0, signal_after_delay, NULL);
	CHECK(12, TimedWaitEvent(&e.event, 10000 * MS));
	join(0);
	return 1;
}

// --- 2: semaphore ---

static void consume(void *argument) {
	(void)argument;
	for (int i = 0; i < 100; i++) {
		AcquireSemaphore(&s.semaphore);
		shared = shared + 1;
	}
}

static int test_semaphore(void) {
	InitializeSemaphore(&s.semaphore, 2, 1000);
	CHECK(1, TryAcquireSemaphore(&s.semaphore) && TryAcquireSemaphore(&s.semaphore));
	CHECK(2, !TryAcquireSemaphore(&s.semaphore));
	int64_t start = GetSystemTick();
	CHECK(3, !TimedAcquireSemaphore(&s.semaphore, 20 * MS));
	CHECK(4, elapsed_ms(start) >= 20);
	ReleaseSemaphoreCount(&s.semaphore, 3);
	CHECK(5, TimedAcquireSemaphore(&s.semaphore, 0) && TryAcquireSemaphore(&s.semaphore) && TryAcquireSemaphore(&s.semaphore));
	CHECK(6, !TryAcquireSemaphore(&s.semaphore));
	spawn(0, consume, NULL);
	for (int i = 0; i < 100; i++) ReleaseSemaphore(&s.semaphore);
	join(0);
	CHECK(7, shared == 100);
	CHECK(8, !TryAcquireSemaphore(&s.semaphore));
	return 1;
}

// --- 3: condition variable ---

static void wait_for_flag(void *argument) {
	(void)argument;
	LockMutex(&m.mutex);
	while (!flag) WaitConditionVariable(&c.cv, &m.mutex);
	shared = shared + 1;
	UnlockMutex(&m.mutex);
}

static int test_condition_variable(void) {
	InitializeMutex(&m.mutex, false, 0);
	InitializeConditionVariable(&c.cv);
	LockMutex(&m.mutex);
	int64_t start = GetSystemTick();
	CHECK(1, TimedWaitConditionVariable(&c.cv, &m.mutex, 20 * MS) == 0); // 0: timed out
	CHECK(2, elapsed_ms(start) >= 20);
	CHECK(3, IsMutexLockedByCurrentThread(&m.mutex)); // the wait re-acquires the mutex
	UnlockMutex(&m.mutex);

	for (int i = 0; i < 3; i++) spawn(i, wait_for_flag, NULL);
	SleepThread(20 * MS);
	LockMutex(&m.mutex);
	CHECK(4, shared == 0);
	flag = 1;
	BroadcastConditionVariable(&c.cv);
	UnlockMutex(&m.mutex);
	for (int i = 0; i < 3; i++) join(i);
	CHECK(5, shared == 3);

	flag = 0;
	spawn(0, wait_for_flag, NULL);
	SleepThread(20 * MS);
	LockMutex(&m.mutex);
	flag = 1;
	SignalConditionVariable(&c.cv);
	UnlockMutex(&m.mutex);
	join(0);
	CHECK(6, shared == 4);
	return 1;
}

// --- 4: reader-writer lock ---

static void write_pairs(void *argument) {
	(void)argument;
	for (int i = 0; i < 5000; i++) {
		AcquireWriteLock(&rw.lock);
		shared = shared + 1;
		shared2 = shared2 + 1;
		ReleaseWriteLock(&rw.lock);
	}
}

static void read_pairs(void *argument) {
	(void)argument;
	for (int i = 0; i < 5000; i++) {
		AcquireReadLock(&rw.lock);
		if (shared != shared2) mismatches = mismatches + 1;
		ReleaseReadLock(&rw.lock);
	}
}

static void write_once(void *argument) {
	(void)argument;
	AcquireWriteLock(&rw.lock);
	flag = 1;
	ReleaseWriteLock(&rw.lock);
}

static void read_once(void *argument) {
	(void)argument;
	AcquireReadLock(&rw.lock);
	flag = 2;
	ReleaseReadLock(&rw.lock);
}

static int test_reader_writer_lock(void) {
	InitializeReaderWriterLock(&rw.lock);
	spawn(0, write_pairs, NULL);
	spawn(1, write_pairs, NULL);
	spawn(2, read_pairs, NULL);
	spawn(3, read_pairs, NULL);
	for (int i = 0; i < THREADS; i++) join(i);
	CHECK(1, shared == 10000 && shared2 == 10000);
	CHECK(2, mismatches == 0); // no reader ever ran inside a writer's update

	AcquireReadLock(&rw.lock);
	spawn(0, read_once, NULL); // readers share the lock
	join(0);
	CHECK(3, flag == 2);
	ReleaseReadLock(&rw.lock);

	flag = 0;
	AcquireWriteLock(&rw.lock);
	AcquireWriteLock(&rw.lock); // recursive
	AcquireReadLock(&rw.lock);	// the write owner may also read
	ReleaseWriteLock(&rw.lock);
	ReleaseWriteLock(&rw.lock);
	spawn(0, write_once, NULL);
	SleepThread(20 * MS);
	CHECK(4, flag == 0); // the owner's read lock still excludes other writers
	ReleaseReadLock(&rw.lock);
	join(0);
	CHECK(5, flag == 1);
	return 1;
}

// --- 5: multi-wait ---

static void sleep_briefly(void *argument) {
	(void)argument;
	SleepThread(20 * MS);
}

static int test_multi_wait(void) {
	InitializeEvent(&e.event, false, 1);
	InitializeEvent(&done.event, false, 0);
	CreateThread(&threads[0].thread, sleep_briefly, NULL, stacks[0], sizeof stacks[0], 44);
	InitializeMultiWait(&mw.wait);
	InitializeMultiWaitHolderEvent(&holders[0].holder, &e.event);
	InitializeMultiWaitHolderEvent(&holders[1].holder, &done.event);
	InitializeMultiWaitHolderThread(&holders[2].holder, &threads[0].thread);
	for (int i = 0; i < 3; i++) {
		SetMultiWaitHolderUserData(&holders[i].holder, 100 + (uintptr_t)i);
		LinkMultiWaitHolder(&mw.wait, &holders[i].holder);
	}
	int64_t start = GetSystemTick();
	CHECK(1, TimedWaitAny(&mw.wait, 20 * MS) == NULL);
	CHECK(2, elapsed_ms(start) >= 20);

	SignalEvent(&done.event);
	Holder *h = WaitAny(&mw.wait);
	CHECK(3, h == &holders[1].holder && GetMultiWaitHolderUserData(h) == 101);
	CHECK(4, TryWaitEvent(&done.event)); // waiting on the holder does not consume the signal
	ClearEvent(&done.event);

	SignalEvent(&e.event);
	SignalEvent(&done.event);
	CHECK(5, WaitAny(&mw.wait) == &holders[0].holder); // the first linked holder wins
	UnlinkMultiWaitHolder(&holders[0].holder);
	CHECK(6, WaitAny(&mw.wait) == &holders[1].holder);
	UnlinkMultiWaitHolder(&holders[1].holder);

	CHECK(7, TimedWaitAny(&mw.wait, 0) == NULL); // the thread has not been started
	StartThread(&threads[0].thread);
	CHECK(8, WaitAny(&mw.wait) == &holders[2].holder); // blocks until the thread exits
	UnlinkMultiWaitHolder(&holders[2].holder);
	join(0);
	return 1;
}

// --- 6: thread-local storage ---

static uint8_t *thread_pointer(void) {
	uint8_t *tp;
	__asm__("mrs %0, tpidr_el0" : "=r"(tp));
	return tp;
}

// TLS image as a linker would lay it out: 8 initialised bytes, then zero-initialised space up to 64 bytes.
static const uint8_t tls_image[64] = {0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77, 0x88};
#define TLS_INITIALISED 8

static int register_tls(void) {
	return __nnmusl_init_dso((void *)tls_image, NULL, tls_image, tls_image + TLS_INITIALISED, 1, tls_image + 8,
							 tls_image + TLS_INITIALISED, tls_image + sizeof tls_image, 8,
							 tls_image + TLS_INITIALISED + 8);
}

// The module's block starts 16 bytes after the thread pointer.
static void check_fresh_tls(void *result) {
	uint8_t *block = thread_pointer() + 16;
	int ok = 1;
	for (size_t i = 0; i < sizeof tls_image; i++) ok &= block[i] == tls_image[i];
	block[0] = 0xee;
	*(volatile int *)result = ok;
}

static int test_tls(void) {
	uint8_t *block = thread_pointer() + 16;
	CHECK(1, register_tls() == 2);
	volatile int result = 0;
	check_fresh_tls((void *)&result);
	CHECK(2, result == 1);
	CHECK(3, block[0] == 0xee);
	block[TLS_INITIALISED] = 0x99;
	for (int round = 0; round < 2; round++) {
		result = 0;
		spawn(0, check_fresh_tls, (void *)&result);
		join(0);
		CHECK(4 + round, result == 1); // every thread starts from the image, whatever others wrote
	}
	CHECK(6, block[0] == 0xee && block[TLS_INITIALISED] == 0x99);
	return 1;
}

// --- 7: ticks ---

static int test_ticks(void) {
	CHECK(1, GetSystemTickFrequency() == 19200000);
	CHECK(2, ConvertToTimeSpan(19200000) == 1000 * MS && ConvertToTimeSpan(19200) == MS);
	CHECK(3, ConvertToTimeSpan(19200000LL * 86400 * 365) == 1000 * MS * 86400 * 365); // no overflow over a year
	int64_t start = GetSystemTick();
	SleepThread(50 * MS);
	int64_t ms = elapsed_ms(start);
	CHECK(4, ms >= 50 && ms < 2000);
	start = GetSystemTick();
	SleepThread(0);
	CHECK(5, elapsed_ms(start) < 20);
	return 1;
}

// --- 8: memory ---

static void *thread_local_allocate(size_t size, size_t alignment) {
	return AllocateAligned(&heap.allocator, size, alignment);
}

static void thread_local_free(void *p, size_t size) {
	(void)size;
	Free(&heap.allocator, p);
}

// The game's own nninitStartup, step for step.
static int set_up_heap(void) {
	MemoryInfo info;
	QueryMemoryInfo(&info);
	size_t size = info.total_available & ~(size_t)0x1fffff;
	CHECK(1, size >= ((size_t)1 << 30));
	while (SetMemoryHeapSize(size) != 0) size -= 0x200000;
	CHECK(2, size > 0 && size + info.program_size <= info.total_available);
	uintptr_t block = 0;
	CHECK(3, AllocateMemoryBlock(&block, size) == 0 && block != 0 && block % 0x200000 == 0);
	CHECK(4, AllocateMemoryBlock(&block, 0x200000) != 0); // the heap is used up
	AllocatorConstruct(&heap.allocator);
	AllocatorInitialize(&heap.allocator, (void *)block, size);
	SetMemoryAllocatorForThreadLocal(thread_local_allocate, thread_local_free);
	QueryMemoryInfo(&info);
	CHECK(5, info.total_heap == size && info.allocated_heap == size && info.thread_count == 1);
	return 1;
}

static int test_memory(void) {
	int r = set_up_heap();
	if (r != 1) return r;
	size_t free_before = GetTotalFreeSize(&heap.allocator);
	uint8_t *p = Allocate(&heap.allocator, 100);
	CHECK(10, p != NULL && (uintptr_t)p % 16 == 0 && GetSizeOf(&heap.allocator, p) >= 100);
	for (int i = 0; i < 100; i++) p[i] = (uint8_t)i;
	uint8_t *big = Reallocate(&heap.allocator, p, 0x300000);
	CHECK(11, big != NULL && GetSizeOf(&heap.allocator, big) >= 0x300000);
	for (int i = 0; i < 100; i++) CHECK(12, big[i] == (uint8_t)i);
	memset(big, 0xab, 0x300000);
	size_t free_during = GetTotalFreeSize(&heap.allocator);
	CHECK(13, free_during <= free_before - 0x300000 + 0x10000 && free_during > 0);
	CHECK(14, Reallocate(&heap.allocator, big, 0) == NULL); // frees
	CHECK(15, GetTotalFreeSize(&heap.allocator) >= free_during + 0x200000);
	for (size_t alignment = 32; alignment <= 0x10000; alignment *= 2) {
		void *aligned = AllocateAligned(&heap.allocator, 24, alignment);
		CHECK(16, aligned != NULL && (uintptr_t)aligned % alignment == 0);
		Free(&heap.allocator, aligned);
	}
	CHECK(17, Reallocate(&heap.allocator, NULL, (size_t)1 << 63) == NULL);
	uint8_t *fresh = Reallocate(&heap.allocator, NULL, 64); // a null pointer makes it an allocation
	CHECK(18, fresh != NULL);
	Free(&heap.allocator, fresh);
	Free(&heap.allocator, NULL);
	char *copy = strdup("allocated by the host C library");
	CHECK(19, GetSizeOf(&heap.allocator, copy) >= 32);
	Free(&heap.allocator, copy); // the game frees such memory through its own allocator
	// Blocks as large as the game's graphics memory pools: six of 512 MB are more than the device has, and
	// each is address space only until it is written.
	enum { POOLS = 6 };
	uint8_t *pools[POOLS];
	size_t pool_size = 0x20000000, free_with_none = GetTotalFreeSize(&heap.allocator);
	for (int i = 0; i < POOLS; i++) {
		pools[i] = AllocateAligned(&heap.allocator, pool_size, 0x100000);
		CHECK(30, pools[i] != NULL && (uintptr_t)pools[i] % 0x100000 == 0 && GetSizeOf(&heap.allocator, pools[i]) == pool_size);
		pools[i][0] = (uint8_t)(i + 1), pools[i][pool_size - 1] = (uint8_t)(i + 101);
	}
	for (int i = 0; i < POOLS; i++) CHECK(31, pools[i][0] == i + 1 && pools[i][pool_size - 1] == i + 101 && pools[i][4096] == 0);
	CHECK(32, GetTotalFreeSize(&heap.allocator) <= free_with_none - POOLS * pool_size + 0x10000);
	// Growing an ordinary block into a large one and shrinking it back keeps what it holds.
	uint8_t *grown = Allocate(&heap.allocator, 64);
	memset(grown, 0x5c, 64);
	grown = Reallocate(&heap.allocator, grown, 0x2000000);
	CHECK(33, grown != NULL && grown[0] == 0x5c && grown[63] == 0x5c && GetSizeOf(&heap.allocator, grown) == 0x2000000);
	grown[0x1ffffff] = 0x77;
	grown = Reallocate(&heap.allocator, grown, 32);
	CHECK(34, grown != NULL && grown[0] == 0x5c && grown[31] == 0x5c && GetSizeOf(&heap.allocator, grown) < 0x1000000);
	Free(&heap.allocator, grown);
	for (int i = 0; i < POOLS; i++) Free(&heap.allocator, pools[i]);
	CHECK(35, GetTotalFreeSize(&heap.allocator) >= free_with_none - 0x10000);
	// Released blocks leave room for new ones, many times over.
	for (int i = 0; i < 200; i++) {
		uint8_t *again = Allocate(&heap.allocator, pool_size);
		CHECK(36, again != NULL && again[0] == 0);
		again[0] = 1;
		Free(&heap.allocator, again);
	}
	return 1;
}

// --- 9: thread properties ---

static void record_identity(void *out) {
	Thread *self = GetCurrentThread();
	((volatile uint64_t *)out)[0] = (uint64_t)(uintptr_t)self;
	((volatile uint64_t *)out)[1] = GetThreadId(self);
}

static int test_thread_properties(void) {
	Thread *self = GetCurrentThread();
	CHECK(1, self != NULL && GetThreadPriority(self) == 44);
	CHECK(2, GetThreadAvailableCoreMask() == 0x7);
	SetThreadCoreMask(self, -1, 0x7);
	int core = 5;
	uint64_t mask = 0;
	GetThreadCoreMask(&core, &mask, self);
	CHECK(3, core == -1 && mask == 0x7);
	GetThreadCoreMask(NULL, NULL, self); // both outputs are optional
	CHECK(4, ChangeThreadPriority(self, 30) == 44 && GetThreadPriority(self) == 30);

	volatile uint64_t identity[THREADS][2];
	for (int i = 0; i < THREADS; i++) {
		CHECK(5, CreateThreadOnCore(&threads[i].thread, record_identity, (void *)identity[i], stacks[i], sizeof stacks[i], 40 + i, i % 3) == 0);
		SetThreadName(&threads[i].thread, "a thread name longer than the thirty-two bytes the SDK keeps");
		GetThreadCoreMask(&core, &mask, &threads[i].thread);
		CHECK(6, core == i % 3 && mask == 1ull << (i % 3) && GetThreadPriority(&threads[i].thread) == 40 + i);
		StartThread(&threads[i].thread);
	}
	for (int i = 0; i < THREADS; i++) join(i);
	for (int i = 0; i < THREADS; i++) {
		CHECK(7, identity[i][0] == (uint64_t)(uintptr_t)&threads[i].thread); // GetCurrentThread inside the thread
		CHECK(8, identity[i][1] != GetThreadId(self));
		for (int j = 0; j < i; j++) CHECK(9, identity[i][1] != identity[j][1]);
	}
	CHECK(10, GetCurrentThread() == self);
	return 1;
}

// --- 10: C library ---

static int compare_ints(const void *a, const void *b) {
	return *(const int *)a - *(const int *)b;
}

static int test_libc(void) {
	char text[64];
	CHECK(1, snprintf(text, sizeof text, "%s-%d-%5.2f-%llx", "brick", -42, 3.14159, 0xdeadbeefcafeull) == 28);
	CHECK(2, strcmp(text, "brick--42- 3.14-deadbeefcafe") == 0);
	int values[] = {5, -1, 9, 3, 0};
	qsort(values, 5, sizeof values[0], compare_ints);
	CHECK(3, values[0] == -1 && values[1] == 0 && values[4] == 9);
	char *end;
	CHECK(4, strtol("0x7fz", &end, 16) == 0x7f && *end == 'z');
	CHECK(5, sqrtf(16.0f) == 4.0f);

	// musl's jmp_buf is 39 words; the canary sits right behind it.
	static struct { uint64_t env[39]; uint64_t canary; } jump = {.canary = CANARY};
	volatile int passes = 0;
	int value = setjmp(jump.env);
	passes = passes + 1;
	if (value == 0) longjmp(jump.env, 7);
	CHECK(6, value == 7 && passes == 2 && jump.canary == CANARY);

	// musl's pthread_mutex_t is 40 bytes; the host's is larger and must not be written into this storage.
	static struct { uint64_t mutex[5]; uint64_t canary; } pm = {.mutex = {1, 2, 3, 4, 5}, .canary = CANARY};
	CHECK(7, pthread_mutex_init(pm.mutex, NULL) == 0 && pthread_mutex_lock(pm.mutex) == 0);
	CHECK(8, pthread_mutex_unlock(pm.mutex) == 0 && pthread_mutex_lock(pm.mutex) == 0 && pthread_mutex_unlock(pm.mutex) == 0);
	CHECK(9, pm.canary == CANARY);
	return 1;
}

// --- 12: nn::fs ---
// The loader is started with --rom/--save/--temp; tests/run.sh puts data/hello.txt (HELLO below) in the ROM
// directory and leaves the other two for the runtime to create.

#define HELLO "romfile-0123456789"
#define FS(description) (((uint32_t)(description) << 9) | 2u)
typedef struct {
	char name[769];
	uint8_t pad0[3];
	int8_t type;
	uint8_t pad1[3];
	int64_t size;
} DirEntry;
_Static_assert(sizeof(DirEntry) == 0x310, "DirEntry layout");

extern uint32_t QueryMountRomCacheSize(size_t *) IMPORT("_ZN2nn2fs22QueryMountRomCacheSizeEPm");
extern uint32_t MountRom(const char *, void *, size_t) IMPORT("_ZN2nn2fs8MountRomEPKcPvm");
extern uint32_t MountTemporaryStorage(const char *) IMPORT("_ZN2nn2fs21MountTemporaryStorageEPKc");
extern uint32_t EnsureSaveData(const void *) IMPORT("_ZN2nn2fs14EnsureSaveDataERKNS_7account3UidE");
extern uint32_t MountSaveData(const char *, const void *) IMPORT("_ZN2nn2fs13MountSaveDataEPKcRKNS_7account3UidE");
extern void Unmount(const char *) IMPORT("_ZN2nn2fs7UnmountEPKc");
extern uint32_t Commit(const char *) IMPORT("_ZN2nn2fs6CommitEPKc");
extern uint32_t GetEntryType(int32_t *, const char *) IMPORT("_ZN2nn2fs12GetEntryTypeEPNS0_18DirectoryEntryTypeEPKc");
extern uint32_t CreateFile(const char *, int64_t) IMPORT("_ZN2nn2fs10CreateFileEPKcl");
extern uint32_t DeleteFile(const char *) IMPORT("_ZN2nn2fs10DeleteFileEPKc");
extern uint32_t RenameFile(const char *, const char *) IMPORT("_ZN2nn2fs10RenameFileEPKcS2_");
extern uint32_t CreateDirectory(const char *) IMPORT("_ZN2nn2fs15CreateDirectoryEPKc");
extern uint32_t DeleteDirectoryRecursively(const char *) IMPORT("_ZN2nn2fs26DeleteDirectoryRecursivelyEPKc");
extern uint32_t OpenFile(void **, const char *, int) IMPORT("_ZN2nn2fs8OpenFileEPNS0_10FileHandleEPKci");
extern void CloseFile(void *) IMPORT("_ZN2nn2fs9CloseFileENS0_10FileHandleE");
extern int GetFileOpenMode(void *) IMPORT("_ZN2nn2fs15GetFileOpenModeENS0_10FileHandleE");
extern uint32_t GetFileSize(int64_t *, void *) IMPORT("_ZN2nn2fs11GetFileSizeEPlNS0_10FileHandleE");
extern uint32_t SetFileSize(void *, int64_t) IMPORT("_ZN2nn2fs11SetFileSizeENS0_10FileHandleEl");
extern uint32_t ReadFile(size_t *, void *, int64_t, void *, size_t) IMPORT("_ZN2nn2fs8ReadFileEPmNS0_10FileHandleElPvm");
extern uint32_t WriteFile(void *, int64_t, const void *, size_t, const int32_t *)
	IMPORT("_ZN2nn2fs9WriteFileENS0_10FileHandleElPKvmRKNS0_11WriteOptionE");
extern uint32_t FlushFile(void *) IMPORT("_ZN2nn2fs9FlushFileENS0_10FileHandleE");
extern uint32_t OpenDirectory(void **, const char *, int) IMPORT("_ZN2nn2fs13OpenDirectoryEPNS0_15DirectoryHandleEPKci");
extern uint32_t ReadDirectory(int64_t *, DirEntry *, void *, int64_t)
	IMPORT("_ZN2nn2fs13ReadDirectoryEPlPNS0_14DirectoryEntryENS0_15DirectoryHandleEl");
extern void CloseDirectory(void *) IMPORT("_ZN2nn2fs14CloseDirectoryENS0_15DirectoryHandleE");
extern int memcmp(const void *, const void *, size_t);
extern size_t strlen(const char *);

static const uint64_t user_id[2] = {1, 0};
static const int32_t no_flush = 0, flush = 1;

static int mount_all(void) {
	size_t cache = 123;
	CHECK(1, QueryMountRomCacheSize(&cache) == 0);
	void *cache_memory = Allocate(&heap.allocator, cache); // what the game does with the size it is told
	CHECK(2, MountRom("rom", cache_memory, cache) == 0);
	CHECK(3, MountRom("rom", cache_memory, cache) == FS(60)); // the name is taken
	CHECK(4, MountRom("a:b", cache_memory, cache) == FS(6065) && MountRom("", cache_memory, cache) == FS(6065));
	CHECK(5, MountTemporaryStorage("tmp") == 0);
	CHECK(6, EnsureSaveData(user_id) == 0 && MountSaveData("save", user_id) == 0);
	return 1;
}

static int test_fs_rom(void) {
	void *file = NULL, *other = NULL;
	int64_t size = -1;
	size_t n = 99;
	static struct { char bytes[64]; uint64_t canary; } buffer = {.canary = CANARY};
	CHECK(10, OpenFile(&file, "rom:/data/hello.txt", 1) == 0 && file != NULL);
	CHECK(11, GetFileSize(&size, file) == 0 && size == sizeof HELLO - 1 && GetFileOpenMode(file) == 1);
	CHECK(12, ReadFile(&n, file, 3, buffer.bytes, sizeof buffer.bytes) == 0 && n == sizeof HELLO - 4);
	CHECK(13, memcmp(buffer.bytes, HELLO + 3, n) == 0 && buffer.canary == CANARY);
	CHECK(14, ReadFile(&n, file, 8, buffer.bytes, 4) == 0 && n == 4 && memcmp(buffer.bytes, "0123", 4) == 0);
	CHECK(15, ReadFile(&n, file, size, buffer.bytes, 4) == 0 && n == 0); // at the end: nothing, no error
	CHECK(16, ReadFile(&n, file, size + 1, buffer.bytes, 4) == FS(3005)); // past the end
	CHECK(17, ReadFile(&n, file, -1, buffer.bytes, 4) == FS(6061));
	CHECK(18, WriteFile(file, 0, "x", 1, &no_flush) == FS(6203) && SetFileSize(file, 1) == FS(6203));
	CHECK(19, OpenFile(&other, "rom:/data/../data/./hello.txt", 1) == 0 && other != file); // two handles, one file
	CloseFile(other);
	CloseFile(file);
	// The ROM is read-only.
	CHECK(20, OpenFile(&file, "rom:/data/hello.txt", 3) == FS(6072) && OpenFile(&file, "rom:/data/hello.txt", 0) == FS(6072));
	CHECK(21, CreateFile("rom:/new", 0) == FS(6364) && DeleteFile("rom:/data/hello.txt") == FS(6364));
	CHECK(22, CreateDirectory("rom:/dir") == FS(6364) && RenameFile("rom:/data/hello.txt", "tmp:/stolen") == FS(6364));
	CHECK(23, OpenFile(&file, "rom:/data/hello.txt", 1) == 0); // still there
	CloseFile(file);
	// Paths.
	CHECK(24, OpenFile(&file, "rom:/data", 1) == FS(1) && OpenFile(&file, "rom:/missing", 1) == FS(1));
	CHECK(25, OpenFile(&file, "rom:/missing/hello.txt", 1) == FS(1));
	CHECK(26, OpenFile(&file, "none:/data/hello.txt", 1) == FS(6905) && OpenFile(&file, "/data/hello.txt", 1) == FS(6065));
	CHECK(27, OpenFile(&file, "rom:data/hello.txt", 1) == FS(6000) && OpenFile(&file, "rom:/data\\hello.txt", 1) == FS(6001));
	CHECK(28, OpenFile(&file, "rom:/../rom/data/hello.txt", 1) == FS(6006)); // above the mount's root
	CHECK(29, OpenFile(&file, "rom:/data/../../etc/passwd", 1) == FS(6006) && OpenFile(&file, NULL, 1) == FS(6063));
	int32_t type = 7;
	CHECK(30, GetEntryType(&type, "rom:/data") == 0 && type == 0 && GetEntryType(&type, "rom:/") == 0 && type == 0);
	CHECK(31, GetEntryType(&type, "rom:/data/hello.txt") == 0 && type == 1 && GetEntryType(&type, "rom:/nothing") == FS(1));
	return 1;
}

static int test_fs_write(void) {
	void *file = NULL;
	int64_t size = -1;
	size_t n = 0;
	char bytes[32];
	CHECK(40, CreateDirectory("tmp:/d") == 0 && CreateDirectory("tmp:/d") == FS(2));
	CHECK(41, CreateDirectory("tmp:/no/parent") == FS(1) && CreateDirectory("tmp:/d/sub") == 0);
	CHECK(42, CreateFile("tmp:/d/f", 10) == 0 && CreateFile("tmp:/d/f", 10) == FS(2) && CreateFile("tmp:/no/f", 0) == FS(1));
	CHECK(43, CreateFile("tmp:/d/negative", -1) == FS(6062));
	// Without the append mode a file cannot grow by writing, only through SetFileSize.
	CHECK(44, OpenFile(&file, "tmp:/d/f", 2) == 0 && GetFileSize(&size, file) == 0 && size == 10);
	CHECK(45, WriteFile(file, 0, "0123456789", 10, &no_flush) == 0);
	CHECK(46, WriteFile(file, 5, "abcdefghij", 10, &no_flush) == FS(6201) && WriteFile(file, 11, "", 0, &no_flush) == FS(6201));
	CHECK(47, GetFileSize(&size, file) == 0 && size == 10); // the refused write changed nothing
	CHECK(48, SetFileSize(file, 20) == 0 && WriteFile(file, 10, "abcdefghij", 10, &flush) == 0);
	CHECK(49, ReadFile(&n, file, 0, bytes, 4) == FS(6202)); // opened for writing only
	CloseFile(file);
	CHECK(50, OpenFile(&file, "tmp:/d/f", 7) == 0 && GetFileOpenMode(file) == 7);
	CHECK(51, WriteFile(file, 20, "KLMNO", 5, &no_flush) == 0 && FlushFile(file) == 0);
	CHECK(52, GetFileSize(&size, file) == 0 && size == 25);
	CHECK(53, ReadFile(&n, file, 0, bytes, sizeof bytes) == 0 && n == 25 && memcmp(bytes, "0123456789abcdefghijKLMNO", 25) == 0);
	CHECK(54, SetFileSize(file, 3) == 0 && ReadFile(&n, file, 0, bytes, sizeof bytes) == 0 && n == 3);
	CloseFile(file);

	CHECK(60, RenameFile("tmp:/d/f", "tmp:/d/g") == 0 && RenameFile("tmp:/d/f", "tmp:/d/h") == FS(1));
	CHECK(61, CreateFile("tmp:/d/h", 0) == 0 && RenameFile("tmp:/d/g", "tmp:/d/h") == FS(2)); // never replaces
	CHECK(62, RenameFile("tmp:/d/sub", "tmp:/d/sub2") == FS(1)); // a directory is not a file

	// d now holds the files g (3 bytes) and h (empty) and the directory sub.
	static struct { DirEntry entries[4]; uint64_t canary; } list = {.canary = CANARY};
	void *dir = NULL;
	int64_t count = -1;
	int files = 0, directories = 0;
	CHECK(63, OpenDirectory(&dir, "tmp:/d", 3) == 0 && ReadDirectory(&count, list.entries, dir, 2) == 0 && count == 2);
	int64_t first = count;
	CHECK(64, ReadDirectory(&count, list.entries + 2, dir, 2) == 0 && count == 1); // continues where it stopped
	for (int i = 0; i < first + count; i++) {
		const DirEntry *e = &list.entries[i];
		if (strcmp(e->name, "g") == 0 && e->type == 1 && e->size == 3) files++;
		if (strcmp(e->name, "h") == 0 && e->type == 1 && e->size == 0) files++;
		if (strcmp(e->name, "sub") == 0 && e->type == 0) directories++;
	}
	CHECK(65, files == 2 && directories == 1 && list.canary == CANARY);
	CHECK(66, ReadDirectory(&count, list.entries, dir, 4) == 0 && count == 0); // the end
	CloseDirectory(dir);
	CHECK(67, OpenDirectory(&dir, "tmp:/d", 2) == 0 && ReadDirectory(&count, list.entries, dir, 4) == 0 && count == 2);
	CloseDirectory(dir);
	CHECK(68, OpenDirectory(&dir, "tmp:/d", 1) == 0 && ReadDirectory(&count, list.entries, dir, 4) == 0 && count == 1);
	CHECK(69, strcmp(list.entries[0].name, "sub") == 0);
	CloseDirectory(dir);
	CHECK(70, OpenDirectory(&dir, "tmp:/missing", 3) == FS(1) && OpenDirectory(&dir, "tmp:/d/g", 3) == FS(1));
	CHECK(71, OpenDirectory(&dir, "tmp:/d", 0) == FS(6072));

	CHECK(80, DeleteFile("tmp:/d/h") == 0 && DeleteFile("tmp:/d/h") == FS(1) && DeleteFile("tmp:/d/sub") == FS(1));
	CHECK(81, Commit("tmp") == 0 && Commit("none") == FS(6905));
	CHECK(82, DeleteDirectoryRecursively("tmp:/d/g") == FS(1) && DeleteDirectoryRecursively("tmp:/d") == 0);
	int32_t type;
	CHECK(83, GetEntryType(&type, "tmp:/d") == FS(1) && DeleteDirectoryRecursively("tmp:/d") == FS(1));
	Unmount("tmp");
	CHECK(84, GetEntryType(&type, "tmp:/") == FS(6905));
	CHECK(85, MountTemporaryStorage("tmp") == 0 && GetEntryType(&type, "tmp:/") == 0); // the name is free again

	// Left behind for tests/run.sh to find in the directory given as --save.
	CHECK(90, CreateFile("save:/character.d2s", 0) == 0 && OpenFile(&file, "save:/character.d2s", 6) == 0);
	CHECK(91, WriteFile(file, 0, "saved by the fixture", 20, &flush) == 0);
	CloseFile(file);
	CHECK(92, Commit("save") == 0);
	return 1;
}

static int test_fs(void) {
	int r = set_up_heap();
	if (r == 1) r = mount_all();
	if (r == 1) r = test_fs_rom();
	if (r == 1) r = test_fs_write();
	return r;
}

// --- 13: C library functions that take a path ---

typedef struct HostFile HostFile;
extern HostFile *fopen(const char *, const char *);
extern int fclose(HostFile *);
extern size_t fread(void *, size_t, size_t, HostFile *);
extern size_t fwrite(const void *, size_t, size_t, HostFile *);
extern int fprintf(HostFile *, const char *, ...);
extern char *fgets(char *, int, HostFile *);
extern int fseek(HostFile *, long, int);
extern long ftell(HostFile *);
extern int open(const char *, int, ...);
extern long read(int, void *, size_t);
extern int close(int);
extern int stat(const char *, void *);
extern int fstat(int, void *);
extern void *opendir(const char *);
extern void *readdir(void *);
extern int closedir(void *);
extern char *getcwd(char *, size_t);
extern int *__errno_location(void);

// struct stat and struct dirent as the game's C library lays them out; the game reads the fields itself.
typedef struct {
	uint64_t dev, ino;
	uint32_t mode, nlink, uid, gid;
	uint64_t rdev, pad0;
	int64_t size;
	uint8_t rest[72];
} Stat;
_Static_assert(sizeof(Stat) == 128, "struct stat layout");
typedef struct {
	uint64_t ino;
	int64_t off;
	uint16_t reclen;
	uint8_t type;
	char name[256];
} DirEnt;

static int test_c_paths(void) {
	int r = set_up_heap();
	if (r == 1) r = mount_all();
	if (r != 1) return r;
	char bytes[32];
	HostFile *f = fopen("rom:/data/hello.txt", "rb");
	CHECK(10, f != NULL && fread(bytes, 1, 7, f) == 7 && memcmp(bytes, "romfile", 7) == 0);
	CHECK(11, fseek(f, 0, 2) == 0 && ftell(f) == sizeof HELLO - 1 && fseek(f, 8, 0) == 0);
	CHECK(12, fgets(bytes, sizeof bytes, f) == bytes && strcmp(bytes, "0123456789") == 0 && fclose(f) == 0);
	// A path names a mount or nothing: the host's own files are out of reach, as they do not exist on the
	// console.
	*__errno_location() = 0;
	CHECK(13, fopen("/etc/passwd", "r") == NULL && *__errno_location() == 2);
	CHECK(14, open("/dev/urandom", 0) == -1 && *__errno_location() == 2);
	CHECK(15, fopen("rom:/data/new.txt", "w") == NULL && *__errno_location() == 30); // read-only file system
	CHECK(16, fopen("rom:/data/hello.txt", "r+") == NULL && fopen("rom:/data/hello.txt", "a") == NULL);
	CHECK(17, open("rom:/data/hello.txt", 2) == -1 && open("rom:/data/created", 0100, 0644) == -1);

	f = fopen("tmp:/c.txt", "w");
	CHECK(20, f != NULL && fwrite("line one\n", 1, 9, f) == 9 && fprintf(f, "line %d\n", 2) == 7 && fclose(f) == 0);
	static struct { Stat st; uint64_t canary; } s = {.canary = CANARY};
	CHECK(21, stat("tmp:/c.txt", &s.st) == 0 && s.st.size == 16 && (s.st.mode & 0xf000) == 0x8000 && s.canary == CANARY);
	CHECK(22, stat("tmp:/", &s.st) == 0 && (s.st.mode & 0xf000) == 0x4000 && stat("tmp:/none", &s.st) == -1);
	int fd = open("tmp:/c.txt", 0);
	CHECK(23, fd > 2 && read(fd, bytes, sizeof bytes) == 16 && memcmp(bytes, "line one\nline 2\n", 16) == 0);
	CHECK(24, fstat(fd, &s.st) == 0 && s.st.size == 16 && s.canary == CANARY && close(fd) == 0);

	void *dir = opendir("rom:/data");
	CHECK(25, dir != NULL);
	int found = 0;
	for (DirEnt *e; (e = readdir(dir)) != NULL;) found += strcmp(e->name, "hello.txt") == 0;
	CHECK(26, found == 1 && closedir(dir) == 0 && opendir("rom:/none") == NULL && opendir("/") == NULL);
	*__errno_location() = 0;
	CHECK(27, getcwd(bytes, sizeof bytes) == NULL && *__errno_location() == 2);
	return 1;
}

// --- 14: system services ---

OBJECT(SystemEvent, 48);
typedef struct {
	int16_t year;
	int8_t month, day, hour, minute, second;
} CalendarTime;
typedef struct {
	int32_t day_of_week, year_day;
	char standard_time_name[8];
	bool is_daylight_saving_time;
	int32_t utc_offset_seconds;
} CalendarInfo;

extern uint32_t TimeInitialize(void) IMPORT("_ZN2nn4time10InitializeEv");
extern bool TimeIsInitialized(void) IMPORT("_ZN2nn4time13IsInitializedEv");
extern uint32_t GetCurrentTime(int64_t *) IMPORT("_ZN2nn4time23StandardUserSystemClock14GetCurrentTimeEPNS0_9PosixTimeE");
extern int64_t ClockNow(void) IMPORT("_ZN2nn4time23StandardUserSystemClock3nowEv");
extern int64_t ClockToTimeT(const int64_t *) IMPORT(
	"_ZN2nn4time23StandardUserSystemClock9to_time_tERKNSt3__16chrono10time_pointINS0_17SystemClockTraitsENS3_8durationIlNS2_5ratioILl1ELl1EEEEEEE");
extern uint32_t ToCalendarTime(CalendarTime *, CalendarInfo *, const int64_t *)
	IMPORT("_ZN2nn4time14ToCalendarTimeEPNS0_12CalendarTimeEPNS0_22CalendarAdditionalInfoERKNS0_9PosixTimeE");
extern void OeInitialize(void) IMPORT("_ZN2nn2oe10InitializeEv");
extern int GetOperationMode(void) IMPORT("_ZN2nn2oe16GetOperationModeEv");
extern int GetPerformanceMode(void) IMPORT("_ZN2nn2oe18GetPerformanceModeEv");
extern int GetCurrentFocusState(void) IMPORT("_ZN2nn2oe20GetCurrentFocusStateEv");
extern bool TryPopNotificationMessage(uint32_t *) IMPORT("_ZN2nn2oe25TryPopNotificationMessageEPj");
extern uint64_t GetDesiredLanguage(void) IMPORT("_ZN2nn2oe18GetDesiredLanguageEv");
extern void AccountInitialize(void) IMPORT("_ZN2nn7account10InitializeEv");
extern bool TryOpenPreselectedUser(void *) IMPORT("_ZN2nn7account22TryOpenPreselectedUserEPNS0_10UserHandleE");
extern uint32_t GetUserId(uint64_t *, const void *) IMPORT("_ZN2nn7account9GetUserIdEPNS0_3UidERKNS0_10UserHandleE");
extern uint32_t EnsureNetworkServiceAccountAvailable(const void *)
	IMPORT("_ZN2nn7account36EnsureNetworkServiceAccountAvailableERKNS0_10UserHandleE");
extern uint32_t GetNickname(char *, const uint64_t *) IMPORT("_ZN2nn7account11GetNicknameEPNS0_8NicknameERKNS0_3UidE");
extern uint32_t NifmInitialize(void) IMPORT("_ZN2nn4nifm10InitializeEv");
extern bool IsNetworkAvailable(void) IMPORT("_ZN2nn4nifm18IsNetworkAvailableEv");
extern uint32_t GetCurrentPrimaryIpAddress(uint32_t *) IMPORT("_ZN2nn4nifm26GetCurrentPrimaryIpAddressEPNS_6socket6InAddrE");
extern uint32_t SocketInitialize(const void *) IMPORT("_ZN2nn6socket10InitializeERKNS0_6ConfigE");
extern char *InetNtoa(uint32_t) IMPORT("_ZN2nn6socket8InetNtoaENS0_6InAddrE");
extern int GetAddrInfo(const char *, const char *, const void *, void **)
	IMPORT("_ZN2nn6socket11GetAddrInfoEPKcS2_PKNS0_8AddrInfoEPPS3_");
extern int CountAddOnContent(void) IMPORT("_ZN2nn3aoc17CountAddOnContentEv");
extern int ListAddOnContent(int32_t *, int, int) IMPORT("_ZN2nn3aoc16ListAddOnContentEPiii");
extern void GetAddOnContentListChangedEvent(SystemEvent *) IMPORT("_ZN2nn3aoc31GetAddOnContentListChangedEventEPNS_2os11SystemEventE");
extern bool TryWaitSystemEvent(SystemEvent *) IMPORT("_ZN2nn2os18TryWaitSystemEventEPNS0_15SystemEventTypeE");
extern void *CreateExpHeap(void *, size_t, int) IMPORT("_ZN2nn4lmem13CreateExpHeapEPvmi");
extern void DestroyExpHeap(void *) IMPORT("_ZN2nn4lmem14DestroyExpHeapEPNS0_6detail8HeapHeadE");
extern void *AllocateFromExpHeap(void *, size_t) IMPORT("_ZN2nn4lmem19AllocateFromExpHeapEPNS0_6detail8HeapHeadEm");
extern void FreeToExpHeap(void *, void *) IMPORT("_ZN2nn4lmem13FreeToExpHeapEPNS0_6detail8HeapHeadEPv");
extern void MakePreset(void *, int) IMPORT("_ZN2nn5swkbd10MakePresetEPNS0_14KeyboardConfigENS0_6PresetE");
extern void ViInitialize(void) IMPORT("_ZN2nn2vi10InitializeEv");
extern uint32_t OpenDefaultDisplay(void **) IMPORT("_ZN2nn2vi18OpenDefaultDisplayEPPNS0_7DisplayE");
extern uint32_t CreateLayer(void **, void *) IMPORT("_ZN2nn2vi11CreateLayerEPPNS0_5LayerEPNS0_7DisplayE");
extern uint32_t GetNativeWindow(void **, void *) IMPORT("_ZN2nn2vi15GetNativeWindowEPPvPNS0_5LayerE");

// Days from 1970-01-01 to a civil date (proleptic Gregorian).
static int64_t days_from_civil(int64_t y, int m, int d) {
	y -= m <= 2;
	int64_t era = (y >= 0 ? y : y - 399) / 400, yoe = y - era * 400;
	int64_t doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
	return era * 146097 + yoe * 365 + yoe / 4 - yoe / 100 + doy - 719468;
}

static int test_time(void) {
	int64_t now = 0;
	CHECK(1, TimeInitialize() == 0 && TimeIsInitialized());
	CHECK(2, GetCurrentTime(&now) == 0 && now > 1700000000); // after 2023: a clock that is set
	int64_t point = ClockNow();
	CHECK(3, point >= now && point <= now + 2 && ClockToTimeT(&point) == point);
	// Whatever the time zone, the calendar fields are the instant shifted by the offset reported with them.
	static struct { CalendarTime calendar; CalendarInfo info; uint64_t canary; } c = {.canary = CANARY};
	for (int64_t t = 1000000000; t < 2000000000; t += 86400 * 211 + 3671) {
		CHECK(4, ToCalendarTime(&c.calendar, &c.info, &t) == 0 && c.canary == CANARY);
		int64_t days = days_from_civil(c.calendar.year, c.calendar.month, c.calendar.day);
		int64_t local = days * 86400 + c.calendar.hour * 3600 + c.calendar.minute * 60 + c.calendar.second;
		CHECK(5, local == t + c.info.utc_offset_seconds);
		CHECK(6, c.info.day_of_week == (int)((days + 4) % 7) && c.info.standard_time_name[7] == '\0');
		CHECK(7, c.info.year_day == (int)(days - days_from_civil(c.calendar.year, 1, 1)));
	}
	CalendarTime alone;
	CHECK(8, ToCalendarTime(&alone, NULL, &now) == 0 && alone.year >= 2023); // the extra information is optional
	return 1;
}

static int test_services(void) {
	int r = test_time();
	if (r != 1) return r;
	uint32_t message = 0;
	OeInitialize();
	CHECK(10, GetOperationMode() == 0 && GetPerformanceMode() == 0 && GetCurrentFocusState() == 1);
	CHECK(11, !TryPopNotificationMessage(&message) && (GetDesiredLanguage() & 0xff) != 0);

	static struct { uint64_t handle[3]; uint64_t canary; } user = {.canary = CANARY};
	static struct { char name[33]; char canary[7]; } nick = {.canary = "canary"};
	uint64_t uid[2] = {0, 0};
	AccountInitialize();
	CHECK(20, TryOpenPreselectedUser(user.handle) && GetUserId(uid, user.handle) == 0 && (uid[0] | uid[1]) != 0);
	CHECK(21, EnsureNetworkServiceAccountAvailable(user.handle) != 0 && user.canary == CANARY);
	CHECK(22, GetNickname(nick.name, uid) == 0 && nick.name[0] != '\0' && strlen(nick.name) <= 32);
	CHECK(23, strcmp(nick.canary, "canary") == 0);

	uint32_t address = 0;
	void *info = NULL;
	CHECK(30, NifmInitialize() == 0 && !IsNetworkAvailable() && GetCurrentPrimaryIpAddress(&address) != 0);
	CHECK(31, SocketInitialize(&address) == 0 && strcmp(InetNtoa(0x0100007f), "127.0.0.1") == 0);
	CHECK(32, GetAddrInfo("example.com", NULL, NULL, &info) != 0 && info == NULL);

	static struct { SystemEvent event; uint64_t canary; } changed = {.canary = CANARY};
	GetAddOnContentListChangedEvent(&changed.event);
	CHECK(40, CountAddOnContent() == 0 && !TryWaitSystemEvent(&changed.event) && changed.canary == CANARY);

	// An expanded heap serves blocks until the buffer it was created in would be full.
	static struct { uint64_t buffer[512]; uint64_t canary; } exp = {.canary = CANARY};
	void *blocks[8];
	int served = 0;
	CHECK(50, CreateExpHeap(exp.buffer, 16, 4) == NULL); // too small for the heap's own head
	void *lheap = CreateExpHeap(exp.buffer, sizeof exp.buffer, 4);
	CHECK(51, lheap == exp.buffer);
	while (served < 8 && (blocks[served] = AllocateFromExpHeap(lheap, 1000)) != NULL) {
		CHECK(52, (uintptr_t)blocks[served] % 16 == 0);
		memset(blocks[served], served, 1000);
		served++;
	}
	CHECK(53, served >= 2 && served <= 4); // 4096 bytes hold at most four blocks of 1000
	CHECK(54, ((uint8_t *)blocks[0])[999] == 0 && ((uint8_t *)blocks[1])[0] == 1);
	FreeToExpHeap(lheap, blocks[0]);
	CHECK(55, (blocks[0] = AllocateFromExpHeap(lheap, 1000)) != NULL && AllocateFromExpHeap(lheap, 1000) == NULL);
	DestroyExpHeap(lheap);
	CHECK(56, exp.canary == CANARY);

	static struct { uint8_t config[0x4d0]; uint64_t canary; } keyboard = {.canary = CANARY};
	memset(keyboard.config, 0xff, sizeof keyboard.config);
	MakePreset(keyboard.config, 0);
	for (size_t i = 0; i < sizeof keyboard.config; i++) CHECK(60, keyboard.config[i] == 0);
	CHECK(61, keyboard.canary == CANARY);

	void *display = NULL, *layer = NULL, *window = NULL;
	ViInitialize();
	CHECK(70, OpenDefaultDisplay(&display) == 0 && CreateLayer(&layer, display) == 0 && GetNativeWindow(&window, layer) == 0);
	CHECK(71, display != NULL && layer != NULL && window != NULL);
	return 1;
}

// --- 15: renderer functions, looked up by name ---

typedef void (*NvnFunction)(void);
typedef NvnFunction (*NvnGetProcAddress)(const void *, const char *);
extern NvnFunction nvnBootstrapLoader(const char *);

// Ends in the loader's report for a renderer function the runtime does not have, unless a check fails first.
static int test_nvn_lookup(void) {
	NvnGetProcAddress lookup = (NvnGetProcAddress)nvnBootstrapLoader("nvnDeviceGetProcAddress");
	CHECK(1, lookup != NULL && lookup(NULL, "nvnDeviceGetProcAddress") == (NvnFunction)lookup);
	NvnFunction missing = lookup(NULL, "nvnFixtureMissing"), other = lookup(NULL, "nvnFixtureOther");
	CHECK(2, missing != NULL && other != NULL && missing != other);
	CHECK(3, lookup(NULL, "nvnFixtureMissing") == missing && nvnBootstrapLoader("nvnFixtureOther") == other);
	other();
	return 0;
}

// --- 16: renderer objects ---

static NvnGetProcAddress nvn;
#define NVN(result, name, ...) ((result (*)(__VA_ARGS__))nvn(NULL, "nvn" #name))
#define GUARDED(type, size) struct { uint8_t bytes[size]; uint64_t canary; }
#define ARM(object) (memset((object).bytes, 0xa5, sizeof(object).bytes), (object).canary = CANARY)

// Storage of the sizes the graphics API gives its objects.
static struct NvnWorld {
	_Alignas(16) uint8_t device[0x3000], pool[0x100], pool_memory[0x20000], queue[0x2000], command_buffer[0xa0];
	_Alignas(16) uint8_t textures[4][0xc0], texture_pool[0x20], sampler_pool[0x20], samplers[3][0x60], sync[0x40];
	_Alignas(16) uint8_t event[0x40], window[0x180];
	uint64_t canary;
} world;

enum { DESCRIPTORS_AT = 0x10000, EVENT_AT = 0x11000, FORMAT_RGBA8 = 37, FORMAT_RGBA_DXT1 = 66, FORMAT_R32F = 10 };

static int nvn_set_up(void) {
	_Alignas(8) uint8_t builder[0x40];
	nvn = (NvnGetProcAddress)nvnBootstrapLoader("nvnDeviceGetProcAddress");
	world.canary = CANARY;
	NVN(void, DeviceBuilderSetDefaults, void *)(builder);
	NVN(void, DeviceBuilderSetFlags, void *, int)(builder, 0);
	CHECK(200, NVN(uint8_t, DeviceInitialize, void *, const void *)(world.device, builder) == 1);
	NVN(void, MemoryPoolBuilderSetDefaults, void *)(builder);
	NVN(void, MemoryPoolBuilderSetDevice, void *, void *)(builder, world.device);
	NVN(void, MemoryPoolBuilderSetStorage, void *, void *, size_t)(builder, world.pool_memory, sizeof world.pool_memory);
	NVN(void, MemoryPoolBuilderSetFlags, void *, int)(builder, 0x22);
	CHECK(201, NVN(uint8_t, MemoryPoolInitialize, void *, const void *)(world.pool, builder) == 1);
	CHECK(202, NVN(uint64_t, MemoryPoolGetBufferAddress, const void *)(world.pool) == (uintptr_t)world.pool_memory);
	return 1;
}

// A texture of the given shape with its storage at `offset` of the pool. Returns the storage size the builder
// reported, 0 when a step failed.
static size_t make_texture(void *texture, int target, int format, int width, int height, int depth, int levels,
						   ptrdiff_t offset) {
	_Alignas(8) uint8_t builder[0x80];
	// The device first and the defaults after it, the order the game uses.
	NVN(void, TextureBuilderSetDevice, void *, void *)(builder, world.device);
	NVN(void, TextureBuilderSetDefaults, void *)(builder);
	NVN(void, TextureBuilderSetTarget, void *, int)(builder, target);
	NVN(void, TextureBuilderSetFormat, void *, int)(builder, format);
	NVN(void, TextureBuilderSetWidth, void *, int)(builder, width);
	NVN(void, TextureBuilderSetHeight, void *, int)(builder, height);
	NVN(void, TextureBuilderSetDepth, void *, int)(builder, depth);
	NVN(void, TextureBuilderSetLevels, void *, int)(builder, levels);
	size_t size = NVN(size_t, TextureBuilderGetStorageSize, const void *)(builder);
	NVN(void, TextureBuilderSetStorage, void *, const void *, ptrdiff_t)(builder, world.pool, offset);
	return NVN(uint8_t, TextureInitialize, void *, const void *)(texture, builder) == 1 ? size : 0;
}

static size_t view_offset(const void *texture, int level, int layer) {
	_Alignas(8) uint8_t view[0x28];
	NVN(void, TextureViewSetDefaults, void *)(view);
	NVN(void, TextureViewSetLevels, void *, int, int)(view, level, 1);
	NVN(void, TextureViewSetLayers, void *, int, int)(view, layer, 1);
	return NVN(size_t, TextureGetViewOffset, const void *, const void *)(texture, view);
}

static int test_nvn_objects(void) {
	int step = nvn_set_up();
	if (step != 1) return step;

	// Textures: 64x32 RGBA8 with three levels is 8192 + 2048 + 512 bytes; the levels follow one another.
	CHECK(1, make_texture(world.textures[0], 1, FORMAT_RGBA8, 64, 32, 1, 3, 0) == 10752);
	CHECK(2, NVN(int, TextureGetWidth, const void *)(world.textures[0]) == 64 &&
				 NVN(int, TextureGetHeight, const void *)(world.textures[0]) == 32 &&
				 NVN(int, TextureGetDepth, const void *)(world.textures[0]) == 1);
	CHECK(3, view_offset(world.textures[0], 0, 0) == 0 && view_offset(world.textures[0], 1, 0) == 8192 &&
				 view_offset(world.textures[0], 2, 0) == 10240);
	CHECK(4, NVN(size_t, TextureGetStorageSize, const void *)(world.textures[0]) == 10752);
	// A 2D array of two layers: every layer holds all of its levels.
	CHECK(5, make_texture(world.textures[1], 4, FORMAT_RGBA8, 64, 32, 2, 3, 0x3000) == 21504);
	CHECK(6, view_offset(world.textures[1], 0, 1) == 10752 && view_offset(world.textures[1], 2, 1) == 10752 + 10240);
	// Block-compressed: 130x128 texels are 33x32 blocks of 8 bytes, rounded up to the storage alignment.
	_Alignas(8) uint8_t builder[0x80];
	NVN(void, TextureBuilderSetDevice, void *, void *)(builder, world.device);
	NVN(void, TextureBuilderSetDefaults, void *)(builder);
	CHECK(7, NVN(size_t, TextureBuilderGetStorageAlignment, const void *)(builder) == 0x200);
	CHECK(8, make_texture(world.textures[2], 1, FORMAT_RGBA_DXT1, 130, 128, 1, 1, 0x9000) == 0x2200);
	// A buffer texture takes exactly its texels, so it fits at the very end of the pool.
	NVN(void, TextureBuilderSetFormat, void *, int)(builder, FORMAT_R32F);
	NVN(void, TextureBuilderSetSize1D, void *, int)(builder, 100);
	NVN(void, TextureBuilderSetTarget, void *, int)(builder, 10);
	NVN(void, TextureBuilderSetFlags, void *, int)(builder, 4);
	CHECK(9, NVN(int, TextureBuilderGetFlags, const void *)(builder) == 4);
	NVN(void, TextureBuilderSetStorage, void *, const void *, ptrdiff_t)(builder, world.pool, (ptrdiff_t)sizeof world.pool_memory - 400);
	CHECK(10, NVN(size_t, TextureBuilderGetStorageSize, const void *)(builder) == 400 &&
				  NVN(uint8_t, TextureInitialize, void *, const void *)(world.textures[3], builder) == 1);

	// A view reports its layers only when they were set.
	_Alignas(8) uint8_t view[0x28];
	int first = -1, count = -1;
	NVN(void, TextureViewSetDefaults, void *)(view);
	CHECK(11, NVN(uint8_t, TextureViewGetLayers, const void *, int *, int *)(view, &first, &count) == 0);
	NVN(void, TextureViewSetLayers, void *, int, int)(view, 3, 2);
	CHECK(12, NVN(uint8_t, TextureViewGetLayers, const void *, int *, int *)(view, &first, &count) == 1 && first == 3 && count == 2);

	// Descriptor pools: 16 descriptors of 32 bytes each, in pool memory. A registration touches only its own.
	uint8_t *descriptors = world.pool_memory + DESCRIPTORS_AT;
	memset(descriptors, 0xee, 34 * 32);
	CHECK(20, NVN(uint8_t, TexturePoolInitialize, void *, const void *, ptrdiff_t, int)(world.texture_pool, world.pool, DESCRIPTORS_AT + 32, 16) == 1);
	NVN(void, TexturePoolRegisterTexture, const void *, int, const void *, const void *)(world.texture_pool, 0, world.textures[0], NULL);
	NVN(void, TexturePoolRegisterTexture, const void *, int, const void *, const void *)(world.texture_pool, 15, world.textures[1], view);
	const void *registered;
	memcpy(&registered, descriptors + 32, sizeof registered);
	CHECK(21, registered == world.textures[0] && descriptors[31] == 0xee && descriptors[17 * 32] == 0xee);
	memcpy(&registered, descriptors + 16 * 32, sizeof registered);
	CHECK(22, registered == world.textures[1]);

	// Samplers with the same settings share one registered copy, so the sampler objects may go away.
	uint8_t *sampler_descriptors = descriptors + 18 * 32;
	CHECK(30, NVN(uint8_t, SamplerPoolInitialize, void *, const void *, ptrdiff_t, int)(world.sampler_pool, world.pool, DESCRIPTORS_AT + 18 * 32, 16) == 1);
	for (int i = 0; i < 3; i++) {
		_Alignas(8) uint8_t sampler_builder[0x60];
		memset(sampler_builder, 0x11 * (i + 1), sizeof sampler_builder);
		NVN(void, SamplerBuilderSetDevice, void *, void *)(sampler_builder, world.device);
		NVN(void, SamplerBuilderSetDefaults, void *)(sampler_builder);
		NVN(void, SamplerBuilderSetMinMagFilter, void *, int, int)(sampler_builder, 5, 1);
		NVN(void, SamplerBuilderSetWrapMode, void *, int, int, int)(sampler_builder, 7, 7, i == 2 ? 1 : 7);
		NVN(void, SamplerBuilderSetLodClamp, void *, float, float)(sampler_builder, 0, 12);
		NVN(void, SamplerBuilderSetMaxAnisotropy, void *, float)(sampler_builder, 4);
		NVN(void, SamplerBuilderSetCompare, void *, int, int)(sampler_builder, 0, 2);
		NVN(void, SamplerBuilderSetBorderColor, void *, const float *)(sampler_builder, (float[]){0, 0, 0, 1});
		CHECK(31, NVN(uint8_t, SamplerInitialize, void *, const void *)(world.samplers[i], sampler_builder) == 1);
		NVN(void, SamplerPoolRegisterSampler, const void *, int, const void *)(world.sampler_pool, i, world.samplers[i]);
		NVN(void, SamplerFinalize, void *)(world.samplers[i]);
	}
	const void *kept[3];
	memcpy(kept, sampler_descriptors, 8), memcpy(kept + 1, sampler_descriptors + 32, 8), memcpy(kept + 2, sampler_descriptors + 64, 8);
	CHECK(32, kept[0] != NULL && kept[0] == kept[1] && kept[2] != NULL && kept[2] != kept[0]);
	CHECK(33, kept[0] != world.samplers[0] && kept[0] != world.samplers[1]);

	// Handles combine a texture ID with a sampler ID.
	uint64_t both = NVN(uint64_t, DeviceGetTextureHandle, const void *, int, int)(world.device, 5, 3);
	CHECK(40, both != NVN(uint64_t, DeviceGetTextureHandle, const void *, int, int)(world.device, 5, 4) &&
				  both != NVN(uint64_t, DeviceGetTextureHandle, const void *, int, int)(world.device, 6, 3));
	CHECK(41, NVN(uint64_t, DeviceGetSeparateTextureHandle, const void *, int)(world.device, 5) !=
				  NVN(uint64_t, DeviceGetSeparateSamplerHandle, const void *, int)(world.device, 5));

	// An event's value is the word in the pool the game gave it.
	_Alignas(8) uint8_t event_builder[0x20];
	uint32_t in_pool;
	NVN(void, EventBuilderSetDefaults, void *)(event_builder);
	NVN(void, EventBuilderSetStorage, void *, const void *, ptrdiff_t)(event_builder, world.pool, EVENT_AT);
	CHECK(50, NVN(uint8_t, EventInitialize, void *, const void *)(world.event, event_builder) == 1);
	NVN(void, EventSignal, void *, int, uint32_t)(world.event, 0, 5);
	CHECK(51, NVN(uint32_t, EventGetValue, const void *)(world.event) == 5);
	NVN(void, EventSignal, void *, int, uint32_t)(world.event, 1, 2);
	memcpy(&in_pool, world.pool_memory + EVENT_AT, sizeof in_pool);
	CHECK(52, NVN(uint32_t, EventGetValue, const void *)(world.event) == 7 && in_pool == 7);

	// A sync that was never put in a queue fails to wait (3); one that was is already signaled (0).
	_Alignas(8) uint8_t queue_builder[0x40];
	NVN(void, QueueBuilderSetDefaults, void *)(queue_builder);
	NVN(void, QueueBuilderSetDevice, void *, void *)(queue_builder, world.device);
	CHECK(60, NVN(size_t, QueueBuilderGetQueueMemorySize, const void *)(queue_builder) > 0);
	CHECK(61, NVN(uint8_t, QueueInitialize, void *, const void *)(world.queue, queue_builder) == 1);
	CHECK(62, NVN(uint8_t, SyncInitialize, void *, void *)(world.sync, world.device) == 1);
	CHECK(63, NVN(int, SyncWait, const void *, uint64_t)(world.sync, 0) == 3);
	NVN(void, QueueFenceSync, void *, void *, int, int)(world.queue, world.sync, 0, 1);
	CHECK(64, NVN(int, SyncWait, const void *, uint64_t)(world.sync, 0) == 0);
	CHECK(65, NVN(int, QueueGetError, void *, void *)(world.queue, NULL) == 0);

	// A window hands its textures out in turn and signals the sync it is given.
	_Alignas(8) uint8_t window_builder[0x40];
	const void *window_textures[3] = {world.textures[0], world.textures[1], world.textures[2]};
	NVN(void, WindowBuilderSetDefaults, void *)(window_builder);
	NVN(void, WindowBuilderSetDevice, void *, void *)(window_builder, world.device);
	NVN(void, WindowBuilderSetNativeWindow, void *, void *)(window_builder, &world);
	NVN(void, WindowBuilderSetTextures, void *, int, const void *const *)(window_builder, 3, window_textures);
	CHECK(70, NVN(uint8_t, WindowInitialize, void *, const void *)(world.window, window_builder) == 1);
	NVN(void, SyncFinalize, void *)(world.sync);
	NVN(uint8_t, SyncInitialize, void *, void *)(world.sync, world.device);
	for (int i = 0; i < 4; i++) {
		int index = -1;
		CHECK(71, NVN(int, WindowAcquireTexture, void *, void *, int *)(world.window, world.sync, &index) == 0 && index == i % 3);
	}
	CHECK(72, NVN(int, SyncWait, const void *, uint64_t)(world.sync, 0) == 0);

	// State objects are as small as the API makes them; setting every property stays inside.
	static GUARDED(blend, 8) blend;
	static GUARDED(mask, 4) mask;
	static GUARDED(color, 4) color;
	static GUARDED(depth, 8) depth;
	static GUARDED(multisample, 24) multisample;
	static GUARDED(polygon, 4) polygon;
	static GUARDED(attrib, 4) attrib;
	static GUARDED(stream, 8) stream;
	ARM(blend), ARM(mask), ARM(color), ARM(depth), ARM(multisample), ARM(polygon), ARM(attrib), ARM(stream);
	NVN(void, BlendStateSetDefaults, void *)(blend.bytes);
	NVN(void, BlendStateSetBlendTarget, void *, int)(blend.bytes, 7);
	NVN(void, BlendStateSetBlendFunc, void *, int, int, int, int)(blend.bytes, 5, 6, 2, 1);
	NVN(void, BlendStateSetBlendEquation, void *, int, int)(blend.bytes, 1, 5);
	NVN(void, ChannelMaskStateSetDefaults, void *)(mask.bytes);
	NVN(void, ChannelMaskStateSetChannelMask, void *, int, int, int, int, int)(mask.bytes, 7, 0, 0, 0, 0);
	NVN(void, ColorStateSetDefaults, void *)(color.bytes);
	NVN(void, ColorStateSetBlendEnable, void *, int, uint8_t)(color.bytes, 7, 1);
	NVN(void, DepthStencilStateSetDefaults, void *)(depth.bytes);
	NVN(void, DepthStencilStateSetDepthFunc, void *, int)(depth.bytes, 8);
	NVN(void, DepthStencilStateSetDepthTestEnable, void *, uint8_t)(depth.bytes, 1);
	NVN(void, DepthStencilStateSetDepthWriteEnable, void *, uint8_t)(depth.bytes, 1);
	NVN(void, DepthStencilStateSetStencilTestEnable, void *, uint8_t)(depth.bytes, 1);
	NVN(void, DepthStencilStateSetStencilFunc, void *, int, int)(depth.bytes, 3, 8);
	NVN(void, DepthStencilStateSetStencilOp, void *, int, int, int, int)(depth.bytes, 3, 8, 8, 8);
	NVN(void, MultisampleStateSetDefaults, void *)(multisample.bytes);
	NVN(void, MultisampleStateSetMultisampleEnable, void *, uint8_t)(multisample.bytes, 1);
	NVN(void, MultisampleStateSetAlphaToCoverageEnable, void *, uint8_t)(multisample.bytes, 1);
	NVN(void, MultisampleStateSetSamples, void *, int)(multisample.bytes, 16);
	NVN(void, MultisampleStateSetSampleLocationsEnable, void *, uint8_t)(multisample.bytes, 1);
	float locations[32];
	for (int i = 0; i < 32; i++) locations[i] = 0.9375f;
	NVN(void, MultisampleStateSetSampleLocations, void *, int, int, const float *)(multisample.bytes, 0, 16, locations);
	NVN(void, PolygonStateSetDefaults, void *)(polygon.bytes);
	NVN(void, PolygonStateSetCullFace, void *, int)(polygon.bytes, 3);
	NVN(void, PolygonStateSetFrontFace, void *, int)(polygon.bytes, 1);
	NVN(void, PolygonStateSetPolygonMode, void *, int)(polygon.bytes, 2);
	NVN(void, PolygonStateSetPolygonOffsetEnables, void *, int)(polygon.bytes, 7);
	NVN(void, VertexAttribStateSetDefaults, void *)(attrib.bytes);
	NVN(void, VertexAttribStateSetFormat, void *, int, ptrdiff_t)(attrib.bytes, 46, 0xffff);
	NVN(void, VertexAttribStateSetStreamIndex, void *, int)(attrib.bytes, 15);
	NVN(void, VertexStreamStateSetDefaults, void *)(stream.bytes);
	NVN(void, VertexStreamStateSetStride, void *, ptrdiff_t)(stream.bytes, 0x7fffffff);
	NVN(void, VertexStreamStateSetDivisor, void *, int)(stream.bytes, 0x7fffffff);
	CHECK(80, blend.canary == CANARY && mask.canary == CANARY && color.canary == CANARY && depth.canary == CANARY);
	CHECK(81, multisample.canary == CANARY && polygon.canary == CANARY && attrib.canary == CANARY && stream.canary == CANARY);
	CHECK(82, world.canary == CANARY);
	return 1;
}

// --- 17 to 20: command buffers and the queue ---

enum { COMMAND_AT = 0x4000, COMMAND_CHUNK = 96, CONTROL_CHUNK = 48, X_AT = 0x100, Y_AT = 0x200 };
static struct {
	int command_requests, control_requests;
	ptrdiff_t next_command;
	_Alignas(8) uint8_t control[0x400];
	size_t next_control;
} supply;

// The game's side of running out of memory while recording: hand over another small piece.
static void more_memory(void *command_buffer, int event, size_t min_size, void *data) {
	if (data != &supply) return;
	if (event == 0) {
		size_t size = min_size > COMMAND_CHUNK ? (min_size + 7) & ~(size_t)7 : COMMAND_CHUNK;
		supply.command_requests++;
		NVN(void, CommandBufferAddCommandMemory, void *, const void *, ptrdiff_t, size_t)(command_buffer, world.pool, supply.next_command, size);
		supply.next_command += (ptrdiff_t)size;
	} else {
		supply.control_requests++;
		NVN(void, CommandBufferAddControlMemory, void *, void *, size_t)(command_buffer, supply.control + supply.next_control, CONTROL_CHUNK);
		supply.next_control += CONTROL_CHUNK;
	}
}

static int commands_set_up(void) {
	int step = nvn_set_up();
	if (step != 1) return step;
	_Alignas(8) uint8_t builder[0x40];
	NVN(void, QueueBuilderSetDefaults, void *)(builder);
	NVN(void, QueueBuilderSetDevice, void *, void *)(builder, world.device);
	CHECK(210, NVN(uint8_t, QueueInitialize, void *, const void *)(world.queue, builder) == 1);
	CHECK(211, NVN(uint8_t, CommandBufferInitialize, void *, void *)(world.command_buffer, world.device) == 1);
	NVN(void, CommandBufferSetMemoryCallback, void *, void (*)(void *, int, size_t, void *))(world.command_buffer, more_memory);
	NVN(void, CommandBufferSetMemoryCallbackData, void *, void *)(world.command_buffer, &supply);
	supply.next_command = COMMAND_AT;
	return 1;
}

static void update(ptrdiff_t at, const char *text) {
	NVN(void, CommandBufferUpdateUniformBuffer, void *, uint64_t, size_t, ptrdiff_t, size_t, const void *)(
		world.command_buffer, (uintptr_t)world.pool_memory + (size_t)at - 16, 64, 16, strlen(text) + 1, text);
}

static void copy(ptrdiff_t from, ptrdiff_t to) {
	NVN(void, CommandBufferCopyBufferToBuffer, void *, uint64_t, uint64_t, size_t, int)(
		world.command_buffer, (uintptr_t)world.pool_memory + (size_t)from, (uintptr_t)world.pool_memory + (size_t)to, 16, 0);
}

static int test_nvn_commands(void) {
	int step = commands_set_up();
	if (step != 1) return step;
	void *cb = world.command_buffer;
	char *x = (char *)world.pool_memory + X_AT, *y = (char *)world.pool_memory + Y_AT;
	_Alignas(8) uint8_t event_builder[0x20];
	NVN(void, EventBuilderSetDefaults, void *)(event_builder);
	CHECK(1, NVN(uint8_t, EventInitialize, void *, const void *)(world.event, event_builder) == 1);

	// The first recording starts with no memory at all, so both kinds are asked for; its commands do not
	// fit one 96-byte piece, so more command memory is asked for along the way.
	char text[16] = "first";
	memcpy(x, "seed", 5); // written by the game directly, before any command
	CHECK(2, NVN(uint8_t, CommandBufferIsRecording, const void *)(cb) == 0);
	NVN(void, CommandBufferBeginRecording, void *)(cb);
	CHECK(3, NVN(uint8_t, CommandBufferIsRecording, const void *)(cb) == 1 && supply.command_requests == 0);
	update(X_AT, text);
	memcpy(text, "changed", 8); // what a command points at is copied when it is recorded
	copy(X_AT, Y_AT);
	update(X_AT, "second");
	NVN(void, CommandBufferPushDebugGroupDynamic, void *, int, const char *)(cb, 0, "fixture pass");
	NVN(void, CommandBufferSetScissor, void *, int, int, int, int)(cb, 1, 2, 640, 480);
	NVN(void, CommandBufferSetDepthRange, void *, float, float)(cb, 0.0f, 1.0f);
	NVN(void, CommandBufferDrawArrays, void *, int, int, int)(cb, 4, 0, 3);
	NVN(void, CommandBufferPopDebugGroup, void *)(cb);
	NVN(void, CommandBufferSignalEvent, void *, const void *, int, int, int, uint32_t)(cb, world.event, 0, 0, 0, 9);
	NVN(void, CommandBufferWaitEvent, void *, const void *, int, uint32_t)(cb, world.event, 0, 9);
	uint64_t first = NVN(uint64_t, CommandBufferEndRecording, void *)(cb);
	CHECK(4, first != 0 && NVN(uint8_t, CommandBufferIsRecording, const void *)(cb) == 0);
	CHECK(5, supply.command_requests >= 3 && supply.control_requests >= 2);
	// Recording changes nothing; submitting does, in the order recorded.
	CHECK(6, memcmp(x, "seed", 5) == 0 && y[0] == 0 && NVN(uint32_t, EventGetValue, const void *)(world.event) == 0);

	// A second recording from the same command buffer, and an empty third one.
	NVN(void, CommandBufferBeginRecording, void *)(cb);
	copy(X_AT, Y_AT + 16);
	update(X_AT, "third");
	uint64_t second = NVN(uint64_t, CommandBufferEndRecording, void *)(cb);
	NVN(void, CommandBufferBeginRecording, void *)(cb);
	uint64_t empty = NVN(uint64_t, CommandBufferEndRecording, void *)(cb);
	CHECK(7, second != 0 && second != first && empty != 0 && empty != second);

	NVN(void, QueueSubmitCommands, void *, int, const uint64_t *)(world.queue, 2, (uint64_t[]){first, empty});
	CHECK(8, memcmp(x, "second", 7) == 0 && memcmp(y, "first", 6) == 0 && y[16] == 0);
	CHECK(9, NVN(uint32_t, EventGetValue, const void *)(world.event) == 9);
	NVN(void, QueueSubmitCommands, void *, int, const uint64_t *)(world.queue, 1, &second);
	CHECK(10, memcmp(x, "third", 6) == 0 && memcmp(y + 16, "second", 7) == 0 && memcmp(y, "first", 6) == 0);
	// The same handle again: the copy now sees what the last submit left behind.
	NVN(void, QueueSubmitCommands, void *, int, const uint64_t *)(world.queue, 1, &second);
	CHECK(11, memcmp(y + 16, "third", 6) == 0);
	NVN(void, QueueFlush, void *)(world.queue);
	NVN(void, QueueFinish, void *)(world.queue);
	CHECK(12, world.canary == CANARY);
	return 1;
}

// Presents four frames at one refresh each: three waits of a sixtieth of a second.
static int test_nvn_present(void) {
	int step = commands_set_up();
	if (step != 1) return step;
	_Alignas(8) uint8_t window_builder[0x40];
	const void *window_textures[2] = {world.textures[0], world.textures[1]};
	CHECK(1, make_texture(world.textures[0], 1, FORMAT_RGBA8, 64, 32, 1, 1, 0) != 0 &&
				 make_texture(world.textures[1], 1, FORMAT_RGBA8, 64, 32, 1, 1, 0x2000) != 0);
	NVN(void, WindowBuilderSetDefaults, void *)(window_builder);
	NVN(void, WindowBuilderSetDevice, void *, void *)(window_builder, world.device);
	NVN(void, WindowBuilderSetTextures, void *, int, const void *const *)(window_builder, 2, window_textures);
	NVN(void, WindowBuilderSetPresentInterval, void *, int)(window_builder, 1);
	CHECK(2, NVN(uint8_t, WindowInitialize, void *, const void *)(world.window, window_builder) == 1);
	NVN(void, WindowSetCrop, void *, int, int, int, int)(world.window, 0, 0, 64, 32);
	NVN(uint8_t, SyncInitialize, void *, void *)(world.sync, world.device);
	int64_t start = GetSystemTick();
	for (int frame = 0; frame < 4; frame++) {
		int index = -1;
		CHECK(3, NVN(int, WindowAcquireTexture, void *, void *, int *)(world.window, world.sync, &index) == 0);
		NVN(void, QueuePresentTexture, void *, void *, int)(world.queue, world.window, index);
	}
	int64_t ms = (GetSystemTick() - start) * 1000 / GetSystemTickFrequency();
	CHECK(4, ms >= 49 && ms < 1000);
	return 1;
}

// Ends in the runtime's report for a command recorded outside a recording.
static int test_nvn_not_recording(void) {
	int step = commands_set_up();
	if (step != 1) return step;
	NVN(void, CommandBufferDrawArrays, void *, int, int, int)(world.command_buffer, 4, 0, 3);
	return 0;
}

// Ends in the runtime's report for submitting a handle the game has declared finished.
static int test_nvn_finalized_handle(void) {
	int step = commands_set_up();
	if (step != 1) return step;
	NVN(void, CommandBufferBeginRecording, void *)(world.command_buffer);
	NVN(void, CommandBufferDrawArrays, void *, int, int, int)(world.command_buffer, 4, 0, 3);
	uint64_t handle = NVN(uint64_t, CommandBufferEndRecording, void *)(world.command_buffer);
	NVN(void, QueueSubmitCommands, void *, int, const uint64_t *)(world.queue, 1, &handle);
	NVN(void, DeviceFinalizeCommandHandle, void *, uint64_t)(world.device, handle);
	NVN(void, QueueSubmitCommands, void *, int, const uint64_t *)(world.queue, 1, &handle);
	return 0;
}

// --- 21: one handheld and local profile ---
extern void PadInit(void) IMPORT("_ZN2nn3hid14InitializeNpadEv");
extern void SetStyles(uint32_t) IMPORT("_ZN2nn3hid24SetSupportedNpadStyleSetENS_4util10BitFlagSetILi32ENS0_12NpadStyleTagEEE");
extern void SetIds(const uint32_t *, size_t) IMPORT("_ZN2nn3hid22SetSupportedNpadIdTypeEPKjm");
extern void Activation(int) IMPORT("_ZN2nn3hid29SetNpadHandheldActivationModeENS0_26NpadHandheldActivationModeE");
extern uint32_t Style(const uint32_t *) IMPORT("_ZN2nn3hid15GetNpadStyleSetERKj");
extern void ReadPad(void *, const uint32_t *) IMPORT("_ZN2nn3hid12GetNpadStateEPNS0_17NpadHandheldStateERKj");
extern void ReadExternal(void *, const uint32_t *) IMPORT("_ZN2nn3hid12GetNpadStateEPNS0_16NpadFullKeyStateERKj");
extern int Touch(void *, int) IMPORT("_ZN2nn3hid20GetTouchScreenStatesILm16EEEiPNS0_16TouchScreenStateIXT_EEEi");
extern void PseudoId(void *) IMPORT("_ZN2nn2oe17GetPseudoDeviceIdEPNS_4util4UuidE");
extern int FormatText(char *, size_t, const char *, ...) IMPORT("_ZN2nn4util9TSNPrintfEPcmPKcz");

static int test_pad(void) {
	uint32_t ids[] = {0, 32};
	PadInit();
	SetStyles(3);
	Activation(0);
	SetIds(ids, 2);
	uint32_t style = Style(ids + 1);
	CHECK(1, Style(ids) == 0 && (style == 0 || style == 2));
	struct { uint64_t fields[5], canary; } sample = {.canary = CANARY};
	uint64_t empty[5] = {0};
	memset(sample.fields, 0xff, sizeof sample.fields);
	ReadExternal(&sample, ids);
	CHECK(2, memcmp(sample.fields, empty, sizeof empty) == 0 && sample.canary == CANARY);
	ReadPad(&sample, ids + 1);
	if (style) {
		uint64_t first = sample.fields[0];
		ReadPad(&sample, ids + 1);
		CHECK(3, first != 0 && sample.fields[0] > first && sample.fields[4] == 3);
	} else CHECK(4, memcmp(sample.fields, empty, sizeof empty) == 0);
	SetStyles(1);
	CHECK(5, !Style(ids + 1));
	SetStyles(3);
	SetIds(ids, 1);
	CHECK(6, !Style(ids + 1));
	SetIds(ids, 2);
	CHECK(7, Style(ids + 1) == style);
	CHECK(8, Touch(&sample, 0) == 0 && sample.canary == CANARY);
	struct { uint8_t uuid[16]; uint64_t canary; } local = {.canary = CANARY};
	uint8_t other[16];
	PseudoId(local.uuid);
	PseudoId(other);
	CHECK(9, local.canary == CANARY && !memcmp(local.uuid, other, sizeof other));
	CHECK(10, local.uuid[6] >> 4 == 4 && local.uuid[8] >> 6 == 2);
	char text[8];
	CHECK(11, FormatText(text, sizeof text, "%s-%d", "pad", 32) == 6 && !memcmp(text, "pad-32", 7));
	printf("PAD connected=%d\n", style == 2);
	return 1;
}

// --- 22: non-blocking wakeups, readiness and error reporting ---
extern int Wake(uint64_t, int) IMPORT("_ZN2nn6socket7EventFdEmNS0_12EventFdFlagsE");
extern int ReadWake(int, uint64_t *) IMPORT("_ZN2nn6socket11EventFdReadEiPm");
extern int WriteWake(int, uint64_t) IMPORT("_ZN2nn6socket12EventFdWriteEim");
extern int SelectWake(int, void *, void *, void *, const int64_t *) IMPORT("_ZN2nn6socket6SelectEiPNS0_5FdSetES2_S2_PNS0_7TimeValE");
extern int CloseWake(int) IMPORT("_ZN2nn6socket5CloseEi");
extern int LastSocketError(void) IMPORT("_ZN2nn6socket12GetLastErrorEv");
extern int TranslateFd(int) IMPORT("_nnmusl_socket_TranslateNnmuslFileDescriptorOrPassThrough");
extern int OfflineSocket(int, int, int) IMPORT("_ZN2nn6socket6SocketENS0_6FamilyENS0_4TypeENS0_8ProtocolE");

static int test_wake(void) {
	int fd = Wake(0, 4);
	CHECK(1, fd >= 0 && fd < 1024 && TranslateFd(fd) == fd);
	uint64_t value = 42, read_set[16] = {0}, bit = 1ull << (fd % 64);
	int64_t timeout[] = {0, 1000};
	read_set[fd / 64] = bit;
	CHECK(2, SelectWake(fd + 1, read_set, NULL, NULL, timeout) == 0 && !read_set[fd / 64] && timeout[1] == 1000);
	CHECK(3, ReadWake(fd, &value) == -1 && LastSocketError() == 11 && value == 42);
	CHECK(4, !WriteWake(fd, 7) && !WriteWake(fd, 8));
	read_set[fd / 64] = bit;
	CHECK(5, SelectWake(fd + 1, read_set, NULL, NULL, timeout) == 1 && read_set[fd / 64] == bit);
	CHECK(6, !ReadWake(fd, &value) && value == 15);
	CHECK(7, CloseWake(fd) == 0 && CloseWake(fd) == -1 && LastSocketError() == 9);
	CHECK(8, SelectWake(fd + 1, read_set, NULL, NULL, timeout) == -1 && read_set[fd / 64] == bit);
	CHECK(9, SelectWake(1025, NULL, NULL, NULL, timeout) == -1 && LastSocketError() == 22);
	CHECK(10, Wake(0, 2) == -1 && LastSocketError() == 22);
	fd = Wake(2, 5);
	CHECK(11, fd >= 0 && !ReadWake(fd, &value) && value == 1 && !ReadWake(fd, &value) && value == 1);
	CHECK(12, ReadWake(fd, &value) < 0 && !CloseWake(fd));
	CHECK(13, OfflineSocket(2, 2, 0) == -1 && LastSocketError() != 0);
	return 1;
}

// --- 23: 5.1 PCM played through the Brick's stereo sink ---
extern int ListOutputs(char *, int) IMPORT("_ZN2nn5audio13ListAudioOutsEPNS0_12AudioOutInfoEi");
extern void InitAudio(void *) IMPORT("_ZN2nn5audio27InitializeAudioOutParameterEPNS0_17AudioOutParameterE");
extern int OpenAudio(void *, SystemEvent *, const char *, const void *)
	IMPORT("_ZN2nn5audio12OpenAudioOutEPNS0_8AudioOutEPNS_2os11SystemEventEPKcRKNS0_17AudioOutParameterE");
extern int AudioStart(void *) IMPORT("_ZN2nn5audio13StartAudioOutEPNS0_8AudioOutE");
extern int AudioStop(void *) IMPORT("_ZN2nn5audio12StopAudioOutEPNS0_8AudioOutE");
extern void AudioClose(void *) IMPORT("_ZN2nn5audio13CloseAudioOutEPNS0_8AudioOutE");
extern int AudioState(void *) IMPORT("_ZN2nn5audio16GetAudioOutStateEPKNS0_8AudioOutE");
extern void SetBuffer(void *, void *, size_t, size_t) IMPORT("_ZN2nn5audio21SetAudioOutBufferInfoEPNS0_14AudioOutBufferEPvmm");
extern bool AppendBuffer(void *, void *) IMPORT("_ZN2nn5audio20AppendAudioOutBufferEPNS0_8AudioOutEPNS0_14AudioOutBufferE");
extern void *Released(void *) IMPORT("_ZN2nn5audio25GetReleasedAudioOutBufferEPNS0_8AudioOutE");
extern bool WaitRelease(SystemEvent *, int64_t) IMPORT("_ZN2nn2os20TimedWaitSystemEventEPNS0_15SystemEventTypeENS_8TimeSpanE");

static int test_audio(void) {
	char name[256];
	int n = ListOutputs(name, 1);
	struct { uint32_t rate; uint16_t channels, tag; } p;
	InitAudio(&p);
	CHECK(1, p.tag == 0xcafe && !p.rate && !p.channels);
	if (n == 0) {
		printf("AUDIO no device\n");
		return 1;
	}
	CHECK(2, n == 1 && name[0]);
	struct { uint64_t out[45]; uint64_t canary; } storage = {.canary = CANARY};
	void *out = storage.out;
	SystemEvent event;
	p.rate = 48000;
	p.channels = 6;
	CHECK(3, !OpenAudio(out, &event, name, &p) && AudioState(out) == 1);
	static int16_t silence[2][600 * 6];
	uint64_t buffers[2][5] = {0};
	SetBuffer(buffers[0], silence[0], sizeof silence[0], sizeof silence[0] + 12);
	CHECK(4, !AppendBuffer(out, buffers[0]));
	for (int i = 0; i < 2; i++) {
		SetBuffer(buffers[i], silence[i], sizeof silence[i], sizeof silence[i]);
		CHECK(5, AppendBuffer(out, buffers[i]) && !AppendBuffer(out, buffers[i]));
	}
	CHECK(6, !Released(out) && !TryWaitSystemEvent(&event));
	CHECK(7, !AudioStart(out) && AudioState(out) == 0);
	int count = 0;
	while (count < 2) {
		CHECK(8, WaitRelease(&event, 2000000000));
		void *b;
		while ((b = Released(out))) {
			CHECK(9, count < 2 && b == buffers[count]);
			count++;
		}
	}
	CHECK(10, !AudioStop(out) && AudioState(out) == 1);
	AudioClose(out);
	CHECK(11, storage.canary == CANARY);
	printf("AUDIO released=%d\n", count);
	return 1;
}

// --- 24: offline platform service replacements ---
extern uint32_t NsdResolve(char *, const char *) IMPORT("_ZN2nn3nsd7ResolveEPNS0_4FqdnERKS1_");
extern uint32_t NsdResolveEx(char *, const char *) IMPORT("_ZN2nn3nsd9ResolveExEPNS0_4FqdnERKS1_");
extern uint32_t CurrentProxy(void *) IMPORT("_ZN2nn4nifm22GetCurrentProxySettingEPNS0_12ProxySettingE");
extern int nnsocketResolverGetOption(void *, int);
extern int nnsocketResolverSetOption(const void *);
extern int nnsocketGetLastErrno(void);
extern void *nnsocketGetHostByNameWithOptions(const char *, const void *, size_t);
extern int SslGetConnectionId(void *, uint64_t *) IMPORT("nnsslConnectionGetConnectionId");
extern void PresenceConstruct(void *) IMPORT("_ZN2nn7friends12UserPresenceC1Ev");
extern uint32_t PresenceInitialize(void *, const uint64_t *) IMPORT("_ZN2nn7friends12UserPresence10InitializeERKNS_7account3UidE");
extern uint32_t FriendsInitialize(void) IMPORT("_ZN2nn7friends10InitializeEv");
extern void QueueConstruct(void *) IMPORT("_ZN2nn7friends17NotificationQueueC1Ev");
extern uint32_t QueueInitialize(void *, const uint64_t *) IMPORT("_ZN2nn7friends17NotificationQueue10InitializeERKNS_7account3UidE");
extern SystemEvent *QueueEvent(void *) IMPORT("_ZN2nn7friends17NotificationQueue14GetSystemEventEv");

static int test_platform_services(void) {
	struct { char in[256]; char out[256]; uint64_t canary; } n = {.canary = CANARY};
	memset(n.in, 0, sizeof n.in);
	memcpy(n.in, "offline.test.invalid", 21);
	memset(n.out, 0xa5, sizeof n.out);
	CHECK(1, NsdResolve(n.out, n.in) != 0);
	for (int i = 0; i < 256; i++) CHECK(2, (unsigned char)n.out[i] == 0xa5);
	CHECK(3, NsdResolveEx(n.out, n.in) != 0);
	for (int i = 0; i < 256; i++) CHECK(4, (unsigned char)n.out[i] == 0xa5);
	CHECK(5, n.canary == CANARY);
	CHECK(20, CurrentProxy(n.out) != 0 && (unsigned char)n.out[0] == 0xa5);
	CHECK(21, nnsocketResolverGetOption(n.out, 10001) == -1 && LastSocketError() != 11);
	CHECK(22, nnsocketResolverSetOption(n.out) == -1 && nnsocketGetLastErrno() == LastSocketError());
	CHECK(23, nnsocketGetHostByNameWithOptions(n.in, NULL, 0) == NULL && LastSocketError() == 100);
	CHECK(24, nnsocketResolverGetOption(NULL, 0) == -1 && LastSocketError() == 22);

	struct { uint64_t id; uint64_t canary; } c = {.id = ~0ull, .canary = CANARY};
	char dummy[16] = {0};
	CHECK(6, SslGetConnectionId(dummy, &c.id) != 0 && c.id == 0 && c.canary == CANARY);

	uint64_t uid[2] = {0x1111222233334444ull, 0x5555666677778888ull};
	uint64_t zero[2] = {0, 0};
	struct { uint64_t pre; uint8_t data[224]; uint64_t post; } pr = {.pre = CANARY, .post = CANARY};
	memset(pr.data, 0xa5, sizeof pr.data);
	PresenceConstruct(pr.data);
	for (int i = 0; i < 224; i++) CHECK(7, pr.data[i] == 0);
	CHECK(8, PresenceInitialize(pr.data, uid) != 0 && pr.pre == CANARY && pr.post == CANARY);

	CHECK(9, FriendsInitialize() == 0);
	struct { uint64_t pre; uint8_t data[104]; uint64_t post; } q[2];
	for (int i = 0; i < 2; i++) {
		q[i].pre = q[i].post = CANARY;
		memset(q[i].data, 0xa5 + i, sizeof q[i].data);
		QueueConstruct(q[i].data);
		CHECK(10, QueueEvent(q[i].data) == NULL);
	}
	for (int i = 0; i < 2; i++) CHECK(11, QueueInitialize(q[i].data, zero) != 0);
	CHECK(12, QueueEvent(q[0].data) == NULL && QueueEvent(q[1].data) == NULL);
	for (int i = 0; i < 2; i++) CHECK(13, QueueInitialize(q[i].data, uid) == 0);
	SystemEvent *e[2] = {QueueEvent(q[0].data), QueueEvent(q[1].data)};
	CHECK(14, e[0] && e[1] && e[0] != e[1]);
	CHECK(15, QueueEvent(q[0].data) == e[0] && QueueEvent(q[1].data) == e[1]);
	CHECK(16, !TryWaitSystemEvent(e[0]) && !TryWaitSystemEvent(e[1]));
	CHECK(17, !TryWaitSystemEvent(e[0]) && !TryWaitSystemEvent(e[1]));
	for (int i = 0; i < 2; i++) CHECK(18, q[i].pre == CANARY && q[i].post == CANARY);
	CHECK(19, pr.pre == CANARY && pr.post == CANARY && n.canary == CANARY && c.canary == CANARY);
	return 1;
}

// --- 25, 26: media buffers borrow caller storage, even when replaced ---
extern void MovieConstruct(void *) IMPORT("_ZN5movie6BufferC1Ev");
extern void MovieDestroy(void *) IMPORT("_ZN5movie6BufferD1Ev");
extern void MovieSetData(void *, void *, size_t) IMPORT("_ZN5movie6Buffer18SetDataAndCapacityEPvm");
extern void MovieSetRange(void *, int, int) IMPORT("_ZN5movie6Buffer8SetRangeEii");
extern void *MovieData(const void *) IMPORT("_ZNK5movie6Buffer4DataEv");
extern int MovieSize(const void *) IMPORT("_ZNK5movie6Buffer4SizeEv");
extern int MovieOffset(const void *) IMPORT("_ZNK5movie6Buffer6OffsetEv");

static int test_movie_buffer(bool invalid) {
	struct { uint64_t obj[8], guard; } storage = {.guard = CANARY};
	uint8_t a[32] = {0}, b[32] = {0};
	void *obj = storage.obj;
	memset(obj, 0xa5, sizeof storage.obj);
	MovieConstruct(obj);
	CHECK(1, !MovieData(obj) && !MovieSize(obj) && !MovieOffset(obj));
	MovieSetData(obj, a, sizeof a);
	MovieSetRange(obj, 9, invalid ? 24 : 23);
	CHECK(2, MovieOffset(obj) == 9 && MovieSize(obj) == 23 && MovieData(obj) == a + 9);
	*(uint8_t *)MovieData(obj) = 5;
	MovieSetData(obj, b, sizeof b);
	CHECK(3, MovieData(obj) == b + 9 && a[9] == 5);
	MovieSetRange(obj, 32, 0);
	CHECK(4, MovieData(obj) == b + 32 && !MovieSize(obj));
	MovieDestroy(obj);
	CHECK(5, storage.guard == CANARY && a[9] == 5 && !b[9]);
	return 1;
}

// --- 27: buffer -> RGBA8 texture -> buffer with a scissored, masked color clear in between, replayed ---

enum { Q_W = 16, Q_H = 8, Q_TEXTURE_AT = 0x8000, Q_SOURCE_AT = 0xc000, Q_DEST_AT = 0xd000, Q_SOURCE_PITCH = 80, Q_DEST_PITCH = 96 };

static uint8_t queue_pixel(int x, int y, int c, int bias) {
	return (uint8_t)(x * 7 + y * 13 + c * 29 + 1 + bias);
}

// What the texture holds after the clears, for source data made with `bias`.
static uint8_t queue_expect(int x, int y, int c, int bias) {
	uint8_t v = queue_pixel(x, y, c, bias);
	if (x >= 4 && x < 12 && y >= 2 && y < 6 && (c == 0 || c == 2)) v = 255; // scissor 4,2 8x4, mask R|B, color 1.0
	if (x >= 6 && x < 9 && y >= 3 && y < 5 && (c == 1 || c == 3)) v = c == 1 ? 0 : 255; // scissor 6,3 3x2, mask G|A
	return v;
}

static void queue_fill_source(uint8_t *source, int bias) {
	memset(source, 0xee, (size_t)Q_SOURCE_PITCH * Q_H);
	for (int y = 0; y < Q_H; y++)
		for (int x = 0; x < Q_W; x++)
			for (int c = 0; c < 4; c++) source[y * Q_SOURCE_PITCH + x * 4 + c] = queue_pixel(x, y, c, bias);
}

// 0 when the destination holds the expected pixels and every padding byte is still the sentinel.
static int queue_check_dest(const uint8_t *dest, int bias) {
	for (int y = 0; y < Q_H; y++)
		for (int b = 0; b < Q_DEST_PITCH; b++) {
			uint8_t got = dest[y * Q_DEST_PITCH + b];
			uint8_t want = b < Q_W * 4 ? queue_expect(b / 4, y, b % 4, bias) : 0xcc;
			if (got != want) return 1;
		}
	return 0;
}

static int test_nvn_queue_clear(void) {
	int step = commands_set_up();
	if (step != 1) return step;
	void *cb = world.command_buffer, *texture = world.textures[0];
	uint8_t *source = world.pool_memory + Q_SOURCE_AT, *dest = world.pool_memory + Q_DEST_AT;
	uint64_t source_address = (uintptr_t)source, dest_address = (uintptr_t)dest;
	CHECK(1, make_texture(texture, 1, FORMAT_RGBA8, Q_W, Q_H, 1, 1, Q_TEXTURE_AT) >= (size_t)Q_W * Q_H * 4);

	queue_fill_source(source, 0);
	memset(dest, 0xcc, (size_t)Q_DEST_PITCH * Q_H);
	struct { int32_t box[6]; } whole = {{0, 0, 0, Q_W, Q_H, 1}};
	const void *targets[1] = {texture};
	float first[4] = {1.0f, 0.25f, 1.0f, 0.75f}, second[4] = {0.0f, 0.0f, 0.0f, 1.0f};

	NVN(void, CommandBufferBeginRecording, void *)(cb);
	NVN(void, CommandBufferSetCopyRowStride, void *, ptrdiff_t)(cb, Q_SOURCE_PITCH);
	NVN(void, CommandBufferCopyBufferToTexture, void *, uint64_t, const void *, const void *, const void *, int)(
		cb, source_address, texture, NULL, &whole, 0);
	NVN(void, CommandBufferSetRenderTargets, void *, int, const void *const *, const void *const *, const void *, const void *)(
		cb, 1, targets, NULL, NULL, NULL);
	NVN(void, CommandBufferSetScissor, void *, int, int, int, int)(cb, 4, 2, 8, 4);
	NVN(void, CommandBufferClearColor, void *, int, const float *, int)(cb, 0, first, 1 | 4);
	NVN(void, CommandBufferSetScissor, void *, int, int, int, int)(cb, 6, 3, 3, 2);
	NVN(void, CommandBufferClearColor, void *, int, const float *, int)(cb, 0, second, 2 | 8);
	NVN(void, CommandBufferSetCopyRowStride, void *, ptrdiff_t)(cb, Q_DEST_PITCH);
	NVN(void, CommandBufferCopyTextureToBuffer, void *, const void *, const void *, const void *, uint64_t, int)(
		cb, texture, NULL, &whole, dest_address, 0);
	uint64_t handle = NVN(uint64_t, CommandBufferEndRecording, void *)(cb);
	CHECK(2, handle != 0);

	// Nothing happens before the submit.
	CHECK(3, dest[0] == 0xcc && dest[Q_DEST_PITCH * Q_H - 1] == 0xcc);
	NVN(void, QueueSubmitCommands, void *, int, const uint64_t *)(world.queue, 1, &handle);
	NVN(void, QueueFinish, void *)(world.queue);
	CHECK(4, queue_check_dest(dest, 0) == 0);
	// The source buffer, padding included, is only read.
	for (int y = 0; y < Q_H; y++) CHECK(5, source[y * Q_SOURCE_PITCH + Q_W * 4] == 0xee && source[y * Q_SOURCE_PITCH + Q_SOURCE_PITCH - 1] == 0xee);

	// Replay of the same handle with new source data and a cleared destination: everything runs again, in order.
	queue_fill_source(source, 50);
	memset(dest, 0xcc, (size_t)Q_DEST_PITCH * Q_H);
	NVN(void, QueueSubmitCommands, void *, int, const uint64_t *)(world.queue, 1, &handle);
	NVN(void, QueueFinish, void *)(world.queue);
	CHECK(6, queue_check_dest(dest, 50) == 0);
	CHECK(7, world.canary == CANARY);
	return 1;
}

static int test_aoc(void) {
	CHECK(1, CountAddOnContent() == 1);
	int32_t idx[2] = {-1, -1};
	CHECK(2, ListAddOnContent(idx, 0, 1) == 1 && idx[0] == 1 && idx[1] == -1);
	CHECK(3, ListAddOnContent(idx, 1, 1) == 0 && ListAddOnContent(idx, -1, 1) == 0 && ListAddOnContent(idx, 0, 0) == 0);
	return 1;
}

int fixture_main(int mode) {
	int result;
	arm_canaries();
	switch (mode) {
	case 0: result = test_mutex(); break;
	case 1: result = test_event(); break;
	case 2: result = test_semaphore(); break;
	case 3: result = test_condition_variable(); break;
	case 4: result = test_reader_writer_lock(); break;
	case 5: result = test_multi_wait(); break;
	case 6: result = test_tls(); break;
	case 7: result = test_ticks(); break;
	case 8: result = test_memory(); break;
	case 9: result = test_thread_properties(); break;
	case 10: result = test_libc(); break;
	case 11: AbortImpl("fixture condition", "fixture_main", "rtfixture.c", 123);
	case 12: result = test_fs(); break;
	case 13: result = test_c_paths(); break;
	case 14: result = test_services(); break;
	case 15: result = test_nvn_lookup(); break;
	case 16: result = test_nvn_objects(); break;
	case 17: result = test_nvn_commands(); break;
	case 18: result = test_nvn_present(); break;
	case 19: result = test_nvn_not_recording(); break;
	case 20: result = test_nvn_finalized_handle(); break;
	case 21: result = test_pad(); break;
	case 22: result = test_wake(); break;
	case 23: result = test_audio(); break;
	case 24: result = test_platform_services(); break;
	case 25: result = test_movie_buffer(false); break;
	case 26: result = test_movie_buffer(true); break;
	case 27: result = test_nvn_queue_clear(); break;
	case 28: result = test_aoc(); break;
	default: return 0;
	}
	return result == 1 && !canaries_intact() ? -100 : result;
}

// --- start-up sequence, as the loader's --run drives it ---

static int startup_result, init_order;

void nninitStartup(void) {
	arm_canaries();
	startup_result = set_up_heap();
}

// DT_INIT. A real module registers its TLS here and then runs its static constructors, which already allocate.
void fixture_init(void) {
	void *p = startup_result == 1 ? Allocate(&heap.allocator, 32) : NULL;
	init_order = register_tls() == 2 && p != NULL ? 1 : -1;
	Free(&heap.allocator, p);
}

void nnMain(void) {
	int argc = GetHostArgc();
	char **argv = GetHostArgv();
	printf("MAIN startup=%d init=%d tls=%d argc=%d last_argument=%s\n", startup_result, init_order,
		   thread_pointer()[16] == tls_image[0], argc, argv[argc - 1]);
}
