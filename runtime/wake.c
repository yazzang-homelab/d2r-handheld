// nn::socket's local wakeup descriptors work even in offline mode. Host and guest descriptor
// numbers are identical. Only eventfd descriptors created here are accepted by these calls.
#define _GNU_SOURCE
#include "rt.h"
#include <errno.h>
#include <stdatomic.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/select.h>
#include <unistd.h>

enum { WAKE_FD_MAX = 1024, NN_SEMAPHORE = 1, NN_NONBLOCK = 4 };
typedef struct { int64_t sec, usec; } NnTimeVal;
_Static_assert(sizeof(fd_set) == WAKE_FD_MAX / 8 && sizeof(unsigned long) == 8, "AArch64 FdSet");
static _Atomic bool owned[WAKE_FD_MAX];

static int fail(int error) {
	*rt_socket_error() = error;
	return -1;
}

static uint32_t last_error(void) {
	return *rt_socket_error();
}

static bool is_owned(int fd) {
	return (unsigned)fd < WAKE_FD_MAX && atomic_load(&owned[fd]);
}

static int create_event(uint64_t initial, uint32_t flags) {
	if ((flags & ~(NN_SEMAPHORE | NN_NONBLOCK)) || initial > UINT32_MAX) return fail(EINVAL);
	int mode = EFD_CLOEXEC;
	if (flags & NN_SEMAPHORE) mode |= EFD_SEMAPHORE;
	if (flags & NN_NONBLOCK) mode |= EFD_NONBLOCK;
	int fd = eventfd((unsigned)initial, mode);
	if (fd < 0) return fail(errno);
	if (fd >= WAKE_FD_MAX) {
		close(fd);
		return fail(EMFILE);
	}
	atomic_store(&owned[fd], true);
	if (rt_config.trace) rt_trace("wake EventFd flags=%u", flags);
	return fd;
}

static int read_event(int fd, uint64_t *value) {
	if (!value) return fail(EINVAL);
	if (!is_owned(fd)) return fail(EBADF);
	return eventfd_read(fd, value) == 0 ? 0 : fail(errno);
}

static int write_event(int fd, uint64_t value) {
	if (!is_owned(fd)) return fail(EBADF);
	return eventfd_write(fd, value) == 0 ? 0 : fail(errno);
}

static int close_event(int fd) {
	if ((unsigned)fd >= WAKE_FD_MAX || !atomic_exchange(&owned[fd], false)) return fail(EBADF);
	return close(fd) == 0 ? 0 : fail(errno);
}

// The module tests bit n%64 of word n/64. Copy only the active words, leaving the original
// sets untouched on failure. Linux updates the timeout but the guest's input is const.
static int select_events(int n, void *readfds, void *writefds, void *exceptfds, const NnTimeVal *timeout) {
	if ((unsigned)n > WAKE_FD_MAX) return fail(EINVAL);
	struct timeval tv;
	if (timeout) {
		if (timeout->sec < 0 || (uint64_t)timeout->usec >= 1000000) return fail(EINVAL);
		tv = (struct timeval){timeout->sec, timeout->usec};
	}
	void *guest[] = {readfds, writefds, exceptfds};
	fd_set sets[3];
	size_t bytes = (size_t)((n + 63) / 64) * 8;
	for (int i = 0; i < 3; i++) {
		FD_ZERO(&sets[i]);
		if (!guest[i]) continue;
		memcpy(&sets[i], guest[i], bytes);
		for (int fd = 0; fd < n; fd++)
			if (FD_ISSET(fd, &sets[i]) && !is_owned(fd)) return fail(EBADF);
	}
	int count = select(n, &sets[0], &sets[1], &sets[2], timeout ? &tv : NULL);
	if (count < 0) return fail(errno);
	for (int i = 0; i < 3; i++) {
		if (!guest[i]) continue;
		if (n % 64) {
			fd_set old;
			memcpy(&old, guest[i], bytes);
			for (int fd = n; fd < (int)bytes * 8; fd++)
				if (FD_ISSET(fd, &old)) FD_SET(fd, &sets[i]);
		}
		memcpy(guest[i], &sets[i], bytes);
	}
	return count;
}

static int translate(int fd) {
	return fd;
}

// Offline mode is enforced at creation as well as by the connection status in services.c.
static int offline_socket(int family, int type, int protocol) {
	if (rt_config.trace) rt_trace("wake offline Socket family=%d type=%d protocol=%d", family, type, protocol);
	return fail(ENETDOWN);
}

// The resolver's C and C++ entry points share the same thread-local error and offline policy.
// ENETDOWN is permanent for this run, not the EAGAIN for which the caller retries in a loop.
static int resolver_get(void *option, int property) {
	(void)property;
	return fail(option ? ENETDOWN : EINVAL);
}

static int resolver_set(const void *option) {
	return fail(option ? ENETDOWN : EINVAL);
}

static void *offline_host(const char *name, const void *options, size_t count) {
	fail(!name || (count && !options) ? EINVAL : ENETDOWN);
	return NULL;
}

#define F(name, function) {name, (void *)(uintptr_t)(function)}
static const RtImport wake_entries[] = {
	F("_ZN2nn6socket7EventFdEmNS0_12EventFdFlagsE", create_event),
	F("_ZN2nn6socket11EventFdReadEiPm", read_event),
	F("_ZN2nn6socket12EventFdWriteEim", write_event),
	F("_ZN2nn6socket6SelectEiPNS0_5FdSetES2_S2_PNS0_7TimeValE", select_events),
	F("_nnmusl_socket_TranslateNnmuslFileDescriptorOrPassThrough", translate),
	F("_ZN2nn6socket12GetLastErrorEv", last_error),
	F("nnsocketGetLastErrno", last_error),
	F("nnsocketResolverGetOption", resolver_get),
	F("nnsocketResolverSetOption", resolver_set),
	F("nnsocketGetHostByNameWithOptions", offline_host),
	F("_ZN2nn6socket17ResolverGetOptionEPNS0_14ResolverOptionENS0_17ResolverOptionKeyE", resolver_get),
	F("_ZN2nn6socket17ResolverSetOptionERKNS0_14ResolverOptionE", resolver_set),
	F("_ZN2nn6socket16GetHostEntByNameEPKcPKNS0_14ResolverOptionEm", offline_host),
	F("_ZN2nn6socket5CloseEi", close_event),
	F("_ZN2nn6socket6SocketENS0_6FamilyENS0_4TypeENS0_8ProtocolE", offline_socket),
};
const RtImportTable rt_wake_imports = {wake_entries, sizeof wake_entries / sizeof wake_entries[0]};
