// nn::os: threads, locks, events, multi-wait and ticks, implemented on Linux futexes and pthreads.
// The game allocates the storage of every object below and passes a pointer in, so each structure has to fit
// in the size the SDK headers give it. The SDK's own layout is kept wherever the SDK documents a field through
// an accessor; the remaining bytes hold this implementation's state.
#define _GNU_SOURCE
#include "rt.h"
#include "sync.h"
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/random.h>

// Switch counter frequency. Ticks are reported at this rate because modules may assume it.
#define TICKS_PER_SECOND 19200000
// Cores 0-2 and the main thread priority, as granted by the title's NPDM.
#define AVAILABLE_CORE_MASK 0x7ull
#define MAIN_THREAD_PRIORITY 44
#define MAIN_THREAD_STACK_SIZE 0x100000
// Host threads carry the static TLS block and host C library frames on top of what the game asked for.
#define HOST_STACK_MARGIN 0x20000
// Size reserved for the module's own static TLS block (see `tls` below).
#define GAME_TLS_SIZE 0x2000
#define TCB_SIZE 16

enum { THREAD_NOT_INITIALIZED = 0, THREAD_INITIALIZED = 1, THREAD_STARTED = 3, THREAD_EXITED = 4 };

typedef struct ThreadType {
	uint8_t sdk_lists[64];
	uint8_t state; // read without the lock by multi-wait: written with atomic stores
	uint8_t pad0[3];
	int16_t priority;
	uint8_t pad1[26];
	void *argument;
	void (*function)(void *);
	uint8_t pad2[8];
	pthread_t host;
	uint64_t core_mask;
	size_t stack_size;
	int32_t ideal_core;
	_Atomic uint32_t cs;
	_Atomic uint32_t exited; // condition variable: state became THREAD_EXITED
	uint8_t pad3[228];
	char name[32];
	const char *name_pointer;
	uint8_t pad4[16];
	uint64_t id;
} ThreadType;
_Static_assert(offsetof(ThreadType, state) == 64 && offsetof(ThreadType, priority) == 68, "ThreadType layout");
_Static_assert(offsetof(ThreadType, name) == 384 && offsetof(ThreadType, name_pointer) == 416, "ThreadType layout");
_Static_assert(offsetof(ThreadType, id) == 440 && sizeof(ThreadType) == 448, "ThreadType layout");

typedef struct {
	uint8_t state;
	uint8_t recursive;
	uint8_t pad0[2];
	int32_t lock_level;
	int32_t nest_count;
	uint32_t pad1;
	ThreadType *owner;
	_Atomic uint32_t cs;
	uint32_t pad2;
} MutexType;
_Static_assert(sizeof(MutexType) == 32, "MutexType layout");

typedef struct {
	uint8_t state;
	uint8_t pad[3];
	_Atomic uint32_t cv;
} ConditionVariableType;
_Static_assert(sizeof(ConditionVariableType) == 8, "ConditionVariableType layout");

typedef struct {
	void *sdk_waiters[2];
	uint8_t signaled; // read without the lock by multi-wait: written with atomic stores
	uint8_t initially_signaled;
	uint8_t auto_clear;
	uint8_t state;
	uint32_t broadcasts; // manual-clear signals so far; lets a waiter notice a signal that was cleared again
	uint32_t pad0;
	_Atomic uint32_t cs;
	_Atomic uint32_t cv;
	uint32_t pad1;
} EventType;
_Static_assert(sizeof(EventType) == 40, "EventType layout");

enum { SYSTEM_EVENT_IS_EVENT = 1 };

typedef struct {
	EventType event;
	uint8_t kind;
	uint8_t pad[7];
} SystemEventType;
_Static_assert(offsetof(SystemEventType, kind) == 40, "SystemEventType layout");

typedef struct {
	void *sdk_waiters[2];
	uint8_t state;
	uint8_t pad0[3];
	int32_t count;
	int32_t max_count;
	_Atomic uint32_t cs;
	_Atomic uint32_t cv;
	uint32_t pad1;
} SemaphoreType;
_Static_assert(sizeof(SemaphoreType) == 40, "SemaphoreType layout");

typedef struct {
	_Atomic uint32_t cs;
	uint32_t readers;
	uint32_t write_count;
	uint32_t waiting_writers;
	uint8_t state;
	uint8_t pad0[3];
	uint32_t owner_reads; // read locks taken by the thread that holds the write lock
	ThreadType *owner;	  // thread holding the write lock
	uint32_t pad1;
	_Atomic uint32_t cv_readers;
	_Atomic uint32_t cv_writers;
	uint32_t pad2;
} ReaderWriterLockType;
_Static_assert(sizeof(ReaderWriterLockType) == 48, "ReaderWriterLockType layout");

typedef struct ListNode {
	struct ListNode *next, *prev;
} ListNode;

typedef struct {
	uint8_t state;
	uint8_t pad0[7];
	ListNode holders;
	uint8_t pad1[24];
} MultiWaitType;
_Static_assert(sizeof(MultiWaitType) == 48, "MultiWaitType layout");

enum { HOLDER_EVENT = 1, HOLDER_THREAD = 2 };

typedef struct {
	uintptr_t kind;
	ListNode node;
	void *sdk_object_node[2];
	MultiWaitType *multi_wait;
	void *object;
	uintptr_t user_data;
} MultiWaitHolderType;
_Static_assert(offsetof(MultiWaitHolderType, user_data) == 56 && sizeof(MultiWaitHolderType) == 64, "holder layout");

// The module reads its thread-local variables at fixed offsets from tpidr_el0, starting right after the
// 16-byte thread control block. On Linux that is where the executable's own static TLS block lives, so this
// executable reserves the start of it for the module. It must stay the only thread-local object in the
// executable (rt_init verifies the address); host libraries get their TLS after the executable's.
static __thread struct {
	uint8_t game[GAME_TLS_SIZE];
	ThreadType *current;
	uint32_t socket_error;
} tls;

uint32_t *rt_socket_error(void) {
	return &tls.socket_error;
}

static struct {
	const uint8_t *image;
	size_t file_size;
	int registered;
} tls_template;

static ThreadType main_thread;
static size_t program_size;
static int host_argc;
static char **host_argv;
static _Atomic uint64_t next_thread_id = 1;
static _Atomic int thread_count;
static _Atomic size_t stack_total;

// Multi-wait: every state change a holder can observe bumps one global sequence number, and waiters sleep on
// it. Only the wake-up system call depends on whether anyone is waiting.
static _Atomic uint32_t multiwait_seq;
static _Atomic uint32_t multiwait_waiters;

static void multiwait_notify(void) {
	atomic_fetch_add(&multiwait_seq, 1);
	if (atomic_load(&multiwait_waiters) != 0) futex_wake(&multiwait_seq, INT_MAX);
}

size_t rt_program_size(void) {
	return program_size;
}

void rt_thread_stats(size_t *total, int *count) {
	*total = atomic_load(&stack_total);
	*count = atomic_load(&thread_count);
}

// --- ticks and sleeping ---

// 19,200,000 / 1,000,000,000 = 12 / 625.
// ceil(2^64 / 625) = 29514790517935283: exact for all tv_nsec * 12 < 1.2e10.
static int64_t get_system_tick(void) {
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	uint64_t x = (uint64_t)t.tv_nsec * 12u;
	uint64_t frac = (uint64_t)(((__uint128_t)x * 29514790517935283ull) >> 64);
	return (int64_t)t.tv_sec * TICKS_PER_SECOND + (int64_t)frac;
}

static int64_t get_system_tick_frequency(void) {
	return TICKS_PER_SECOND;
}

// 1,000,000,000 / 19,200,000 = 625 / 12 = 52 + 1/12.
// floor(u / 12) = floor((u >> 2) / 3); ceil(2^64 / 3) = 0x5555555555555556: exact for all u <= 2^63.
static int64_t convert_to_time_span(int64_t tick) {
	uint64_t u = tick < 0 ? (uint64_t)0 - (uint64_t)tick : (uint64_t)tick;
	uint64_t q12 = (uint64_t)(((__uint128_t)(u >> 2) * 0x5555555555555556ull) >> 64);
	uint64_t ns = u * 52u + q12;
	return tick < 0 ? (int64_t)((uint64_t)0 - ns) : (int64_t)ns;
}

static void sleep_thread(int64_t ns) {
	if (ns <= 0) return;
	struct timespec t = {.tv_sec = ns / 1000000000, .tv_nsec = ns % 1000000000};
	while (clock_nanosleep(CLOCK_MONOTONIC, 0, &t, &t) == EINTR) {}
}

static void yield_thread(void) {
	sched_yield();
}

// --- threads ---

static ThreadType *get_current_thread(void) {
	return tls.current;
}

static void set_initial_thread_name(ThreadType *t) {
	snprintf(t->name, sizeof t->name, "Thread_0x%016lx", (unsigned long)(uintptr_t)t);
	t->name_pointer = t->name;
}

static void apply_host_thread_name(ThreadType *t) {
	// Renaming the main thread would rename the process.
	if (t == &main_thread) return;
	char name[16];
	snprintf(name, sizeof name, "%.15s", t->name_pointer);
	pthread_setname_np(t->host, name);
}

static uint32_t create_thread_on_core(ThreadType *t, void (*function)(void *), void *argument, void *stack,
									  size_t stack_size, int priority, int core) {
	// The stack the game supplies is not used: the host thread gets its own, sized from the request.
	(void)stack;
	memset(t, 0, sizeof *t);
	t->function = function;
	t->argument = argument;
	t->stack_size = stack_size;
	t->priority = (int16_t)priority;
	t->ideal_core = core;
	t->core_mask = 1ull << core;
	t->id = atomic_fetch_add(&next_thread_id, 1);
	set_initial_thread_name(t);
	t->state = THREAD_INITIALIZED;
	atomic_fetch_add(&thread_count, 1);
	atomic_fetch_add(&stack_total, stack_size);
	return 0;
}

static uint32_t create_thread(ThreadType *t, void (*function)(void *), void *argument, void *stack,
							  size_t stack_size, int priority) {
	return create_thread_on_core(t, function, argument, stack, stack_size, priority, 0);
}

static uint32_t nnos_create_thread(ThreadType *t, void (*function)(void *), void *argument, void *stack,
								   size_t stack_size, int priority) {
	return create_thread(t, function, argument, stack, stack_size, priority) & 0x3fffff;
}

// Every running game thread, for the loader's stack report. Slots are claimed and released with single
// atomic operations so that a signal handler can walk the table.
enum { LIVE_THREADS_MAX = 256 };
static _Atomic(ThreadType *) live_threads[LIVE_THREADS_MAX];

static void live_thread(ThreadType *t, bool running) {
	for (int i = 0; i < LIVE_THREADS_MAX; i++) {
		ThreadType *expected = running ? NULL : t;
		if (atomic_compare_exchange_strong(&live_threads[i], &expected, running ? t : NULL)) return;
	}
}

void rt_signal_threads(int sig) {
	for (int i = 0; i < LIVE_THREADS_MAX; i++) {
		ThreadType *t = atomic_load(&live_threads[i]);
		if (t != NULL) pthread_kill(t->host, sig);
	}
}

const char *rt_thread_name(void) {
	return tls.current != NULL ? tls.current->name_pointer : "(not a game thread)";
}

static void *thread_entry(void *arg) {
	ThreadType *t = arg;
	tls.current = t;
	t->host = pthread_self(); // pthread_create may not have stored it yet
	live_thread(t, true);
	if (tls_template.file_size != 0) memcpy(tls.game, tls_template.image, tls_template.file_size);
	apply_host_thread_name(t);
	t->function(t->argument);
	live_thread(t, false);
	cs_enter(&t->cs);
	__atomic_store_n(&t->state, THREAD_EXITED, __ATOMIC_SEQ_CST);
	cv_broadcast(&t->exited);
	cs_leave(&t->cs);
	multiwait_notify();
	return NULL;
}

static void start_thread(ThreadType *t) {
	pthread_attr_t attr;
	pthread_attr_init(&attr);
	pthread_attr_setstacksize(&attr, (t->stack_size + HOST_STACK_MARGIN + 0xfff) & ~(size_t)0xfff);
	// Set before the thread exists: it may run to completion before pthread_create returns.
	__atomic_store_n(&t->state, THREAD_STARTED, __ATOMIC_SEQ_CST);
	int err = pthread_create(&t->host, &attr, thread_entry, t);
	pthread_attr_destroy(&attr);
	if (err != 0) rt_die("cannot start thread '%s': %s", t->name_pointer, strerror(err));
}

static void wait_thread(ThreadType *t) {
	cs_enter(&t->cs);
	while (t->state == THREAD_STARTED) cv_wait(&t->exited, &t->cs, NULL);
	cs_leave(&t->cs);
}

static void destroy_thread(ThreadType *t) {
	if (t->state != THREAD_INITIALIZED) {
		wait_thread(t);
		// The host thread still touches *t after announcing its exit; the game may free it once this returns.
		pthread_join(t->host, NULL);
	}
	atomic_fetch_sub(&thread_count, 1);
	atomic_fetch_sub(&stack_total, t->stack_size);
	__atomic_store_n(&t->state, THREAD_NOT_INITIALIZED, __ATOMIC_SEQ_CST);
}

static void set_thread_name_pointer(ThreadType *t, const char *name) {
	if (name == NULL) set_initial_thread_name(t);
	else t->name_pointer = name;
	if (t->state == THREAD_STARTED) apply_host_thread_name(t);
}

static void set_thread_name(ThreadType *t, const char *name) {
	if (name != NULL) {
		snprintf(t->name, sizeof t->name, "%s", name);
		name = t->name;
	}
	set_thread_name_pointer(t, name);
}

// Priorities and core masks are recorded and reported back but not applied to the host thread: the Brick has
// four cores where the game was given three, and the host scheduler places threads across all of them.
static int change_thread_priority(ThreadType *t, int priority) {
	cs_enter(&t->cs);
	int previous = t->priority;
	t->priority = (int16_t)priority;
	cs_leave(&t->cs);
	return previous;
}

static int get_thread_priority(const ThreadType *t) {
	return t->priority;
}

static uint64_t get_thread_id(const ThreadType *t) {
	return t->id;
}

static uint64_t get_thread_available_core_mask(void) {
	return AVAILABLE_CORE_MASK;
}

static void get_thread_core_mask(int *ideal_core, uint64_t *mask, const ThreadType *t) {
	if (ideal_core != NULL) *ideal_core = t->ideal_core;
	if (mask != NULL) *mask = t->core_mask;
}

static void set_thread_core_mask(ThreadType *t, int ideal_core, uint64_t mask) {
	t->ideal_core = ideal_core;
	t->core_mask = mask;
}

// --- mutex ---

static void initialize_mutex(MutexType *m, bool recursive, int lock_level) {
	memset(m, 0, sizeof *m);
	m->recursive = recursive;
	m->lock_level = lock_level;
	m->state = 1;
}

static void finalize_mutex(MutexType *m) {
	m->state = 0;
}

void rt_initialize_mutex(void *mutex, bool recursive) {
	initialize_mutex(mutex, recursive, 0);
}

static void lock_mutex(MutexType *m) {
	ThreadType *current = tls.current;
	if (!(m->recursive && m->owner == current)) cs_enter(&m->cs);
	m->nest_count++;
	m->owner = current;
}

static bool try_lock_mutex(MutexType *m) {
	ThreadType *current = tls.current;
	if (!(m->recursive && m->owner == current) && !cs_try_enter(&m->cs)) return false;
	m->nest_count++;
	m->owner = current;
	return true;
}

static void unlock_mutex(MutexType *m) {
	if (--m->nest_count != 0) return;
	m->owner = NULL;
	cs_leave(&m->cs);
}

static bool is_mutex_locked_by_current_thread(const MutexType *m) {
	return m->owner == tls.current;
}

// --- condition variable ---

static void initialize_condition_variable(ConditionVariableType *c) {
	c->cv = 0;
	c->state = 1;
}

static void finalize_condition_variable(ConditionVariableType *c) {
	c->state = 0;
}

static void signal_condition_variable(ConditionVariableType *c) {
	cv_signal(&c->cv);
}

static void broadcast_condition_variable(ConditionVariableType *c) {
	cv_broadcast(&c->cv);
}

// Returns false when the deadline passed (ConditionVariableStatus_Timeout).
static bool wait_on_mutex(ConditionVariableType *c, MutexType *m, const struct timespec *deadline) {
	if (m->owner != tls.current) rt_die("condition variable wait on a mutex the calling thread does not hold");
	if (--m->nest_count == 0) m->owner = NULL;
	bool woken = cv_wait(&c->cv, &m->cs, deadline);
	m->nest_count++;
	m->owner = tls.current;
	return woken;
}

static void wait_condition_variable(ConditionVariableType *c, MutexType *m) {
	wait_on_mutex(c, m, NULL);
}

static int timed_wait_condition_variable(ConditionVariableType *c, MutexType *m, int64_t timeout_ns) {
	struct timespec deadline = deadline_after(timeout_ns);
	return wait_on_mutex(c, m, &deadline);
}

// --- event ---

static void set_signaled(EventType *e, uint8_t value) {
	__atomic_store_n(&e->signaled, value, __ATOMIC_SEQ_CST);
}

static void initialize_event(EventType *e, bool signaled, int clear_mode) {
	memset(e, 0, sizeof *e);
	e->sdk_waiters[0] = e->sdk_waiters[1] = e;
	e->signaled = e->initially_signaled = signaled;
	e->auto_clear = clear_mode != 0;
	e->state = 1;
}

static void finalize_event(EventType *e) {
	e->state = 0;
}

static void signal_event(EventType *e) {
	cs_enter(&e->cs);
	if (!e->signaled) {
		set_signaled(e, 1);
		if (e->auto_clear) {
			cv_signal(&e->cv);
		} else {
			e->broadcasts++;
			cv_broadcast(&e->cv);
		}
		multiwait_notify();
	}
	cs_leave(&e->cs);
}

void rt_signal_event(void *event) {
	signal_event(event);
}

static void clear_event(EventType *e) {
	cs_enter(&e->cs);
	set_signaled(e, 0);
	cs_leave(&e->cs);
}

// Waits until the event is signaled or the deadline passes (NULL: no deadline; `poll`: do not block at all).
static bool wait_event_until(EventType *e, const struct timespec *deadline, bool poll) {
	cs_enter(&e->cs);
	uint32_t broadcasts = e->broadcasts;
	bool expired = poll;
	while (!e->signaled && e->broadcasts == broadcasts && !expired) expired = !cv_wait(&e->cv, &e->cs, deadline);
	bool signaled = e->signaled || e->broadcasts != broadcasts;
	if (signaled && e->auto_clear) set_signaled(e, 0);
	cs_leave(&e->cs);
	return signaled;
}

static void wait_event(EventType *e) {
	wait_event_until(e, NULL, false);
}

static bool try_wait_event(EventType *e) {
	return wait_event_until(e, NULL, true);
}

static bool timed_wait_event(EventType *e, int64_t timeout_ns) {
	struct timespec deadline = deadline_after(timeout_ns);
	return wait_event_until(e, &deadline, timeout_ns <= 0);
}

// --- system event ---
// A system event is either a plain event or a kernel inter-process event. Every producer of system events is
// part of this runtime and creates the plain kind.

static EventType *system_event(SystemEventType *s) {
	if (s->kind != SYSTEM_EVENT_IS_EVENT) rt_die("system event of unsupported kind %u", s->kind);
	return &s->event;
}

void rt_initialize_system_event(void *system_event, bool auto_clear) {
	SystemEventType *s = system_event;
	initialize_event(&s->event, false, auto_clear);
	s->kind = SYSTEM_EVENT_IS_EVENT;
}

void rt_signal_system_event(void *s) {
	signal_event(system_event(s));
}

static void wait_system_event(SystemEventType *s) {
	wait_event(system_event(s));
}

static bool try_wait_system_event(SystemEventType *s) {
	return try_wait_event(system_event(s));
}

static bool timed_wait_system_event(SystemEventType *s, int64_t timeout_ns) {
	return timed_wait_event(system_event(s), timeout_ns);
}

static void clear_system_event(SystemEventType *s) {
	clear_event(system_event(s));
}

static void destroy_system_event(SystemEventType *s) {
	finalize_event(system_event(s));
	s->kind = 0;
}

// --- semaphore ---

static void initialize_semaphore(SemaphoreType *s, int count, int max_count) {
	memset(s, 0, sizeof *s);
	s->sdk_waiters[0] = s->sdk_waiters[1] = s;
	s->count = count;
	s->max_count = max_count;
	s->state = 1;
}

static void finalize_semaphore(SemaphoreType *s) {
	s->state = 0;
}

static bool acquire_semaphore_until(SemaphoreType *s, const struct timespec *deadline, bool poll) {
	cs_enter(&s->cs);
	bool expired = poll;
	while (s->count == 0 && !expired) expired = !cv_wait(&s->cv, &s->cs, deadline);
	bool acquired = s->count > 0;
	if (acquired) s->count--;
	cs_leave(&s->cs);
	return acquired;
}

static void acquire_semaphore(SemaphoreType *s) {
	acquire_semaphore_until(s, NULL, false);
}

static bool try_acquire_semaphore(SemaphoreType *s) {
	return acquire_semaphore_until(s, NULL, true);
}

static bool timed_acquire_semaphore(SemaphoreType *s, int64_t timeout_ns) {
	struct timespec deadline = deadline_after(timeout_ns);
	return acquire_semaphore_until(s, &deadline, timeout_ns <= 0);
}

static void release_semaphore(SemaphoreType *s) {
	cs_enter(&s->cs);
	s->count++;
	cv_signal(&s->cv);
	cs_leave(&s->cs);
}

static void release_semaphore_count(SemaphoreType *s, int count) {
	cs_enter(&s->cs);
	s->count += count;
	cv_broadcast(&s->cv);
	cs_leave(&s->cs);
}

// --- reader-writer lock ---
// Writers are preferred: new readers wait while a writer is waiting. The write lock is recursive, and its
// holder may also take read locks; the lock is released once both of its counts are back to zero.

static void initialize_reader_writer_lock(ReaderWriterLockType *l) {
	memset(l, 0, sizeof *l);
	l->state = 1;
}

static void finalize_reader_writer_lock(ReaderWriterLockType *l) {
	l->state = 0;
}

static void acquire_read_lock(ReaderWriterLockType *l) {
	cs_enter(&l->cs);
	if (l->owner == tls.current) {
		l->owner_reads++;
	} else {
		while (l->owner != NULL || l->waiting_writers != 0) cv_wait(&l->cv_readers, &l->cs, NULL);
		l->readers++;
	}
	cs_leave(&l->cs);
}

static void acquire_write_lock(ReaderWriterLockType *l) {
	cs_enter(&l->cs);
	if (l->owner != tls.current) {
		l->waiting_writers++;
		while (l->owner != NULL || l->readers != 0) cv_wait(&l->cv_writers, &l->cs, NULL);
		l->waiting_writers--;
		l->owner = tls.current;
	}
	l->write_count++;
	cs_leave(&l->cs);
}

// With the lock's critical section held: hands the lock on if the write owner no longer holds anything.
static void release_owner_if_done(ReaderWriterLockType *l) {
	if (l->write_count != 0 || l->owner_reads != 0) return;
	l->owner = NULL;
	if (l->waiting_writers != 0) cv_signal(&l->cv_writers);
	else cv_broadcast(&l->cv_readers);
}

static void release_read_lock(ReaderWriterLockType *l) {
	cs_enter(&l->cs);
	if (l->owner == tls.current) {
		l->owner_reads--;
		release_owner_if_done(l);
	} else if (--l->readers == 0 && l->waiting_writers != 0) {
		cv_signal(&l->cv_writers);
	}
	cs_leave(&l->cs);
}

static void release_write_lock(ReaderWriterLockType *l) {
	cs_enter(&l->cs);
	if (l->owner != tls.current) rt_die("write lock released by a thread that does not hold it");
	l->write_count--;
	release_owner_if_done(l);
	cs_leave(&l->cs);
}

// --- multi-wait ---

static void initialize_multi_wait(MultiWaitType *w) {
	memset(w, 0, sizeof *w);
	w->holders.next = w->holders.prev = &w->holders;
	w->state = 1;
}

static void finalize_multi_wait(MultiWaitType *w) {
	w->state = 0;
}

static void initialize_holder(MultiWaitHolderType *h, uintptr_t kind, void *object) {
	memset(h, 0, sizeof *h);
	h->kind = kind;
	h->object = object;
}

static void initialize_multi_wait_holder_event(MultiWaitHolderType *h, EventType *e) {
	initialize_holder(h, HOLDER_EVENT, e);
}

static void initialize_multi_wait_holder_thread(MultiWaitHolderType *h, ThreadType *t) {
	initialize_holder(h, HOLDER_THREAD, t);
}

static void finalize_multi_wait_holder(MultiWaitHolderType *h) {
	(void)h;
}

static void link_multi_wait_holder(MultiWaitType *w, MultiWaitHolderType *h) {
	h->node.next = &w->holders;
	h->node.prev = w->holders.prev;
	w->holders.prev->next = &h->node;
	w->holders.prev = &h->node;
	h->multi_wait = w;
}

static void unlink_multi_wait_holder(MultiWaitHolderType *h) {
	if (h->multi_wait == NULL) return;
	h->node.prev->next = h->node.next;
	h->node.next->prev = h->node.prev;
	h->multi_wait = NULL;
}

static uintptr_t get_multi_wait_holder_user_data(const MultiWaitHolderType *h) {
	return h->user_data;
}

static void set_multi_wait_holder_user_data(MultiWaitHolderType *h, uintptr_t value) {
	h->user_data = value;
}

static bool holder_signaled(const MultiWaitHolderType *h) {
	switch (h->kind) {
	case HOLDER_EVENT: return __atomic_load_n(&((EventType *)h->object)->signaled, __ATOMIC_SEQ_CST) != 0;
	case HOLDER_THREAD: return __atomic_load_n(&((ThreadType *)h->object)->state, __ATOMIC_SEQ_CST) == THREAD_EXITED;
	default: rt_die("multi-wait holder of unknown kind %lu", (unsigned long)h->kind);
	}
}

// Returns the first linked holder whose object is signaled. The object's state is left as it is: an
// auto-clear event stays signaled until the caller waits on it.
static MultiWaitHolderType *wait_any_until(MultiWaitType *w, const struct timespec *deadline, bool poll) {
	MultiWaitHolderType *found = NULL;
	bool expired = poll;
	atomic_fetch_add(&multiwait_waiters, 1);
	for (;;) {
		uint32_t seq = atomic_load(&multiwait_seq);
		for (ListNode *n = w->holders.next; n != &w->holders && found == NULL; n = n->next) {
			MultiWaitHolderType *h = (MultiWaitHolderType *)((char *)n - offsetof(MultiWaitHolderType, node));
			if (holder_signaled(h)) found = h;
		}
		if (found != NULL || expired) break;
		expired = !futex_wait(&multiwait_seq, seq, deadline);
	}
	atomic_fetch_sub(&multiwait_waiters, 1);
	return found;
}

static MultiWaitHolderType *wait_any(MultiWaitType *w) {
	return wait_any_until(w, NULL, false);
}

static MultiWaitHolderType *timed_wait_any(MultiWaitType *w, int64_t timeout_ns) {
	struct timespec deadline = deadline_after(timeout_ns);
	return wait_any_until(w, &deadline, timeout_ns <= 0);
}

// --- process ---

static int get_host_argc(void) {
	return host_argc;
}

static char **get_host_argv(void) {
	return host_argv;
}

static void generate_random_bytes(void *buffer, size_t size) {
	uint8_t *p = buffer;
	while (size != 0) {
		ssize_t n = getrandom(p, size, 0);
		if (n < 0 && errno == EINTR) continue;
		if (n <= 0) rt_die("getrandom failed");
		p += n;
		size -= (size_t)n;
	}
}

// Called from the module's DT_INIT with the bounds of its TLS initialisation image (.tdata) and of its
// zero-initialised TLS (.tbss); the *_align_end arguments lie one alignment past the section starts.
// Returning 2 tells DT_INIT to run the module's static constructors right away.
static int nnmusl_init_dso(void *base, void *x1, const uint8_t *tdata, const uint8_t *tdata_end, uintptr_t x4,
						   const uint8_t *tdata_align_end, const uint8_t *tbss, const uint8_t *tbss_end,
						   uintptr_t stack0, const uint8_t *tbss_align_end) {
	(void)base, (void)x1, (void)x4, (void)stack0;
	if (tdata == NULL || tdata_end == NULL || tbss == NULL || tbss_end == NULL) return 2;
	size_t file_size = (size_t)(tdata_end - tdata), mem_size = (size_t)(tbss_end - tdata);
	size_t align = (size_t)(tdata_align_end - tdata);
	if ((size_t)(tbss_align_end - tbss) > align) align = (size_t)(tbss_align_end - tbss);
	if (tls_template.registered) rt_die("a second module registered thread-local storage");
	if (file_size > mem_size || mem_size > GAME_TLS_SIZE)
		rt_die("module TLS of 0x%zx bytes (0x%zx initialised) does not fit the 0x%x reserved", mem_size, file_size,
			   GAME_TLS_SIZE);
	// A stricter alignment would move the module's block away from tp + 16.
	if (align > TCB_SIZE) rt_die("module TLS alignment %zu is not supported", align);
	tls_template.image = tdata;
	tls_template.file_size = file_size;
	tls_template.registered = 1;
	if (file_size != 0) memcpy(tls.game, tdata, file_size);
	return 2;
}

void rt_init(size_t module_size, int argc, char **argv) {
	if ((uint8_t *)__builtin_thread_pointer() + TCB_SIZE != tls.game)
		rt_die("the module TLS block is not at the start of the static TLS area");
	program_size = module_size;
	host_argc = argc;
	host_argv = argv;
	create_thread(&main_thread, NULL, NULL, NULL, MAIN_THREAD_STACK_SIZE, MAIN_THREAD_PRIORITY);
	snprintf(main_thread.name, sizeof main_thread.name, "MainThread");
	main_thread.host = pthread_self();
	main_thread.state = THREAD_STARTED;
	tls.current = &main_thread;
	live_thread(&main_thread, true);
}

#define F(name, function) {name, (void *)(uintptr_t)(function)}
static const RtImport os_entries[] = {
	F("_ZN2nn2os16GetCurrentThreadEv", get_current_thread),
	F("_ZN2nn2os12CreateThreadEPNS0_10ThreadTypeEPFvPvES3_S3_mi", create_thread),
	F("_ZN2nn2os12CreateThreadEPNS0_10ThreadTypeEPFvPvES3_S3_mii", create_thread_on_core),
	F("_ZN2nn2os11StartThreadEPNS0_10ThreadTypeE", start_thread),
	F("_ZN2nn2os10WaitThreadEPNS0_10ThreadTypeE", wait_thread),
	F("_ZN2nn2os13DestroyThreadEPNS0_10ThreadTypeE", destroy_thread),
	F("_ZN2nn2os13SetThreadNameEPNS0_10ThreadTypeEPKc", set_thread_name),
	F("_ZN2nn2os20SetThreadNamePointerEPNS0_10ThreadTypeEPKc", set_thread_name_pointer),
	F("_ZN2nn2os20ChangeThreadPriorityEPNS0_10ThreadTypeEi", change_thread_priority),
	F("_ZN2nn2os17GetThreadPriorityEPKNS0_10ThreadTypeE", get_thread_priority),
	F("_ZN2nn2os24GetThreadCurrentPriorityEPKNS0_10ThreadTypeE", get_thread_priority),
	F("_ZN2nn2os11GetThreadIdEPKNS0_10ThreadTypeE", get_thread_id),
	F("_ZN2nn2os26GetThreadAvailableCoreMaskEv", get_thread_available_core_mask),
	F("_ZN2nn2os17GetThreadCoreMaskEPiPmPKNS0_10ThreadTypeE", get_thread_core_mask),
	F("_ZN2nn2os17SetThreadCoreMaskEPNS0_10ThreadTypeEim", set_thread_core_mask),
	F("_ZN2nn2os11SleepThreadENS_8TimeSpanE", sleep_thread),
	F("_ZN2nn2os11YieldThreadEv", yield_thread),
	F("_ZN2nn2os13GetSystemTickEv", get_system_tick),
	F("_ZN2nn2os22GetSystemTickFrequencyEv", get_system_tick_frequency),
	F("_ZN2nn2os17ConvertToTimeSpanENS0_4TickE", convert_to_time_span),
	F("_ZN2nn2os15InitializeMutexEPNS0_9MutexTypeEbi", initialize_mutex),
	F("_ZN2nn2os13FinalizeMutexEPNS0_9MutexTypeE", finalize_mutex),
	F("_ZN2nn2os9LockMutexEPNS0_9MutexTypeE", lock_mutex),
	F("_ZN2nn2os12TryLockMutexEPNS0_9MutexTypeE", try_lock_mutex),
	F("_ZN2nn2os11UnlockMutexEPNS0_9MutexTypeE", unlock_mutex),
	F("_ZN2nn2os28IsMutexLockedByCurrentThreadEPKNS0_9MutexTypeE", is_mutex_locked_by_current_thread),
	F("_ZN2nn2os27InitializeConditionVariableEPNS0_21ConditionVariableTypeE", initialize_condition_variable),
	F("_ZN2nn2os25FinalizeConditionVariableEPNS0_21ConditionVariableTypeE", finalize_condition_variable),
	F("_ZN2nn2os23SignalConditionVariableEPNS0_21ConditionVariableTypeE", signal_condition_variable),
	F("_ZN2nn2os26BroadcastConditionVariableEPNS0_21ConditionVariableTypeE", broadcast_condition_variable),
	F("_ZN2nn2os21WaitConditionVariableEPNS0_21ConditionVariableTypeEPNS0_9MutexTypeE", wait_condition_variable),
	F("_ZN2nn2os26TimedWaitConditionVariableEPNS0_21ConditionVariableTypeEPNS0_9MutexTypeENS_8TimeSpanE",
	  timed_wait_condition_variable),
	F("_ZN2nn2os15InitializeEventEPNS0_9EventTypeEbNS0_14EventClearModeE", initialize_event),
	F("_ZN2nn2os13FinalizeEventEPNS0_9EventTypeE", finalize_event),
	F("_ZN2nn2os11SignalEventEPNS0_9EventTypeE", signal_event),
	F("_ZN2nn2os10ClearEventEPNS0_9EventTypeE", clear_event),
	F("_ZN2nn2os9WaitEventEPNS0_9EventTypeE", wait_event),
	F("_ZN2nn2os12TryWaitEventEPNS0_9EventTypeE", try_wait_event),
	F("_ZN2nn2os14TimedWaitEventEPNS0_9EventTypeENS_8TimeSpanE", timed_wait_event),
	F("_ZN2nn2os15WaitSystemEventEPNS0_15SystemEventTypeE", wait_system_event),
	F("_ZN2nn2os18TryWaitSystemEventEPNS0_15SystemEventTypeE", try_wait_system_event),
	F("_ZN2nn2os20TimedWaitSystemEventEPNS0_15SystemEventTypeENS_8TimeSpanE", timed_wait_system_event),
	F("_ZN2nn2os16ClearSystemEventEPNS0_15SystemEventTypeE", clear_system_event),
	F("_ZN2nn2os18DestroySystemEventEPNS0_15SystemEventTypeE", destroy_system_event),
	F("_ZN2nn2os19InitializeSemaphoreEPNS0_13SemaphoreTypeEii", initialize_semaphore),
	F("_ZN2nn2os17FinalizeSemaphoreEPNS0_13SemaphoreTypeE", finalize_semaphore),
	F("_ZN2nn2os16AcquireSemaphoreEPNS0_13SemaphoreTypeE", acquire_semaphore),
	F("_ZN2nn2os19TryAcquireSemaphoreEPNS0_13SemaphoreTypeE", try_acquire_semaphore),
	F("_ZN2nn2os21TimedAcquireSemaphoreEPNS0_13SemaphoreTypeENS_8TimeSpanE", timed_acquire_semaphore),
	F("_ZN2nn2os16ReleaseSemaphoreEPNS0_13SemaphoreTypeE", release_semaphore),
	F("_ZN2nn2os16ReleaseSemaphoreEPNS0_13SemaphoreTypeEi", release_semaphore_count),
	F("_ZN2nn2os26InitializeReaderWriterLockEPNS0_20ReaderWriterLockTypeE", initialize_reader_writer_lock),
	F("_ZN2nn2os24FinalizeReaderWriterLockEPNS0_20ReaderWriterLockTypeE", finalize_reader_writer_lock),
	F("_ZN2nn2os15AcquireReadLockEPNS0_20ReaderWriterLockTypeE", acquire_read_lock),
	F("_ZN2nn2os15ReleaseReadLockEPNS0_20ReaderWriterLockTypeE", release_read_lock),
	F("_ZN2nn2os16AcquireWriteLockEPNS0_20ReaderWriterLockTypeE", acquire_write_lock),
	F("_ZN2nn2os16ReleaseWriteLockEPNS0_20ReaderWriterLockTypeE", release_write_lock),
	F("_ZN2nn2os19InitializeMultiWaitEPNS0_13MultiWaitTypeE", initialize_multi_wait),
	F("_ZN2nn2os17FinalizeMultiWaitEPNS0_13MultiWaitTypeE", finalize_multi_wait),
	F("_ZN2nn2os25InitializeMultiWaitHolderEPNS0_19MultiWaitHolderTypeEPNS0_9EventTypeE",
	  initialize_multi_wait_holder_event),
	F("_ZN2nn2os25InitializeMultiWaitHolderEPNS0_19MultiWaitHolderTypeEPNS0_10ThreadTypeE",
	  initialize_multi_wait_holder_thread),
	F("_ZN2nn2os23FinalizeMultiWaitHolderEPNS0_19MultiWaitHolderTypeE", finalize_multi_wait_holder),
	F("_ZN2nn2os19LinkMultiWaitHolderEPNS0_13MultiWaitTypeEPNS0_19MultiWaitHolderTypeE", link_multi_wait_holder),
	F("_ZN2nn2os21UnlinkMultiWaitHolderEPNS0_19MultiWaitHolderTypeE", unlink_multi_wait_holder),
	F("_ZN2nn2os26GetMultiWaitHolderUserDataEPKNS0_19MultiWaitHolderTypeE", get_multi_wait_holder_user_data),
	F("_ZN2nn2os26SetMultiWaitHolderUserDataEPNS0_19MultiWaitHolderTypeEm", set_multi_wait_holder_user_data),
	F("_ZN2nn2os7WaitAnyEPNS0_13MultiWaitTypeE", wait_any),
	F("_ZN2nn2os12TimedWaitAnyEPNS0_13MultiWaitTypeENS_8TimeSpanE", timed_wait_any),
	F("_ZN2nn2os11GetHostArgcEv", get_host_argc),
	F("_ZN2nn2os11GetHostArgvEv", get_host_argv),
	F("_ZN2nn2os19GenerateRandomBytesEPvm", generate_random_bytes),
	F("__nnmusl_init_dso", nnmusl_init_dso),
	// C wrappers: the SDK implements each as a tail call to the function above.
	F("nnosGetCurrentThread", get_current_thread),
	F("nnosCreateThread", nnos_create_thread),
	F("nnosStartThread", start_thread),
	F("nnosWaitThread", wait_thread),
	F("nnosDestroyThread", destroy_thread),
	F("nnosSetThreadNamePointer", set_thread_name_pointer),
	F("nnosGetThreadPriority", get_thread_priority),
	F("nnosGetThreadCoreMask", get_thread_core_mask),
	F("nnosSetThreadCoreMask", set_thread_core_mask),
	F("nnosSleepThread", sleep_thread),
	F("nnosGetSystemTick", get_system_tick),
	F("nnosGetSystemTickFrequency", get_system_tick_frequency),
	F("nnosConvertTickToNanoSeconds", convert_to_time_span),
	F("nnosInitializeMutex", initialize_mutex),
	F("nnosFinalizeMutex", finalize_mutex),
	F("nnosLockMutex", lock_mutex),
	F("nnosUnlockMutex", unlock_mutex),
	F("nnosInitializeEvent", initialize_event),
	F("nnosFinalizeEvent", finalize_event),
	F("nnosSignalEvent", signal_event),
	F("nnosWaitEvent", wait_event),
};
const RtImportTable rt_os_imports = {os_entries, sizeof os_entries / sizeof os_entries[0]};
