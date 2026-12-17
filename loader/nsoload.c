// nsoload — maps an unpacked Nintendo Switch module image (tools/nsotool.py unpack) into this process,
// applies its relocations and binds its imports, so the module's AArch64 code runs natively on the Brick.
// Segments are mapped file-backed and private: untouched pages stay evictable, which matters with 1 GB of RAM.
// Imports are bound to the native runtime (runtime/) or, for the C++ standard library, to libc++. Every import
// without a native implementation is bound to its own inaccessible page, so the first call or data access
// through it stops the process with the name of the missing symbol.
#define _GNU_SOURCE
#include "../runtime/gputrace.h"
#include "../runtime/rt.h"
#include "../runtime/pad.h"
#include <dlfcn.h>
#include <errno.h>
#include <stdatomic.h>
#include <elf.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <ucontext.h>
#include <unistd.h>

#define PAGE 4096u
#define PAGE_UP(x) (((size_t)(x) + PAGE - 1) & ~(size_t)(PAGE - 1))
#define EXIT_UNRESOLVED 70

// Must match IMAGE_HEADER in tools/nsotool.py.
typedef struct {
	char magic[8];
	uint32_t text_off, text_size, ro_off, ro_size, data_off, data_size, bss_size, dynsym_count, image_size;
	uint8_t module_id[32];
} ImageHeader;

static const RtImportTable *const import_tables[] = {&rt_libc_imports, &rt_os_imports, &rt_mem_imports,
													 &rt_fs_imports,   &rt_device_imports, &rt_nvn_imports,
													 &rt_service_imports, &rt_wake_imports, &rt_audio_imports,
													 &rt_movie_imports, &rt_opus_imports};

// Symbols the module expects from the C++ standard library, its ABI library and the unwinder.
static const char *const cxx_runtime_prefixes[] = {
	"_ZNSt", "_ZNKSt", "_ZSt", "_ZTISt", "_ZTINSt", "_ZTVSt", "_ZTVNSt", "_ZTVN10__cxxabiv1", "_ZTv0_n24_NSt",
	"__cxa_", "__gxx_personality_", "_Unwind_",
};

enum { SYM_PENDING, SYM_SELF, SYM_HOST, SYM_CXX, SYM_WEAK_NULL, SYM_UNRESOLVED, SYM_STATES };

static struct {
	uint8_t *base;
	size_t span;
	ImageHeader hdr;
	const Elf64_Sym *symtab;
	const char *strtab;
	uint64_t *sym_addr;
	uint8_t *sym_state;
	uint8_t *sym_reported; // --survey: the unresolved call has been reported
	uint8_t *guard;		   // one PROT_NONE page per dynsym entry
	size_t guard_size;
	uint64_t init; // DT_INIT, 0 if the module has none
	int survey;	   // --survey: unresolved calls are reported and return 0 instead of stopping the process
	unsigned counts[SYM_STATES];
	unsigned n_relative, n_symbolic;
} mod;

// Functions the game looks up by name while it runs (the renderer's: see runtime/nvn.c) and the runtime does
// not have. Each gets a guard page as well, so calling one stops the process with its name just like an
// unresolved import does.
enum { LATE_MAX = 1024 };
static struct {
	uint8_t *guard; // LATE_MAX PROT_NONE pages
	char *names[LATE_MAX];
	uint8_t reported[LATE_MAX];
	unsigned count;
	pthread_mutex_t lock;
} late = {.lock = PTHREAD_MUTEX_INITIALIZER};

static void die(const char *fmt, ...) {
	va_list ap;
	va_start(ap, fmt);
	fprintf(stderr, "nsoload: ");
	vfprintf(stderr, fmt, ap);
	fprintf(stderr, "\n");
	va_end(ap);
	exit(2);
}

static int describe(char *out, size_t cap, uintptr_t addr) {
	uintptr_t base = (uintptr_t)mod.base;
	if (addr >= base && addr < base + mod.span) return snprintf(out, cap, "image+0x%lx", (unsigned long)(addr - base));
	return snprintf(out, cap, "0x%lx", (unsigned long)addr);
}

static void *missing_function(const char *name) {
	pthread_mutex_lock(&late.lock);
	unsigned i = 0;
	while (i < late.count && strcmp(late.names[i], name) != 0) i++;
	if (i == late.count) {
		if (i == LATE_MAX) die("more than %d functions looked up by name are missing", LATE_MAX);
		if ((late.names[i] = strdup(name)) == NULL) die("out of memory");
		late.count++;
	}
	pthread_mutex_unlock(&late.lock);
	return late.guard + (size_t)i * PAGE;
}

// Appends the calling chain of a stopped thread to `msg`: pc, lr, then the return addresses of the frame
// records x29 chains. A frame record is read through a pipe, so one that is not readable memory ends the walk
// instead of faulting.
static int stack_pipe[2] = {-1, -1};

static int describe_stack(char *msg, size_t cap, int n, const ucontext_t *uc) {
	static pthread_mutex_t one_at_a_time = PTHREAD_MUTEX_INITIALIZER; // the pipe holds one frame record
	n += describe(msg + n, cap - (size_t)n, (uintptr_t)uc->uc_mcontext.pc);
	msg[n++] = ' ';
	n += describe(msg + n, cap - (size_t)n, (uintptr_t)uc->uc_mcontext.regs[30]);
	uintptr_t fp = (uintptr_t)uc->uc_mcontext.regs[29];
	pthread_mutex_lock(&one_at_a_time);
	for (int depth = 0; depth < 40 && fp != 0 && (fp & 15) == 0 && (size_t)n + 80 < cap; depth++) {
		uintptr_t record[2];
		if (write(stack_pipe[1], (const void *)fp, sizeof record) != (ssize_t)sizeof record) break;
		if (read(stack_pipe[0], record, sizeof record) != (ssize_t)sizeof record) break;
		if (record[1] == 0) break;
		msg[n++] = ' ';
		n += describe(msg + n, cap - (size_t)n, record[1]);
		if (record[0] <= fp) break; // callers are at higher addresses
		fp = record[0];
	}
	pthread_mutex_unlock(&one_at_a_time);
	return n;
}

// --probe <hex>[:<hits>],...: an instruction of the image is replaced by one that is not an instruction. A
// thread that reaches it reports its registers and calling chain as "PROBE ...", the instruction is put back
// and runs. With more than one hit asked for, the instruction after it is replaced meanwhile; reaching that
// one arms the probe again (so the probed instruction must not be a branch).
enum { PROBES_MAX = 64, PROBE_INSN = 0x0000d2b0 }; // udf
static struct {
	uint32_t *at, original, next_original;
	_Atomic int hits_left, stepping;
} probes[PROBES_MAX];
static int probe_count;

static void poke(uint32_t *at, uint32_t insn) {
	*at = insn;
	__builtin___clear_cache((char *)at, (char *)(at + 1));
}

// Reads a word that may not be readable: through a pipe, where the kernel refuses instead of faulting.
static int probe_pipe[2] = {-1, -1};
static bool peek(uintptr_t at, uint64_t *out) {
	if (probe_pipe[0] < 0 && pipe(probe_pipe) != 0) return false;
	if (at < 0x10000 || (at & 7) || write(probe_pipe[1], (const void *)at, 8) != 8) return false;
	return read(probe_pipe[0], out, 8) == 8;
}

static bool probe_hit(const ucontext_t *uc) {
	uint32_t *pc = (uint32_t *)(uintptr_t)uc->uc_mcontext.pc;
	for (int i = 0; i < probe_count; i++) {
		if (probes[i].at + 1 == pc && atomic_exchange(&probes[i].stepping, 0)) {
			poke(pc, probes[i].next_original);
			poke(probes[i].at, PROBE_INSN);
			return true;
		}
		if (probes[i].at != pc) continue;
		if (*pc != PROBE_INSN) return true; // another thread put the instruction back meanwhile
		int left = atomic_fetch_sub(&probes[i].hits_left, 1);
		if (left > 0) {
			char msg[4096];
			int n = snprintf(msg, sizeof msg, "PROBE thread=%s x0=0x%llx x1=0x%llx x2=0x%llx x3=0x%llx x4=0x%llx x8=0x%llx x19=0x%llx x20=0x%llx ",
							 rt_thread_name(), (unsigned long long)uc->uc_mcontext.regs[0], (unsigned long long)uc->uc_mcontext.regs[1],
							 (unsigned long long)uc->uc_mcontext.regs[2], (unsigned long long)uc->uc_mcontext.regs[3],
							 (unsigned long long)uc->uc_mcontext.regs[4], (unsigned long long)uc->uc_mcontext.regs[8],
							 (unsigned long long)uc->uc_mcontext.regs[19], (unsigned long long)uc->uc_mcontext.regs[20]);
			// What the registers that usually hold objects point at: an object's first word is its table of functions.
			static const int looked[] = {0, 1, 8, 19, 20, 21};
			for (unsigned k = 0; k < sizeof looked / sizeof looked[0]; k++) {
				uint64_t word, value = uc->uc_mcontext.regs[looked[k]];
				char text[64];
				describe(text, sizeof text, (uintptr_t)value);
				if (!strncmp(text, "image+", 6)) n += snprintf(msg + n, sizeof msg - (size_t)n, "x%d=%s ", looked[k], text);
				if (!peek((uintptr_t)value, &word)) continue;
				describe(text, sizeof text, (uintptr_t)word);
				if (!strncmp(text, "image+", 6)) n += snprintf(msg + n, sizeof msg - (size_t)n, "[x%d]=%s ", looked[k], text);
			}
			// And the first words of what x0, x1, x19 and x20 point at.
			static const int dumped[] = {0, 1, 19, 20};
			for (unsigned k = 0; k < sizeof dumped / sizeof dumped[0]; k++) {
				uint64_t word, base = uc->uc_mcontext.regs[dumped[k]];
				if (!peek((uintptr_t)base, &word)) continue;
				n += snprintf(msg + n, sizeof msg - (size_t)n, "m%d=", dumped[k]);
				for (int w = 0; w < 10 && peek((uintptr_t)base + 8 * (unsigned)w, &word); w++) n += snprintf(msg + n, sizeof msg - (size_t)n, "%llx,", (unsigned long long)word);
				msg[n++] = ' ';
			}
			n += snprintf(msg + n, sizeof msg - (size_t)n, "w5=0x%x w6=0x%x w9=0x%x w10=0x%x stack ", (unsigned)uc->uc_mcontext.regs[5], (unsigned)uc->uc_mcontext.regs[6],
						  (unsigned)uc->uc_mcontext.regs[9], (unsigned)uc->uc_mcontext.regs[10]);
			n = describe_stack(msg, sizeof msg, n, uc);
			msg[n++] = '\n';
			(void)!write(STDERR_FILENO, msg, (size_t)n);
		}
		poke(pc, probes[i].original);
		if (left > 1) {
			atomic_store(&probes[i].stepping, 1);
			poke(pc + 1, PROBE_INSN);
		}
		return true;
	}
	return false;
}

static void on_fault(int sig, siginfo_t *si, void *context) {
	uintptr_t addr = (uintptr_t)si->si_addr, guard = (uintptr_t)mod.guard, late_guard = (uintptr_t)late.guard;
	ucontext_t *uc = context;
	uintptr_t pc = (uintptr_t)uc->uc_mcontext.pc;
	char where[64], from[64], msg[512];
	const char *name = NULL;
	uint8_t *reported = NULL;
	int n;
	if (sig == SIGILL && probe_hit(uc)) return;
	if (sig == SIGSEGV && rt_cold_fault(addr, 1)) return;
	if (sig == SIGSEGV && addr >= guard && addr < guard + mod.guard_size) {
		uint32_t sym = (uint32_t)((addr - guard) / PAGE);
		name = mod.strtab + mod.symtab[sym].st_name;
		reported = &mod.sym_reported[sym];
	} else if (sig == SIGSEGV && addr >= late_guard && addr < late_guard + (uintptr_t)LATE_MAX * PAGE) {
		// A page is handed out only after its name is stored, so this read does not race with a lookup.
		name = late.names[(addr - late_guard) / PAGE];
		reported = &late.reported[(addr - late_guard) / PAGE];
	}
	if (name == NULL) {
		// Not an unresolved import: say where it happened, then let the faulting instruction re-run and take
		// the default action.
		describe(where, sizeof where, pc);
		describe(from, sizeof from, (uintptr_t)uc->uc_mcontext.regs[30]);
		n = snprintf(msg, sizeof msg, "FAULT signal=%d address=0x%lx pc=%s lr=%s\n", sig, (unsigned long)addr, where,
					 from);
		if (n > 0) (void)!write(STDERR_FILENO, msg, (size_t)n < sizeof msg ? (size_t)n : sizeof msg - 1);
		signal(sig, SIG_DFL);
		return;
	}
	if (pc == addr) {
		describe(where, sizeof where, (uintptr_t)uc->uc_mcontext.regs[30]);
		if (mod.survey) {
			// Report each missing function once, then return 0 to the caller so the run goes on.
			if (!*reported) {
				*reported = 1;
				n = snprintf(msg, sizeof msg, "SURVEY_CALL symbol=%s return_address=%s\n", name, where);
				if (n > 0) (void)!write(STDERR_FILENO, msg, (size_t)n < sizeof msg ? (size_t)n : sizeof msg - 1);
			}
			uc->uc_mcontext.regs[0] = 0;
			uc->uc_mcontext.pc = uc->uc_mcontext.regs[30];
			return;
		}
		n = snprintf(msg, sizeof msg, "UNRESOLVED_CALL symbol=%s return_address=%s\n", name, where);
	} else {
		describe(where, sizeof where, pc);
		n = snprintf(msg, sizeof msg, "UNRESOLVED_DATA symbol=%s pc=%s\n", name, where);
	}
	if (n > 0) (void)!write(STDERR_FILENO, msg, (size_t)n < sizeof msg ? (size_t)n : sizeof msg - 1);
	_exit(EXIT_UNRESOLVED);
}

// SIGUSR1 to the process: every thread, the libraries' own too, reports where it is, as
// "STACK thread=<name> tid=<n> <pc> <lr> <callers>". The threads are the entries of /proc/self/task, read with
// the system call itself: this runs in a signal handler.
static void on_stack_request(int sig) {
	(void)sig;
	int saved = errno;
	int dir = open("/proc/self/task", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	if (dir < 0) rt_signal_threads(SIGUSR2);
	else {
		char entries[4096];
		long got;
		pid_t process = getpid();
		while ((got = syscall(SYS_getdents64, dir, entries, sizeof entries)) > 0)
			for (long at = 0; at < got;) {
				// struct linux_dirent64: d_ino, d_off (8 bytes each), d_reclen (2), d_type (1), d_name
				unsigned short size;
				memcpy(&size, entries + at + 16, sizeof size);
				const char *name = entries + at + 19;
				pid_t tid = 0;
				while (*name >= '0' && *name <= '9') tid = tid * 10 + (*name++ - '0');
				if (tid > 0 && *name == 0) syscall(SYS_tgkill, process, tid, SIGUSR2);
				at += size;
			}
		close(dir);
	}
	errno = saved;
}

static void on_stack_report(int sig, siginfo_t *si, void *context) {
	(void)sig, (void)si;
	int saved = errno;
	char msg[2048];
	int n = snprintf(msg, sizeof msg, "STACK thread=%s tid=%ld ", rt_thread_name(), (long)syscall(SYS_gettid));
	n = describe_stack(msg, sizeof msg, n, context);
	msg[n++] = '\n';
	(void)!write(STDERR_FILENO, msg, (size_t)n);
	errno = saved;
}

// Looks a C++ runtime symbol up in libc++ and the libraries it depends on. The library is loaded on first use,
// so modules without C++ imports do not need it.
static void *cxx_runtime_symbol(const char *name) {
	static void *handle;
	size_t i, n = sizeof cxx_runtime_prefixes / sizeof cxx_runtime_prefixes[0];
	for (i = 0; i < n && strncmp(name, cxx_runtime_prefixes[i], strlen(cxx_runtime_prefixes[i])) != 0; i++) {}
	if (i == n) return NULL;
	if (handle == NULL && (handle = dlopen("libc++.so.1", RTLD_NOW)) == NULL)
		die("cannot load the C++ runtime for %s: %s", name, dlerror());
	return dlsym(handle, name);
}

static uint64_t resolve(uint32_t sym) {
	if (sym >= mod.hdr.dynsym_count) die("relocation references symbol %u of %u", sym, mod.hdr.dynsym_count);
	if (mod.sym_state[sym] != SYM_PENDING) return mod.sym_addr[sym];
	const Elf64_Sym *s = &mod.symtab[sym];
	const char *name = mod.strtab + s->st_name;
	uint64_t addr = 0;
	uint8_t state = SYM_PENDING;
	if (s->st_shndx != SHN_UNDEF) {
		addr = (uint64_t)(uintptr_t)mod.base + s->st_value;
		state = SYM_SELF;
	}
	for (size_t t = 0; state == SYM_PENDING && t < sizeof import_tables / sizeof import_tables[0]; t++)
		for (size_t i = 0; state == SYM_PENDING && i < import_tables[t]->count; i++)
			if (strcmp(name, import_tables[t]->entries[i].name) == 0) {
				addr = (uint64_t)(uintptr_t)import_tables[t]->entries[i].addr;
				state = SYM_HOST;
			}
	if (state == SYM_PENDING) {
		void *cxx = cxx_runtime_symbol(name);
		if (cxx != NULL) {
			addr = (uint64_t)(uintptr_t)cxx;
			state = SYM_CXX;
		}
	}
	if (state == SYM_PENDING) {
		if (ELF64_ST_BIND(s->st_info) == STB_WEAK) {
			state = SYM_WEAK_NULL;
		} else {
			addr = (uint64_t)(uintptr_t)mod.guard + (uint64_t)sym * PAGE;
			state = SYM_UNRESOLVED;
		}
	}
	mod.counts[state]++;
	mod.sym_state[sym] = state;
	mod.sym_addr[sym] = addr;
	return addr;
}

static uint64_t *reloc_target(uint64_t offset) {
	if (offset + 8 > mod.span) die("relocation offset 0x%lx is outside the image", (unsigned long)offset);
	if (offset >= mod.hdr.text_off && offset < (uint64_t)mod.hdr.text_off + mod.hdr.text_size)
		die("relocation offset 0x%lx falls inside the text segment", (unsigned long)offset);
	return (uint64_t *)(mod.base + offset);
}

static void apply_rela(uint64_t table_off, uint64_t size) {
	if (table_off + size > mod.span) die("relocation table is outside the image");
	const Elf64_Rela *r = (const Elf64_Rela *)(mod.base + table_off);
	for (size_t i = 0; i < size / sizeof *r; i++) {
		uint64_t *where = reloc_target(r[i].r_offset);
		switch (ELF64_R_TYPE(r[i].r_info)) {
		case R_AARCH64_RELATIVE:
			*where = (uint64_t)(uintptr_t)mod.base + (uint64_t)r[i].r_addend;
			mod.n_relative++;
			break;
		case R_AARCH64_GLOB_DAT:
		case R_AARCH64_JUMP_SLOT:
		case R_AARCH64_ABS64:
			*where = resolve((uint32_t)ELF64_R_SYM(r[i].r_info)) + (uint64_t)r[i].r_addend;
			mod.n_symbolic++;
			break;
		default:
			die("unsupported relocation type %lu", (unsigned long)ELF64_R_TYPE(r[i].r_info));
		}
	}
}

static void apply_relr(uint64_t table_off, uint64_t size) {
	if (table_off + size > mod.span) die("RELR table is outside the image");
	const uint64_t *entries = (const uint64_t *)(mod.base + table_off);
	uint64_t next = 0;
	for (size_t i = 0; i < size / 8; i++) {
		uint64_t entry = entries[i];
		if ((entry & 1) == 0) {
			*reloc_target(entry) += (uint64_t)(uintptr_t)mod.base;
			mod.n_relative++;
			next = entry + 8;
			continue;
		}
		for (unsigned bit = 0; (entry >>= 1) != 0; bit++)
			if (entry & 1) {
				*reloc_target(next + 8u * bit) += (uint64_t)(uintptr_t)mod.base;
				mod.n_relative++;
			}
		next += 8 * 63;
	}
}

static void map_segment(int fd, uint32_t off, uint32_t size, int prot, const char *what) {
	if (off % PAGE) die("%s segment offset 0x%x is not page aligned", what, off);
	if ((uint64_t)off + size > mod.hdr.image_size) die("%s segment exceeds the image", what);
	if (size == 0) return;
	if (mmap(mod.base + off, PAGE_UP(size), prot, MAP_PRIVATE | MAP_FIXED, fd, (off_t)PAGE + off) == MAP_FAILED)
		die("mmap %s segment failed", what);
}

static void *map_anon(size_t size, int prot) {
	void *p = mmap(NULL, size, prot, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
	if (p == MAP_FAILED) die("anonymous mmap of %zu bytes failed", size);
	return p;
}

static void load(const char *path) {
	int fd = open(path, O_RDONLY);
	if (fd < 0) die("cannot open %s", path);
	struct stat st;
	ImageHeader *h = &mod.hdr;
	if (fstat(fd, &st) != 0 || pread(fd, h, sizeof *h, 0) != (ssize_t)sizeof *h || memcmp(h->magic, "BRKIMG01", 8))
		die("%s is not an unpacked module image", path);
	if (h->image_size % PAGE || (uint64_t)st.st_size != (uint64_t)PAGE + h->image_size)
		die("%s: file size does not match the image header", path);
	if (h->text_size < 8) die("%s: text segment is too small to hold the module prologue", path);

	size_t data_end = PAGE_UP((size_t)h->data_off + h->data_size);
	mod.span = PAGE_UP((size_t)h->data_off + h->data_size + h->bss_size);
	mod.base = map_anon(mod.span, PROT_NONE);
	map_segment(fd, h->text_off, h->text_size, PROT_READ | PROT_EXEC, "text");
	map_segment(fd, h->ro_off, h->ro_size, PROT_READ | PROT_WRITE, "rodata");
	map_segment(fd, h->data_off, h->data_size, PROT_READ | PROT_WRITE, "data");
	close(fd);
	if (mod.span > data_end && mprotect(mod.base + data_end, mod.span - data_end, PROT_READ | PROT_WRITE) != 0)
		die("mprotect bss failed");

	uint32_t mod0;
	memcpy(&mod0, mod.base + 4, sizeof mod0);
	if ((uint64_t)mod0 + 8 > h->image_size || memcmp(mod.base + mod0, "MOD0", 4)) die("MOD0 header not found");
	int32_t dyn_rel;
	memcpy(&dyn_rel, mod.base + mod0 + 4, sizeof dyn_rel);
	uint64_t dyn_off = (uint64_t)((int64_t)mod0 + dyn_rel);

	uint64_t rela = 0, rela_size = 0, jmprel = 0, jmprel_size = 0, relr = 0, relr_size = 0, symtab = 0, strtab = 0;
	for (;; dyn_off += sizeof(Elf64_Dyn)) {
		if (dyn_off + sizeof(Elf64_Dyn) > mod.span) die("dynamic section runs past the image");
		const Elf64_Dyn *d = (const Elf64_Dyn *)(mod.base + dyn_off);
		if (d->d_tag == DT_NULL) break;
		switch (d->d_tag) {
		case DT_SYMTAB: symtab = d->d_un.d_ptr; break;
		case DT_STRTAB: strtab = d->d_un.d_ptr; break;
		case DT_RELA: rela = d->d_un.d_ptr; break;
		case DT_RELASZ: rela_size = d->d_un.d_val; break;
		case DT_JMPREL: jmprel = d->d_un.d_ptr; break;
		case DT_PLTRELSZ: jmprel_size = d->d_un.d_val; break;
		case DT_RELR: relr = d->d_un.d_ptr; break;
		case DT_RELRSZ: relr_size = d->d_un.d_val; break;
		case DT_INIT: mod.init = d->d_un.d_ptr; break;
		}
	}
	if (symtab + (uint64_t)h->dynsym_count * sizeof(Elf64_Sym) > mod.span || strtab >= mod.span)
		die("dynamic symbol table is outside the image");
	mod.symtab = (const Elf64_Sym *)(mod.base + symtab);
	mod.strtab = (const char *)(mod.base + strtab);
	size_t n_sym = h->dynsym_count ? h->dynsym_count : 1;
	mod.sym_addr = calloc(n_sym, sizeof *mod.sym_addr);
	mod.sym_state = calloc(n_sym, 1);
	mod.sym_reported = calloc(n_sym, 1);
	if (!mod.sym_addr || !mod.sym_state || !mod.sym_reported) die("out of memory");
	mod.guard_size = n_sym * PAGE;
	mod.guard = map_anon(mod.guard_size, PROT_NONE);
	late.guard = map_anon((size_t)LATE_MAX * PAGE, PROT_NONE);
	rt_config.missing_function = missing_function;

	apply_relr(relr, relr_size);
	apply_rela(rela, rela_size);
	apply_rela(jmprel, jmprel_size);

	if (h->ro_size && mprotect(mod.base + h->ro_off, PAGE_UP(h->ro_size), PROT_READ) != 0) die("mprotect rodata failed");

	struct sigaction sa = {.sa_sigaction = on_fault, .sa_flags = SA_SIGINFO};
	sigemptyset(&sa.sa_mask);
	if (sigaction(SIGSEGV, &sa, NULL) != 0 || sigaction(SIGBUS, &sa, NULL) != 0 || sigaction(SIGILL, &sa, NULL) != 0)
		die("sigaction failed");
	struct sigaction request = {.sa_handler = on_stack_request, .sa_flags = SA_RESTART};
	struct sigaction report = {.sa_sigaction = on_stack_report, .sa_flags = SA_SIGINFO | SA_RESTART};
	sigemptyset(&request.sa_mask);
	sigemptyset(&report.sa_mask);
	if (pipe2(stack_pipe, O_CLOEXEC) != 0 || sigaction(SIGUSR1, &request, NULL) != 0 || sigaction(SIGUSR2, &report, NULL) != 0)
		die("cannot set up the stack report");
}

static void *find_export(const char *name) {
	for (uint32_t i = 0; i < mod.hdr.dynsym_count; i++)
		if (mod.symtab[i].st_shndx != SHN_UNDEF && strcmp(mod.strtab + mod.symtab[i].st_name, name) == 0)
			return mod.base + mod.symtab[i].st_value;
	return NULL;
}

static void stage(const char *name) {
	printf("STAGE %s\n", name);
	fflush(stdout);
}

// Process start-up in the order the SDK performs it: the game's own heap set-up, then the module initialiser
// (which runs the static constructors), then the game's entry point.
static void run(void) {
	void (*startup)(void) = (void (*)(void))(uintptr_t)find_export("nninitStartup");
	void (*game_main)(void) = (void (*)(void))(uintptr_t)find_export("nnMain");
	if (startup == NULL || game_main == NULL) die("the module does not export nninitStartup and nnMain");
	stage("nninitStartup");
	startup();
	if (mod.init != 0) {
		stage("init");
		((void (*)(void))(uintptr_t)(mod.base + mod.init))();
	}
	stage("nnMain");
	game_main();
	stage("exit");
}

static void patch_text_u32(uint32_t at, uint32_t value, const char *what) {
	uint32_t *insn = (uint32_t *)(mod.base + at);
	uintptr_t page = (uintptr_t)insn & ~(uintptr_t)(PAGE - 1);
	if (mprotect((void *)page, PAGE, PROT_READ | PROT_WRITE | PROT_EXEC) != 0)
		die("%s: cannot write the text segment", what);
	poke(insn, value);
}

// Native resolution patcher for build 95035 (--res <W>x<H>, e.g. 1024x768 for Trimui Brick 4:3).
// Rewrites swapchain max (1600x900), handheld active window (1280x720), fallback defaults (1280x720),
// 13 viewport/render-target floor clamps reading [0x2124af8], and the initial .data table at 0x2124af0.
// Every site is guarded with its expected instruction word before any write occurs.
static void patch_resolution(int w, int h) {
	static const struct { uint32_t w_at, w_exp, h_at, h_exp; } pair_sites[] = {
		{0xe194fc, 0xd280c813, 0xe19500, 0xf2c07093}, /* swapchain max 1 (x19: 1600x900) */
		{0xe174d0, 0xd280c818, 0xe174f0, 0xf2c07098}, /* swapchain max 2 (x24: 1600x900) */
		{0xe1958c, 0xd280a008, 0xe19590, 0xf2c05a08}, /* handheld window 1 (x8: 1280x720) */
		{0xe174cc, 0xd280a016, 0xe174e4, 0xf2c05a16}, /* handheld window 2 (x22: 1280x720) */
		{0x1747c80, 0xd280a008, 0x1747c84, 0xf2c05a08}, /* fallback 1 (x8: 1280x720) */
		{0x1b6c1b8, 0xd280a008, 0x1b6c1bc, 0xf2c05a08}, /* fallback 2 (x8: 1280x720) */
		{0x1b6c798, 0xd280a009, 0x1b6c79c, 0xf2c05a09}, /* fallback 3 (x9: 1280x720) */
	};
	static const struct {
		uint32_t mov_w_at, mov_w_exp, cmp_w_at, cmp_w_exp, cmp_h_at, cmp_h_exp, mov_h_at, mov_h_exp;
	} clamp_sites[] = {
		{0x89b218, 0x5280a010, 0x89b230, 0x711401ff, 0x89b238, 0x710b423f, 0x89b23c, 0x52805a10},
		{0x89b2b4, 0x5280a00f, 0x89b2cc, 0x711401df, 0x89b2d4, 0x710b421f, 0x89b2d8, 0x52805a0f},
		{0x89b380, 0x5280a00f, 0x89b398, 0x711401df, 0x89b3a0, 0x710b421f, 0x89b3a4, 0x52805a0f},
		{0x89b598, 0x5280a00f, 0x89b5b0, 0x711401df, 0x89b5b8, 0x710b421f, 0x89b5bc, 0x52805a0f},
		{0x89bd24, 0x5280a00b, 0x89bd3c, 0x7114015f, 0x89bd44, 0x710b419f, 0x89bd48, 0x52805a0b},
		{0x89bd98, 0x5280a00b, 0x89bdb0, 0x7114015f, 0x89bdb8, 0x710b419f, 0x89bdbc, 0x52805a0b},
		{0xb12308, 0x5280a00a, 0xb12320, 0x7114011f, 0xb12328, 0x710b413f, 0xb1232c, 0x52805a08},
		{0xb1b8f8, 0x5280a00a, 0xb1b910, 0x7114011f, 0xb1b918, 0x710b413f, 0xb1b91c, 0x52805a0a},
		{0xb1f980, 0x5280a009, 0xb1f998, 0x7114011f, 0xb1f9a0, 0x710b415f, 0xb1f9a4, 0x52805a08},
		{0xb1fd94, 0x5280a009, 0xb1fdac, 0x7114011f, 0xb1fdb4, 0x710b415f, 0xb1fdb8, 0x52805a08},
		{0xb21a48, 0x5280a00a, 0xb21a60, 0x7114011f, 0xb21a68, 0x710b413f, 0xb21a6c, 0x52805a0a},
		{0xbc6380, 0x5280a00a, 0xbc639c, 0x7114011f, 0xbc63a4, 0x710b413f, 0xbc63a8, 0x52805a08},
		{0xc20798, 0x5280a00a, 0xc207b8, 0x7114011f, 0xc207c0, 0x710b413f, 0xc207c4, 0x52805a0a},
	};
	enum { DATA_RES_TABLE = 0x2124af0 };
	static const uint32_t expected_data[4] = {1920, 1080, 1280, 720};

	for (size_t i = 0; i < sizeof pair_sites / sizeof pair_sites[0]; i++) {
		if (pair_sites[i].w_at + 4 > mod.hdr.text_size || pair_sites[i].h_at + 4 > mod.hdr.text_size ||
			*(uint32_t *)(mod.base + pair_sites[i].w_at) != pair_sites[i].w_exp ||
			*(uint32_t *)(mod.base + pair_sites[i].h_at) != pair_sites[i].h_exp) {
			fprintf(stderr, "runtime: resolution pair site %zu not matched; leaving resolution at stock\n", i);
			return;
		}
	}
	for (size_t i = 0; i < sizeof clamp_sites / sizeof clamp_sites[0]; i++) {
		if (clamp_sites[i].mov_w_at + 4 > mod.hdr.text_size || clamp_sites[i].cmp_w_at + 4 > mod.hdr.text_size ||
			clamp_sites[i].cmp_h_at + 4 > mod.hdr.text_size || clamp_sites[i].mov_h_at + 4 > mod.hdr.text_size ||
			*(uint32_t *)(mod.base + clamp_sites[i].mov_w_at) != clamp_sites[i].mov_w_exp ||
			*(uint32_t *)(mod.base + clamp_sites[i].cmp_w_at) != clamp_sites[i].cmp_w_exp ||
			*(uint32_t *)(mod.base + clamp_sites[i].cmp_h_at) != clamp_sites[i].cmp_h_exp ||
			*(uint32_t *)(mod.base + clamp_sites[i].mov_h_at) != clamp_sites[i].mov_h_exp) {
			fprintf(stderr, "runtime: resolution clamp site %zu not matched; leaving resolution at stock\n", i);
			return;
		}
	}
	if (DATA_RES_TABLE < mod.hdr.data_off || DATA_RES_TABLE + sizeof expected_data > mod.hdr.data_off + mod.hdr.data_size ||
		memcmp(mod.base + DATA_RES_TABLE, expected_data, sizeof expected_data) != 0) {
		fprintf(stderr, "runtime: resolution .data table at image+0x%x not matched; leaving resolution at stock\n", DATA_RES_TABLE);
		return;
	}

	uint32_t uw = (uint32_t)w, uh = (uint32_t)h;
	uint32_t floor_w = uw < 640u ? uw : 640u;
	uint32_t floor_h = uh < 480u ? uh : 480u;
	for (size_t i = 0; i < sizeof pair_sites / sizeof pair_sites[0]; i++) {
		patch_text_u32(pair_sites[i].w_at, (pair_sites[i].w_exp & ~0x1fffe0u) | ((uw & 0xffffu) << 5), "--res");
		patch_text_u32(pair_sites[i].h_at, (pair_sites[i].h_exp & ~0x1fffe0u) | ((uh & 0xffffu) << 5), "--res");
	}
	for (size_t i = 0; i < sizeof clamp_sites / sizeof clamp_sites[0]; i++) {
		patch_text_u32(clamp_sites[i].mov_w_at, (clamp_sites[i].mov_w_exp & ~0x1fffe0u) | ((floor_w & 0xffffu) << 5), "--res");
		patch_text_u32(clamp_sites[i].cmp_w_at, (clamp_sites[i].cmp_w_exp & ~(0xfffu << 10)) | ((floor_w & 0xfffu) << 10), "--res");
		patch_text_u32(clamp_sites[i].cmp_h_at, (clamp_sites[i].cmp_h_exp & ~(0xfffu << 10)) | ((floor_h & 0xfffu) << 10), "--res");
		patch_text_u32(clamp_sites[i].mov_h_at, (clamp_sites[i].mov_h_exp & ~0x1fffe0u) | ((floor_h & 0xffffu) << 5), "--res");
	}
	uint32_t res_table[4] = {uw, uh, uw, uh};
	memcpy(mod.base + DATA_RES_TABLE, res_table, sizeof res_table);
	if (rt_config.trace) rt_trace("patch resolution %dx%d (floor %ux%u)", w, h, floor_w, floor_h);
}

// Pure offline telemetry amputation for build 95035 (--offline-only / --brick).
// At image+0x188e0c8, the game registers bool config "Telemetry.Enabled" (0x1d41a0b) with default=true
// via `mov w2, #1` at image+0x188e128 before calling 0x1811968. Patching that immediate to `mov w2, #0`
// disables telemetry cleanly from process start-up.
// (Note: image+0x172270 is GetConfigString("cl_button"), not Telemetry.Enabled; image+0x8124b0 already
// selects OfflineMode and disables OnlineMode when the network/account service is offline.)
static void disable_telemetry(void) {
	static const struct { uint32_t at, expected; } guards[] = {
		{0x188e0c8, 0xf0002588}, /* adrp x8, 0x1d41000 */
		{0x188e0cc, 0x91282d08}, /* add  x8, x8, #0xa0b ("Telemetry.Enabled") */
		{0x188e128, 0x52800022}, /* mov  w2, #1 */
		{0x188e130, 0x97fe0e0e}, /* bl   0x1811968 */
	};
	for (size_t i = 0; i < sizeof guards / sizeof guards[0]; i++) {
		if (guards[i].at + 4 > mod.hdr.text_size || *(uint32_t *)(mod.base + guards[i].at) != guards[i].expected) {
			fprintf(stderr, "runtime: Telemetry.Enabled registration not found at image+0x%x; leaving it as is\n", guards[i].at);
			return;
		}
	}
	patch_text_u32(0x188e128, 0x52800002, "--offline-only"); // mov w2, #0
	if (rt_config.trace) rt_trace("patch Telemetry.Enabled default=0");
}

// Auto-seeds <save_dir>/Settings/Settings.json on first run under --brick or --offline-only using
// the exact setting keys verified in build 95035 rodata (0x31bd78..0x320698). Never overwrites an
// existing Settings.json.
static void seed_brick_settings(void) {
	if (!rt_config.save_dir) return;
	if (mkdir(rt_config.save_dir, 0755) != 0 && errno != EEXIST) return;
	char dir[4096], path[4096];
	int n = snprintf(dir, sizeof dir, "%s/Settings", rt_config.save_dir);
	if (n < 0 || (size_t)n >= sizeof dir) return;
	if (mkdir(dir, 0755) != 0 && errno != EEXIST) return;
	n = snprintf(path, sizeof path, "%s/Settings.json", dir);
	if (n < 0 || (size_t)n >= sizeof path) return;
	int fd = open(path, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0644);
	if (fd < 0) return; // already exists (EEXIST) or unwritable
	int scale = rt_config.world_scale > 0 ? rt_config.world_scale : 60;
	int fps_cap = rt_config.legacy_start ? 60 : 30;
	char json[1024];
	int len = snprintf(json, sizeof json,
					   "{\n"
					   "  \"Resolution Scale\": %d,\n"
					   "  \"Dynamic Resolution Scaling\": 0,\n"
					   "  \"Anti Aliasing\": 0,\n"
					   "  \"Ambient Occlusion Quality\": 0,\n"
					   "  \"Shadow Quality\": 0,\n"
					   "  \"Vfx Quality\": 0,\n"
					   "  \"Vfx Lighting Quality\": 0,\n"
					   "  \"Character Detail\": 0,\n"
					   "  \"Environment Detail\": 0,\n"
					   "  \"Transparency Quality\": 0,\n"
					   "  \"Texture Quality\": 0,\n"
					   "  \"Texture Anisotropy\": 0,\n"
					   "  \"Atmospherics Quality\": 0,\n"
					   "  \"Safe Screen Percent\": 100,\n"
					   "  \"First Time\": 1,\n"
					   "  \"Framerate Cap\": %d\n"
					   "}\n",
					   scale, fps_cap);
	if (len > 0 && (size_t)len < sizeof json) (void)!write(fd, json, (size_t)len);
	close(fd);
	if (rt_config.trace) rt_trace("seeded %s (scale=%d fps=%d)", path, scale, fps_cap);
}

static bool has_brick_mod(void) {
	const char *roots[2] = {rt_config.overlay_dir, rt_config.rom_dir};
	for (int i = 0; i < 2; i++) {
		if (!roots[i]) continue;
		char path[4096];
		int n = snprintf(path, sizeof path, "%s/mods/brick/brick.mpq/modinfo.json", roots[i]);
		if (n > 0 && (size_t)n < sizeof path && access(path, F_OK) == 0) return true;
	}
	return false;
}

static void parse_res(const char *arg, int *out_w, int *out_h) {
	int w = 0, h = 0;
	char extra = 0;
	if (sscanf(arg, "%dx%d%c", &w, &h, &extra) != 2 || w < 320 || w > 1920 || (w & 7) != 0 ||
		h < 240 || h > 1080 || (h & 7) != 0)
		die("--res %s: expected <W>x<H> with W in 320..1920, H in 240..1080, both multiples of 8", arg);
	*out_w = w;
	*out_h = h;
}

// --- the game's table of texture users, with an index (build 95035) ---
// The renderer of the game keeps one record for every texture in use and finds a texture's record by looking
// through all of them, twice for every texture of every material it sets up (the function around image+0x132cd00:
// the loops at +0x132ce38 and +0x132ce9c). Entering a game sets thousands of materials up against thousands of
// records, on one thread, with the main thread waiting for the table: minutes on this machine. The two loops
// become calls here, where a hash table from texture to record answers at once.
//
// What the answer rests on: a record's texture ([record+56]) is set once, before the record is put in the table
// (image+0x13352b8 has that one caller), and records are put in the table at one place (+0x132cf94), which
// tells this index too. Records leave the table elsewhere, unseen: an entry of the index is a hint, checked
// against the table itself whenever it is used, and looked for the game's way when it no longer holds. A
// table that grew without this index being told is read anew. D2R_USERS_CHECK=1 compares every answer with
// the game's own way of finding it and stops at a difference; D2R_USERS_INDEX=0 leaves the game as it is.

typedef struct {
	void *texture; // NULL: free
	uint32_t at;   // where in the table its record was last seen
} UserSlot;

static struct {
	pthread_mutex_t lock;
	void *table;	  // the game's table this index is of: there is one
	UserSlot *slots;  // open addressing, linear probing; never more than half full
	uint32_t room, used;
	uint32_t count; // the table's records when it was last looked at
	void *last;		// and the last of them
	bool check;
	uint64_t finds, looked_through, read_anew;
} users = {.lock = PTHREAD_MUTEX_INITIALIZER};

static inline void *record_texture(void *record) {
	return *(void **)((char *)record + 56);
}

static UserSlot *user_slot(void *texture) {
	uint32_t at = (uint32_t)(((uintptr_t)texture >> 4) * 0x9e3779b97f4a7c15ull >> 32) & (users.room - 1);
	while (users.slots[at].texture && users.slots[at].texture != texture) at = (at + 1) & (users.room - 1);
	return &users.slots[at];
}

static void user_note(void *texture, uint32_t at) {
	if ((users.used + 1) * 2 > users.room) {
		UserSlot *old = users.slots;
		uint32_t old_room = users.room;
		users.room = old_room * 2;
		users.slots = calloc(users.room, sizeof *users.slots);
		if (!users.slots) die("out of memory for the index of texture users");
		users.used = 0;
		for (uint32_t i = 0; i < old_room; i++)
			if (old[i].texture) {
				*user_slot(old[i].texture) = old[i];
				users.used++;
			}
		free(old);
	}
	UserSlot *slot = user_slot(texture);
	if (!slot->texture) users.used++;
	*slot = (UserSlot){texture, at};
}

static void users_read_anew(void **records, uint32_t count) {
	if (users.slots) memset(users.slots, 0, users.room * sizeof *users.slots);
	users.used = 0;
	// The game finds the first record of a texture: the first is the one the index keeps.
	for (uint32_t i = count; i-- > 0;) user_note(record_texture(records[i]), i);
	users.count = count;
	users.last = count ? records[count - 1] : NULL;
	users.read_anew++;
}

static void *users_look_through(void **records, uint32_t count, void *texture, uint32_t *at) {
	for (uint32_t i = 0; i < count; i++)
		if (record_texture(records[i]) == texture) {
			*at = i;
			return records[i];
		}
	return NULL;
}

// In place of the game's loop: the record of `texture` in `table` ({records, count at +8}), or NULL.
static void *users_find(void *table, void *texture) {
	void **records = *(void ***)table;
	uint32_t count = *(uint32_t *)((char *)table + 8), at = 0;
	pthread_mutex_lock(&users.lock);
	if (!users.table) users.table = table;
	void *found = NULL;
	if (users.table != table) found = users_look_through(records, count, texture, &at); // a second table: the game's way
	else {
		// Fewer records than there were is the game taking some out, which the hints live with. More, or
		// another last record among as many, is a record put in that this index was not told of.
		if (count > users.count || (count == users.count && count && records[count - 1] != users.last)) users_read_anew(records, count);
		users.count = count;
		users.last = count ? records[count - 1] : NULL;
		users.finds++;
		UserSlot *slot = user_slot(texture);
		if (slot->texture) {
			if (slot->at < count && record_texture(records[slot->at]) == texture) found = records[slot->at];
			else {
				users.looked_through++;
				found = users_look_through(records, count, texture, &at);
				// A texture without a record keeps its slot, pointing nowhere: slots are not taken out of the chain.
				slot->at = found ? at : UINT32_MAX;
			}
		}
		if (users.check) {
			void *theirs = users_look_through(records, count, texture, &at);
			if (theirs != found) die("the index of texture users found %p for texture %p among %u records, the game %p", found, texture, count, theirs);
		}
		if (rt_config.trace && !(users.finds & 0xfffff))
			rt_trace("users index finds=%llu looked_through=%llu read_anew=%llu records=%u", (unsigned long long)users.finds,
					 (unsigned long long)users.looked_through, (unsigned long long)users.read_anew, count);
	}
	pthread_mutex_unlock(&users.lock);
	return found;
}

// After the game's `records[at] = record` (the count is at + 1 by then).
static void users_put(void *table, void *record, uint64_t at) {
	pthread_mutex_lock(&users.lock);
	if (users.table == table) {
		if (at == users.count) {
			// An earlier record of the same texture stays the one that is found, as in the game's loop.
			UserSlot *slot = user_slot(record_texture(record));
			if (!slot->texture || slot->at == UINT32_MAX) user_note(record_texture(record), (uint32_t)at);
			users.count = (uint32_t)at + 1;
			users.last = record;
		} else users.count = 0, users.last = NULL; // not where this index thought the table ended: read it anew
	}
	pthread_mutex_unlock(&users.lock);
}

static void index_texture_users(void) {
	const char *wanted = getenv("D2R_USERS_INDEX");
	if (wanted && !strcmp(wanted, "0")) return;
	enum { FIND_1 = 0x132ce2c, FIND_2 = 0x132ce90, PUT = 0x132cf94, SET = 0x133536c };
	static const struct { uint32_t at, expected; } guards[] = {
		{FIND_1, 0xb9400a68}, {FIND_1 + 4, 0x340001a8}, {FIND_1 + 8, 0xf9400269}, {FIND_1 + 12, 0xf9400136}, {FIND_1 + 16, 0xf9401eca},
		{FIND_1 + 0x2c, 0xf940ae60}, /* ldr x0, [x19, #344]: where both ends of the first loop meet */
		{FIND_2, 0xb9400a68}, {FIND_2 + 4, 0x340001a8}, {FIND_2 + 8, 0xf9400269}, {FIND_2 + 12, 0xf9400136}, {FIND_2 + 16, 0xf9401eca},
		{FIND_2 + 0x2c, 0xf940ae60},
		{PUT - 12, 0xf9400260}, {PUT - 8, 0x11000548}, {PUT - 4, 0xb9000a68}, {PUT, 0xf82a781c}, /* count = at + 1; str x28, [x0, x10, lsl #3] */
		{SET, 0xf9001e74}, /* str x20, [x19, #56]: the one place a record is given its texture */
	};
	// The veneers go in what is left of the last page of text: a call reaches them, and they reach here.
	uint32_t veneers = (mod.hdr.text_size + 15) & ~15u;
	enum { VENEER_BYTES = 16 + 48 };
	bool fits = veneers + VENEER_BYTES <= ((mod.hdr.text_size + PAGE - 1) & ~(uint32_t)(PAGE - 1)) && veneers + VENEER_BYTES <= mod.hdr.ro_off;
	for (size_t i = 0; fits && i < VENEER_BYTES / 4; i++) fits = *(uint32_t *)(mod.base + veneers + 4 * i) == 0;
	for (size_t i = 0; i < sizeof guards / sizeof guards[0]; i++)
		if (!fits || guards[i].at + 4 > mod.hdr.text_size || *(uint32_t *)(mod.base + guards[i].at) != guards[i].expected) {
			fprintf(stderr, "runtime: the table of texture users is not where build 95035 has it (image+0x%x); it stays as slow as it is\n", guards[i].at);
			return;
		}
	users.check = getenv("D2R_USERS_CHECK") != NULL;
	users.room = 4096;
	users.slots = calloc(users.room, sizeof *users.slots);
	if (!users.slots) die("out of memory for the index of texture users");
	const char *what = "the index of texture users";
	uint32_t find = veneers, put = veneers + 16;
	uint64_t find_at = (uint64_t)(uintptr_t)users_find, put_at = (uint64_t)(uintptr_t)users_put;
	// find: ldr x16, [pc, #8]; br x16; .quad users_find
	patch_text_u32(find, 0x58000050, what);
	patch_text_u32(find + 4, 0xd61f0200, what);
	patch_text_u32(find + 8, (uint32_t)find_at, what);
	patch_text_u32(find + 12, (uint32_t)(find_at >> 32), what);
	// put: the store it stands for, then users_put(x19, x28, x10) with x10 kept for the game.
	static const uint32_t put_code[] = {
		0xf82a781c, /* str x28, [x0, x10, lsl #3] */
		0xa9bf7bea, /* stp x10, x30, [sp, #-16]! */
		0xaa1303e0, /* mov x0, x19 */
		0xaa1c03e1, /* mov x1, x28 */
		0xaa0a03e2, /* mov x2, x10 */
		0x580000b0, /* ldr x16, [pc, #20] */
		0xd63f0200, /* blr x16 */
		0xa8c17bea, /* ldp x10, x30, [sp], #16 */
		0xd65f03c0, /* ret */
		0xd503201f, /* nop */
	};
	for (size_t i = 0; i < sizeof put_code / sizeof put_code[0]; i++) patch_text_u32(put + 4 * (uint32_t)i, put_code[i], what);
	patch_text_u32(put + 40, (uint32_t)put_at, what);
	patch_text_u32(put + 44, (uint32_t)(put_at >> 32), what);
	const uint32_t loops[2] = {FIND_1, FIND_2};
	for (int i = 0; i < 2; i++) {
		uint32_t at = loops[i];
		patch_text_u32(at, 0xaa1303e0, what);											 // mov x0, x19
		patch_text_u32(at + 4, 0xaa1903e1, what);										 // mov x1, x25
		patch_text_u32(at + 8, 0x94000000 | ((find - (at + 8)) >> 2 & 0x3ffffff), what); // bl find
		patch_text_u32(at + 12, 0xaa0003f6, what);										 // mov x22, x0
		patch_text_u32(at + 16, 0x14000007, what);										 // b at + 0x2c
	}
	patch_text_u32(PUT, 0x94000000 | ((put - PUT) >> 2 & 0x3ffffff), what); // bl put
	if (rt_config.trace) rt_trace("patch texture users index%s", users.check ? " (checked)" : "");
}

// The game keeps the files it has loaded in a cache of 250 MB (0xfa00000), a constant in its start-up code:
// `mov w10, #0xfa00000` at image+0x1348cc, of build 95035. --asset-cache <MB> makes that constant smaller for a
// machine with less memory than the console; an image with other code there is refused.
static void tune_asset_cache(unsigned long megabytes) {
	enum { AT = 0x1348cc };
	const uint32_t expected = 0x52a1f40a;
	uint32_t *insn = (uint32_t *)(mod.base + AT);
	if (megabytes < 16 || megabytes > 250) die("--asset-cache %lu: not between 16 and 250 (MB)", megabytes);
	if (AT + 4 > mod.hdr.text_size || *insn != expected) die("--asset-cache: this image does not have the asset cache's size at image+0x%x", AT);
	uintptr_t page = (uintptr_t)insn & ~(uintptr_t)(PAGE - 1);
	if (mprotect((void *)page, PAGE, PROT_READ | PROT_WRITE | PROT_EXEC) != 0) die("--asset-cache: cannot write the text segment");
	poke(insn, 0x52a0000a | (uint32_t)(megabytes * 16) << 5); // movz w10, #(MB * 16), lsl #16
}

// A veneer in what is left of the last page of text, after those of the index of texture users: the `count`
// instructions of `lead`, then `ldr x16, [pc, #8]; br x16; .quad to`. A call in the text reaches it, and it
// reaches `to`. 0 when there is no room.
static uint32_t veneer_after(const uint32_t *lead, uint32_t count, void *to, const char *what) {
	static uint32_t next;
	if (!next) next = ((mod.hdr.text_size + 15) & ~15u) + 64;
	uint32_t at = next, size = (4 * count + 16 + 15) & ~15u;
	if (at + size > ((mod.hdr.text_size + PAGE - 1) & ~(uint32_t)(PAGE - 1)) || at + size > mod.hdr.ro_off) return 0;
	for (uint32_t i = 0; i < size; i += 4)
		if (*(uint32_t *)(mod.base + at + i) != 0) return 0;
	uint64_t address = (uint64_t)(uintptr_t)to;
	for (uint32_t i = 0; i < count; i++) patch_text_u32(at + 4 * i, lead[i], what);
	patch_text_u32(at + 4 * count, 0x58000050, what);
	patch_text_u32(at + 4 * count + 4, 0xd61f0200, what);
	patch_text_u32(at + 4 * count + 8, (uint32_t)address, what);
	patch_text_u32(at + 4 * count + 12, (uint32_t)(address >> 32), what);
	next += size;
	return at;
}

static uint32_t veneer_to(void *to, const char *what) {
	return veneer_after(NULL, 0, to, what);
}

// --- the game's cache of loaded files, on a machine that cannot afford its size (build 95035) ---
// The files the game has loaded stay in a cache: an arena as large as the cache may get (250 MB on the console,
// --asset-cache <MB> here), and a count of the bytes in it. A file that would take the count past the size waits
// for room: the game throws out what nothing uses any more, and when there is nothing to throw out it sleeps
// 5 ms and looks again, ten times, and then gives the file up as one that could not be loaded (the loop around
// image+0xe09ae4). The same happens when the arena has no free stretch long enough. With 250 MB that never
// comes to anything. With a cache this machine can afford it does, whenever what is in use at one moment is
// more than the cache: tables of text loaded at start-up were given up at random, which leaves the whole game
// without text, and a walk into new ground stopped for those 50 ms again and again.
//
// Here the size is what the cache is brought back to, not what a load fails at. With nothing left to throw out
// the file is loaded at once, from the arena while it has room and from this machine's memory when it has not;
// the count goes on counting it, so the cache shrinks again as soon as something can go. What is not from the
// arena is remembered, for the one place that gives a file's memory back (image+0xe0b5d4).
enum { ASSET_ALLOCATE = 0x1b6a800, ASSET_FREE = 0x1b6aa20, ASSET_SPILLS = 4096 };
static struct {
	void *blocks[ASSET_SPILLS];
	size_t sizes[ASSET_SPILLS];
	int count, most;
	size_t bytes, most_bytes;
	pthread_mutex_t lock;
} spill = {.lock = PTHREAD_MUTEX_INITIALIZER};

// In place of the arena's allocation for a file (the game holds the arena's lock).
static void *asset_allocate(void *arena, size_t alignment, size_t size) {
	void *block = ((void *(*)(void *, size_t, size_t))(uintptr_t)(mod.base + ASSET_ALLOCATE))(arena, alignment, size);
	if (block || size == 0) return block;
	pthread_mutex_lock(&spill.lock);
	if (spill.count < ASSET_SPILLS && posix_memalign(&block, alignment < sizeof(void *) ? sizeof(void *) : alignment, size) == 0) {
		spill.blocks[spill.count] = block;
		spill.sizes[spill.count++] = size;
		spill.bytes += size;
		if (spill.bytes > spill.most_bytes) {
			// Told at every 4 MB more than there has ever been.
			bool tell = rt_config.trace && spill.bytes >> 22 != spill.most_bytes >> 22;
			spill.most_bytes = spill.bytes;
			if (spill.count > spill.most) spill.most = spill.count;
			if (tell) rt_trace("asset cache: %zuk in %d files past the arena", spill.bytes / 1024, spill.count);
		}
	} else block = NULL;
	pthread_mutex_unlock(&spill.lock);
	return block;
}

// In place of the arena's free for a file's memory.
static void asset_free(void *arena, void *block) {
	pthread_mutex_lock(&spill.lock);
	int at = spill.count;
	while (at-- > 0 && spill.blocks[at] != block) {}
	if (at >= 0) {
		spill.bytes -= spill.sizes[at];
		spill.blocks[at] = spill.blocks[--spill.count];
		spill.sizes[at] = spill.sizes[spill.count];
	}
	pthread_mutex_unlock(&spill.lock);
	if (at >= 0) free(block);
	else ((void (*)(void *, void *))(uintptr_t)(mod.base + ASSET_FREE))(arena, block);
}

static void soften_asset_cache(void) {
	enum { ALLOCATE_CALL = 0xe09b14, FREE_CALL = 0xe0b5d4 };
	static const struct { uint32_t at, expected, patched; } sites[] = {
		{0xe09ae4, 0x37f803dc, 0x37f803dc},		 /* tbnz w28, #31, give up: nothing came of the try past the size */
		{0xe09b44, 0x3707fd19, 0x3707fd19},		 /* tbnz w25, #0, look again: something was thrown out */
		{0xe09b48, 0x340001fc, 0x37f801fc},		 /* cbz w28, give up        -> tbnz w28, #31, give up */
		{0xe09b4c, 0xaa1803e0, 0x52b0001c},		 /* mov x0, x24 (5 ms)      -> mov w28, #0x80000000: the last try */
		{0xe09b50, 0x5100079c, 0x17ffffeb},		 /* sub w28, w28, #1        -> b allocate (image+0xe09afc) */
		{0xe09b54, 0x9435d0d3, 0xd503201f},		 /* bl nn::os::SleepThread  -> nop */
		{0xe09b58, 0x17ffffe3, 0xd503201f},		 /* b look again            -> nop */
		{0xe09b0c, 0x52800201, 0x52800201},		 /* mov w1, #16 */
		{0xe09b10, 0xaa1503e2, 0xaa1503e2},		 /* mov x2, x21 */
		{ALLOCATE_CALL, 0x9435833b, 0x9435833b}, /* bl allocate(arena, 16, size) */
		{0xe0b5cc, 0xf94002c0, 0xf94002c0},		 /* ldr x0, [x22]: the arena */
		{0xe0b5d0, 0xaa1403e1, 0xaa1403e1},		 /* mov x1, x20 */
		{FREE_CALL, 0x94357d13, 0x94357d13},	 /* bl free(arena, block) */
	};
	const char *what = "the asset cache";
	for (size_t i = 0; i < sizeof sites / sizeof sites[0]; i++)
		if (sites[i].at + 4 > mod.hdr.text_size || *(uint32_t *)(mod.base + sites[i].at) != sites[i].expected) {
			fprintf(stderr, "runtime: the asset cache's wait for room is not at image+0x%x; a full cache still fails loads\n", sites[i].at);
			return;
		}
	uint32_t allocate = veneer_to(asset_allocate, what), release = veneer_to(asset_free, what);
	if (!allocate || !release) {
		fprintf(stderr, "runtime: no room for the asset cache's veneers; a full cache still fails loads\n");
		return;
	}
	for (size_t i = 0; i < sizeof sites / sizeof sites[0]; i++)
		if (sites[i].patched != sites[i].expected) patch_text_u32(sites[i].at, sites[i].patched, what);
	patch_text_u32(ALLOCATE_CALL, 0x94000000 | ((allocate - ALLOCATE_CALL) >> 2 & 0x3ffffff), what);
	patch_text_u32(FREE_CALL, 0x94000000 | ((release - FREE_CALL) >> 2 & 0x3ffffff), what);
	if (rt_config.trace) rt_trace("patch asset cache: loads past its size instead of failing");
}

// Offline characters are offered only within 30 days of the console's last Battle.net sign-in, kept as
// "User Last Online" in save:/Settings/Settings.json. This machine never signs in, so both outcomes of that
// check (image+0x1979bc for a stored time, image+0x1979c4 for none) become "allowed" (build 95035).
static void allow_offline_play(void) {
	static const struct { uint32_t at, expected; } sites[] = {{0x1979bc, 0x1a9fa7e8 /* cset w8, lt */}, {0x1979c4, 0x2a1f03e8 /* mov w8, wzr */}};
	for (size_t i = 0; i < sizeof sites / sizeof sites[0]; i++) {
		uint32_t *insn = (uint32_t *)(mod.base + sites[i].at);
		if (sites[i].at + 4 > mod.hdr.text_size || *insn != sites[i].expected) {
			fprintf(stderr, "runtime: offline play check not found at image+0x%x; leaving it as is\n", sites[i].at);
			return;
		}
	}
	for (size_t i = 0; i < sizeof sites / sizeof sites[0]; i++) {
		uint32_t *insn = (uint32_t *)(mod.base + sites[i].at);
		uintptr_t page = (uintptr_t)insn & ~(uintptr_t)(PAGE - 1);
		if (mprotect((void *)page, PAGE, PROT_READ | PROT_WRITE | PROT_EXEC) != 0) die("offline play: cannot write the text segment");
		poke(insn, 0x52800028); // mov w8, #1
	}
}

// A game, offline ones included, is a client and a server that exchange heartbeats: when one is not answered
// by its deadline, the side waiting for it logs "Heartbeat timeout, disconnecting..." and leaves the game for
// the main menu. Here a single frame of creating a game can take longer than that deadline (33 s was seen on
// the Brick, with the SD card and little memory), and nothing can be lost on the way between the two. Both
// places that find an answer overdue (image+0x2c21ec and image+0x2c2df8, build 95035) skip the disconnect and
// go on to send the next heartbeat.
static void keep_stalled_game(void) {
	static const struct { uint32_t at, expected; } sites[] = {
		{0x2c21e0, 0x6b13013f}, /* cmp  w9, w19: the deadline against now */
		{0x2c21ec, 0x340001a9}, /* cbz  w9, +0x34: nothing is waited for */
		{0x2c2de0, 0x6b13013f},
		{0x2c2df8, 0x340001a9},
	};
	for (size_t i = 0; i < sizeof sites / sizeof sites[0]; i++) {
		if (sites[i].at + 4 > mod.hdr.text_size || *(uint32_t *)(mod.base + sites[i].at) != sites[i].expected) {
			fprintf(stderr, "runtime: heartbeat deadline not found at image+0x%x; leaving it as is\n", sites[i].at);
			return;
		}
	}
	patch_text_u32(0x2c21ec, 0x1400000d, "heartbeat deadline"); // b +0x34
	patch_text_u32(0x2c2df8, 0x1400000d, "heartbeat deadline");
	if (rt_config.trace) rt_trace("patch heartbeat deadline: no disconnect");
}

// The game draws its remastered scene every frame once a game is entered, also while the original renderer
// alone shows: about 900 draws and a dozen compute dispatches a frame that lead to no picture, and most of
// the frame for the game's threads and this runtime's. The scene cannot be turned off as a whole (the byte at
// 0x2d50 of the renderer, set in the game's frame at image+0x859c30): its panels, labels and map are part of
// it, and are drawn over the original picture too. It is drawn by image+0x163cddc as a list of 22 passes,
// each run as a job by the function at image+0x15f7464 through `blr x8` at image+0x15f7540, x21 being the
// pass's place in the list (build 95035). The first two draw what is not the world; pass 2 (0x166d5c4) only
// builds lists consumed by passes 11..20. While none of the remastered picture shows (the blend of
// find_renderer_toggle is 0 and goes to 0), or --legacy is about to switch to the original renderer, passes
// 2..21 are not run: they leave their targets as they were, which nothing looks at.
enum { SCENE_PASSES = 22, WORLD_PASSES_FROM = 2 };
// Where each pass is run (image offsets), and the events it tells the passes that wait for it about.
static const struct { uint32_t run, makes[2]; } scene_passes[SCENE_PASSES] = {
	{0x166cae0, {0}}, {0x166d434, {0}}, {0x166d5c4, {0}}, {0x166f82c, {0}}, {0x167173c, {0}}, {0x16717d8, {0}},
	{0x1671874, {0}}, {0x1671910, {0}}, {0x16719ac, {0}}, {0x1672ab4, {0x210008ec}}, {0x16732ac, {0x7828b784}},
	{0x16733f8, {0xa76b335f, 0xaf21fb7d}}, {0x1673898, {0}}, {0x1673a7c, {0}}, {0x1673afc, {0}}, {0x1673d7c, {0}},
	{0x1674228, {0}}, {0x167456c, {0}}, {0x1674a70, {0}}, {0x1674d48, {0x6793d380}}, {0x1674fb0, {0}}, {0x167547c, {0}},
};
enum { DRAW_SCENE = 0x163cddc, DRAW_SCENE_CALL = 0x859f9c, RUN_PASS_CALL = 0x15f7540, BLEND_AT = 0x2dc7758 };
// The pass at place 9 is also the one that empties the list the renderer (8 bytes into a pass) adds a few
// entries to at the start of every frame (image+0x1636774 on; emptied at image+0x1673190): the number of them
// is at 0x126870 of the renderer. Not run, it left the list growing by some 40 entries a second for as long
// as the original renderer showed.
enum { LIST_PASS = 9, LIST_COUNT = 0x126870 };
static _Atomic bool world_unshown; // decided once for all the passes of a frame: the switch may come from another thread

// Under --brick --legacy, brick-mod replaces all 3D frontend dioramas (Main Menu, Character Select,
// Character Create) with 2D BrickBackdrop. Skipping remastered 3D world passes (2..21), Cull1/2,
// PopcornFX, and model poses while no game session is active raises Title/Menu/Door from 5-10 FPS
// (100-183 ms/frame) to ~60 FPS. Set D2R_FRONTEND_3D_SKIP=0 to disable.
static bool frontend_3d_skip(void) {
	static int enabled = -1;
	if (enabled < 0) {
		const char *env = getenv("D2R_FRONTEND_3D_SKIP");
		enabled = (env && env[0]) ? (atoi(env) != 0) : (rt_config.brick_edition && rt_config.legacy_start);
	}
	return enabled != 0 && rt_config.game_session != NULL && *rt_config.game_session == NULL;
}

// None of the remastered world shows now, nor is a blend towards it under way.
static bool no_world_shown(void) {
	const float *blend = (const float *)(mod.base + BLEND_AT);
	return (blend[0] == 0 && blend[2] == 0) || rt_legacy_pending() || frontend_3d_skip();
}

static void draw_scene(void *renderer) {
	atomic_store(&world_unshown, no_world_shown());
	((void (*)(void *))(uintptr_t)(mod.base + DRAW_SCENE))(renderer);
	atomic_store(&world_unshown, false);
}

static void run_scene_pass(void *pass, void *context, void (*run)(void *, void *), uint64_t place) {
	if (place >= WORLD_PASSES_FROM && place < SCENE_PASSES && (uint8_t *)(uintptr_t)run == mod.base + scene_passes[place].run &&
		atomic_load(&world_unshown)) {
		// The passes that wait for what this one makes are told it is there: the list's events, named by a
		// number each (16 bytes: place of its bit, name), are bits of the word at 0x3320 of the list.
		uint8_t *list = *(uint8_t **)((uint8_t *)context + 32);
		const struct { uint32_t bit, name; uint64_t unused; } *events = *(void **)(list + 0x3108);
		uint64_t count = *(uint64_t *)(list + 0x3110);
		for (int i = 0; i < 2 && scene_passes[place].makes[i]; i++)
			for (uint64_t e = 0; e < count; e++)
				if (events[e].name == scene_passes[place].makes[i]) {
					__atomic_fetch_or((uint32_t *)(list + 0x3320), 1u << events[e].bit, __ATOMIC_SEQ_CST);
					break;
				}
		if (place == LIST_PASS) *(uint64_t *)(*(uint8_t **)((uint8_t *)pass + 8) + LIST_COUNT) = 0;
		return;
	}
	run(pass, context);
}

static void skip_unshown_passes(void) {
	static const struct { uint32_t at, expected; } sites[] = {
		{RUN_PASS_CALL - 0x14, 0xf9400288}, /* ldr x8, [x20] */
		{RUN_PASS_CALL - 0x10, 0xf9400908}, /* ldr x8, [x8, #16] */
		{RUN_PASS_CALL - 0xc, 0x9104e301},	/* add x1, x24, #0x138 */
		{RUN_PASS_CALL - 8, 0xaa1403e0},	/* mov x0, x20 */
		{RUN_PASS_CALL, 0xd63f0100},		/* blr x8 */
		{DRAW_SCENE_CALL - 4, 0xf94426c0},	/* ldr x0, [x22, #2120]: the renderer */
		{DRAW_SCENE_CALL, 0x94000000 | ((DRAW_SCENE - DRAW_SCENE_CALL) >> 2 & 0x3ffffff)},
		{0x1672ad4, 0xf9400418},			/* ldr x24, [x0, #8]: the list pass's renderer */
		{0x1673190, 0xf90006ff},			/* str xzr, [x23, #8]: where it empties the list */
	};
	for (size_t i = 0; i < sizeof sites / sizeof sites[0]; i++)
		if (sites[i].at + 4 > mod.hdr.text_size || *(uint32_t *)(mod.base + sites[i].at) != sites[i].expected) {
			fprintf(stderr, "runtime: the remastered scene's passes are not run where build 95035 runs them (image+0x%x); all of them are drawn under the original renderer too\n", sites[i].at);
			return;
		}
	static const uint32_t lead[] = {0xaa0803e2 /* mov x2, x8 */, 0xaa1503e3 /* mov x3, x21 */};
	const char *what = "remastered scene passes";
	uint32_t pass_veneer = veneer_after(lead, 2, run_scene_pass, what), scene_veneer = pass_veneer ? veneer_to(draw_scene, what) : 0;
	if (!scene_veneer) {
		fprintf(stderr, "runtime: no room for a veneer; the remastered scene's passes are all drawn under the original renderer too\n");
		return;
	}
	// The pass call first: until the scene's call is replaced too, every pass is run.
	patch_text_u32(RUN_PASS_CALL, 0x94000000 | ((pass_veneer - RUN_PASS_CALL) >> 2 & 0x3ffffff), what);
	patch_text_u32(DRAW_SCENE_CALL, 0x94000000 | ((scene_veneer - DRAW_SCENE_CALL) >> 2 & 0x3ffffff), what);
	if (rt_config.trace) rt_trace("patch remastered scene passes: the world's are not run while the original renderer alone shows");
}

// At the start of a frame the game moves the skeletons of its models: one job each (image+0x121cc8c on),
// which asks the function at image+0x1208ac4 for each part of a model whether it is in sight, and works out
// the pose (image+0x16acfe8 with 1) only of those that are. That was a seventh of the game thread's frame in
// the first act's camp on the Brick, the thread waiting for the jobs, and most of what its two job threads
// did. While none of the remastered world shows, no model is in sight: the original renderer draws its own
// pictures of them. The two calls are the only ones of that function (build 95035).
enum { MODEL_IN_SIGHT = 0x1208ac4 };

static uint32_t model_in_sight(void *part) {
	if (no_world_shown()) return 0;
	return ((uint32_t (*)(void *))(uintptr_t)(mod.base + MODEL_IN_SIGHT))(part);
}

static void skip_unseen_poses(void) {
	static const uint32_t calls[] = {0x121cdc4, 0x121ce38};
	const char *what = "unseen models' poses";
	for (size_t i = 0; i < 2; i++)
		if (calls[i] + 4 > mod.hdr.text_size ||
			*(uint32_t *)(mod.base + calls[i]) != (0x94000000 | ((MODEL_IN_SIGHT - calls[i]) >> 2 & 0x3ffffff))) {
			fprintf(stderr, "runtime: models are not asked whether they are in sight at image+0x%x; their poses are worked out under the original renderer too\n", calls[i]);
			return;
		}
	uint32_t veneer = veneer_to(model_in_sight, what);
	if (!veneer) {
		fprintf(stderr, "runtime: no room for a veneer; models' poses are worked out under the original renderer too\n");
		return;
	}
	for (size_t i = 0; i < 2; i++) patch_text_u32(calls[i], 0x94000000 | ((veneer - calls[i]) >> 2 & 0x3ffffff), what);
	if (rt_config.trace) rt_trace("patch unseen models' poses: not worked out while the original renderer alone shows");
}

// Suppresses render-only Remastered 3D Main/Worker prep while no_world_shown() is true (build 95035):
// - PREP2 (0x163a850 at 0x859f30): clears engine's own cull1 enable flag (renderer+0x126304) around call.
// - PREP3 (0x163b564 at 0x859f40): clears engine's own cull2 enable flag (renderer+0x126305) around call,
//   which also empties the cull2 job list so DRAW_SCENE (0x163ce58) skips its wait/sort loop.
// - PopcornFX (0x14efad4 at 0x1636d40): passes simulate=0 so pending VFX deletions still drain cleanly
//   (zero leaks) and render-graph event 0x0b5902d1 still fires, while skipping all 3D particle simulation jobs.
enum {
	PREP2_CULL1 = 0x163a850, PREP2_CULL1_CALL = 0x859f30, CULL1_ENABLE_OFF = 0x126304,
	PREP3_CULL2 = 0x163b564, PREP3_CULL2_CALL = 0x859f40, CULL2_ENABLE_OFF = 0x126305,
	VFX_UPDATE = 0x14efad4, VFX_UPDATE_CALL = 0x1636d40,
};

static void renderer_cull1(void *renderer) {
	uint8_t *en = (uint8_t *)renderer + CULL1_ENABLE_OFF;
	uint8_t saved = *en;
	if (no_world_shown()) *en = 0;
	((void (*)(void *))(uintptr_t)(mod.base + PREP2_CULL1))(renderer);
	*en = saved;
}

static void renderer_cull2(void *renderer) {
	uint8_t *en = (uint8_t *)renderer + CULL2_ENABLE_OFF;
	uint8_t saved = *en;
	if (no_world_shown()) *en = 0;
	((void (*)(void *))(uintptr_t)(mod.base + PREP3_CULL2))(renderer);
	*en = saved;
}

static void vfx_update(void *mgr, uint32_t simulate, float dt) {
	if (no_world_shown()) simulate = 0;
	((void (*)(void *, uint32_t, float))(uintptr_t)(mod.base + VFX_UPDATE))(mgr, simulate, dt);
}

static void skip_unseen_3d_prep(void) {
	const char *no_skip = getenv("D2R_NO_3D_PREP_SKIP");
	if (no_skip && atoi(no_skip) != 0) return;
	static const struct { uint32_t at, expected; } sites[] = {
		{0x859f2c, 0xf94426c0},  /* ldr x0, [x22, #2120] */
		{0x859f30, 0x94378248},  /* bl  0x163a850 (PREP2_CULL1) */
		{0x163a890, 0x528c6088}, /* mov  w8, #0x6304 */
		{0x163a894, 0x72a00248}, /* movk w8, #0x12, lsl #16 */
		{0x163a898, 0x38686a68}, /* ldrb w8, [x19, x8] */
		{0x163a89c, 0x34000128}, /* cbz  w8, 0x163a8c0 */
		{0x859f3c, 0xf94426c0},  /* ldr x0, [x22, #2120] */
		{0x859f40, 0x94378589},  /* bl  0x163b564 (PREP3_CULL2) */
		{0x163b598, 0x528c60a8}, /* mov  w8, #0x6305 */
		{0x163b59c, 0x72a00248}, /* movk w8, #0x12, lsl #16 */
		{0x163b5a0, 0x8b08001b}, /* add  x27, x0, x8 */
		{0x163c0a0, 0x39400368}, /* ldrb w8, [x27] */
		{0x163c0a4, 0x340054c8}, /* cbz  w8, 0x163cb3c */
		{0x1636d34, 0xf9419b40}, /* ldr  x0, [x26, #816] */
		{0x1636d3c, 0x39400b61}, /* ldrb w1, [x27, #2] */
		{0x1636d40, 0x97fae365}, /* bl   0x14efad4 (VFX_UPDATE) */
		{0x14efd8c, 0xb94003e8}, /* ldr  w8, [sp] */
		{0x14efd94, 0x36000768}, /* tbz  w8, #0, 0x14efe80 */
	};
	const char *what = "unseen 3D prep";
	for (size_t i = 0; i < sizeof sites / sizeof sites[0]; i++)
		if (sites[i].at + 4 > mod.hdr.text_size || *(uint32_t *)(mod.base + sites[i].at) != sites[i].expected) {
			fprintf(stderr, "runtime: unseen 3D prep site not found at image+0x%x; leaving cull/VFX active\n", sites[i].at);
			return;
		}
	uint32_t v_cull1 = veneer_to(renderer_cull1, what);
	uint32_t v_cull2 = v_cull1 ? veneer_to(renderer_cull2, what) : 0;
	uint32_t v_vfx = v_cull2 ? veneer_to(vfx_update, what) : 0;
	if (!v_vfx) {
		fprintf(stderr, "runtime: no room for unseen 3D prep veneers; leaving cull/VFX active\n");
		return;
	}
	patch_text_u32(PREP2_CULL1_CALL, 0x94000000 | ((v_cull1 - PREP2_CULL1_CALL) >> 2 & 0x3ffffff), what);
	patch_text_u32(PREP3_CULL2_CALL, 0x94000000 | ((v_cull2 - PREP3_CULL2_CALL) >> 2 & 0x3ffffff), what);
	patch_text_u32(VFX_UPDATE_CALL, 0x94000000 | ((v_vfx - VFX_UPDATE_CALL) >> 2 & 0x3ffffff), what);
	if (rt_config.trace) rt_trace("patch unseen 3D prep: cull1, cull2 and PopcornFX skipped while original renderer alone shows");
}

// The game switches between its remastered renderer and the original 2D one in the function at
// image+0xb1b1e0 (build 95035): its "ToggleLegacy" message and "Toggle Renderer" key both end there. It
// starts a blend between the two, kept as three floats at image+0x2dc7758, when the game at
// image+0x2d27b80 allows it. The runtime calls it for the pad (runtime/device.c).
static void find_renderer_toggle(void) {
	static const uint32_t expected[] = {0xd103c3ff, 0xa90b5ff8, 0xa90c57f6, 0xa90d4ff4, 0xa90e7bfd, 0x910383fd};
	enum { AT = 0xb1b1e0, SESSION = 0x2d27b80, BLEND = 0x2dc7758 };
	if (AT + sizeof expected > mod.hdr.text_size || memcmp(mod.base + AT, expected, sizeof expected) != 0) {
		fprintf(stderr, "runtime: renderer switch not found at image+0x%x; the original renderer is not available\n", AT);
		return;
	}
	rt_config.toggle_renderer = (void (*)(void))(uintptr_t)(mod.base + AT);
	rt_config.game_session = (void *const *)(mod.base + SESSION);
	rt_config.renderer_blend = (const float *)(mod.base + BLEND);

	// Allow Reign of the Warlock (session[92] == 3) to switch into the original 2D renderer too:
	// CASC ships full Legacy 2D Warlock sprites (CHARS/WK/), only the kind check at image+0xb1b264
	// (sub w8, w8, #1; cmp w8, #1; b.hi) restricted switching to Classic (1) and Expansion (2).
	static const struct { uint32_t at, expected; } rotw_gate[] = {
		{0xb1b25c, 0x39417108}, /* ldrb w8, [x8, #92] */
		{0xb1b260, 0x51000508}, /* sub  w8, w8, #0x1  */
		{0xb1b264, 0x7100051f}, /* cmp  w8, #0x1      */
		{0xb1b268, 0x54000228}, /* b.hi 0xb1b2ac      */
	};
	bool match = true;
	for (size_t i = 0; i < sizeof rotw_gate / sizeof rotw_gate[0]; i++)
		if (rotw_gate[i].at + 4 > mod.hdr.text_size || *(uint32_t *)(mod.base + rotw_gate[i].at) != rotw_gate[i].expected)
			match = false;
	if (match) {
		patch_text_u32(0xb1b264, 0x7100091f, "RotW legacy renderer"); /* cmp w8, #0x2 */
		if (rt_config.trace) rt_trace("patch toggle_renderer: allow Reign of the Warlock (kind=3) in original 2D renderer");
	}
}

int main(int argc, char **argv) {
	// muOS runs PipeWire directly under /run. SSH launches lack the frontend's runtime directory.
	// Set the process-local audio path before the module can start other threads.
	if (!getenv("XDG_RUNTIME_DIR") && access("/run/pipewire-0", F_OK) == 0)
		setenv("PIPEWIRE_RUNTIME_DIR", "/run", 0);
	rt_config.etc2_textures = 0;
	// --unresolved lists the imports nothing is bound to, --unused the runtime functions the module does not
	// import. --call-entry jumps to image offset 0 with one integer argument; it is meant for self-contained test
	// modules. --run starts a game module; the arguments after it are the game's own. --survey is --run for
	// finding out which missing imports a start-up reaches: the game continues on made-up return values, so
	// nothing it does afterwards is meaningful except the list of names.
	// Before the mode: the host directories behind the game's file systems (runtime/fs.c), a directory to
	// save the game's shaders in and a file to write its graphics commands to (runtime/nvn.c, nvncmd.c),
	// --frames to leave after that many presented frames, --pad-replay to script the handheld's buttons
	// instead of reading the controller (see runtime/pad.h), and --trace to report the service calls the
	// game makes.
	const char *pad_replay = NULL, *probe_list = NULL, *gpu_trace = NULL, *gpu_trace_frames = NULL;
	unsigned long asset_cache_mb = 0;
	const char *cold_dir = NULL;
	int at = 2;
	for (; at < argc; at++) {
		const char **dir = strcmp(argv[at], "--rom") == 0	 ? &rt_config.rom_dir
						   : strcmp(argv[at], "--overlay") == 0 ? &rt_config.overlay_dir
						   : strcmp(argv[at], "--aoc") == 0 ? &rt_config.aoc_dir
						   : strcmp(argv[at], "--save") == 0 ? &rt_config.save_dir
						   : strcmp(argv[at], "--temp") == 0 ? &rt_config.temp_dir
						   : strcmp(argv[at], "--dump-shaders") == 0 ? &rt_config.shader_dump_dir
						   : strcmp(argv[at], "--dump-commands") == 0 ? &rt_config.command_dump
						   : strcmp(argv[at], "--dump-frame") == 0 ? &rt_config.frame_dump
						   : strcmp(argv[at], "--shaders") == 0 ? &rt_config.shader_dir
						   : strcmp(argv[at], "--shader-cache") == 0 ? &rt_config.shader_cache_dir
						   : strcmp(argv[at], "--gpu-trace") == 0 ? &gpu_trace
															 : NULL;
		if (dir != NULL && at + 1 < argc) *dir = argv[++at];
		else if (strcmp(argv[at], "--res") == 0 && at + 1 < argc) parse_res(argv[++at], &rt_config.res_width, &rt_config.res_height);
		else if (strcmp(argv[at], "--world-scale") == 0 && at + 1 < argc) {
			rt_config.world_scale = atoi(argv[++at]);
			if (rt_config.world_scale < 25 || rt_config.world_scale > 200)
				die("--world-scale %d: not between 25 and 200", rt_config.world_scale);
		}
		else if (strcmp(argv[at], "--offline-only") == 0) rt_config.offline_only = true;
		else if (strcmp(argv[at], "--brick") == 0) rt_config.brick_edition = true;
		else if (strcmp(argv[at], "--potion-mode") == 0 && at + 1 < argc) {
			PadPotionMode pm = PAD_POTION_AUTO;
			if (!pad_potion_mode_parse(argv[++at], &pm))
				die("--potion-mode %s: expected auto, dpad, brick-quick, brick-l1, brick-r1 or brick-fn", argv[at]);
			rt_config.potion_mode = (int)pm;
		}
		else if (strcmp(argv[at], "--frames") == 0 && at + 1 < argc) rt_config.frame_limit = strtoull(argv[++at], NULL, 10);
		else if (strcmp(argv[at], "--pad-replay") == 0 && at + 1 < argc) pad_replay = argv[++at];
		else if (strcmp(argv[at], "--probe") == 0 && at + 1 < argc) probe_list = argv[++at];
		else if (strcmp(argv[at], "--trace") == 0) rt_config.trace = true;
		else if (strcmp(argv[at], "--display") == 0) rt_config.display = true;
		else if (strcmp(argv[at], "--no-video") == 0) rt_config.no_video = true;
		else if (strcmp(argv[at], "--render-thread") == 0) rt_config.render_thread = true;
		else if (strcmp(argv[at], "--no-vsync") == 0) rt_config.no_vsync = true;
		else if (strcmp(argv[at], "--present-interval") == 0 && at + 1 < argc) {
			rt_config.present_interval = atoi(argv[++at]);
			if (rt_config.present_interval < 1 || rt_config.present_interval > 5)
				die("--present-interval %d: not between 1 and 5", rt_config.present_interval);
		}
		else if (strcmp(argv[at], "--gpu") == 0) rt_config.gpu = true;
		else if (strcmp(argv[at], "--legacy") == 0) rt_config.legacy_start = true;
		else if (strcmp(argv[at], "--etc2") == 0) rt_config.etc2_textures = 1;
		else if (strcmp(argv[at], "--no-etc2") == 0) rt_config.etc2_textures = -1;
		else if (strcmp(argv[at], "--texture-limit") == 0 && at + 1 < argc) rt_config.texture_limit = atoi(argv[++at]);
		else if (strcmp(argv[at], "--vram-budget") == 0 && at + 1 < argc) rt_config.vram_budget_mb = (size_t)strtoull(argv[++at], NULL, 10);
		else if (strcmp(argv[at], "--ring-mb") == 0 && at + 1 < argc) rt_config.ring_mb = (size_t)strtoull(argv[++at], NULL, 10);
		else if (strcmp(argv[at], "--cold-cache") == 0 && at + 1 < argc) cold_dir = argv[++at];
		else if (strcmp(argv[at], "--asset-cache") == 0 && at + 1 < argc) asset_cache_mb = strtoul(argv[++at], NULL, 10);
		else if (strcmp(argv[at], "--dump-frame-every") == 0 && at + 1 < argc) rt_config.frame_dump_every = strtoull(argv[++at], NULL, 10);
		else if (strcmp(argv[at], "--gpu-trace-frames") == 0 && at + 1 < argc) gpu_trace_frames = argv[++at];
		else break;
	}
	rt_memory_report_start();
	const char *mode = at < argc ? argv[at] : NULL;
	int mode_args = argc - at - 1;
	int list = mode != NULL && mode_args == 0 && strcmp(mode, "--unresolved") == 0;
	int unused = mode != NULL && mode_args == 0 && strcmp(mode, "--unused") == 0;
	int call = mode != NULL && mode_args == 1 && strcmp(mode, "--call-entry") == 0;
	mod.survey = mode != NULL && strcmp(mode, "--survey") == 0;
	int start = mod.survey || (mode != NULL && strcmp(mode, "--run") == 0);
	static PadReplay replay;
	const char *replay_error = pad_replay ? pad_replay_parse(pad_replay, rt_config.frame_limit, &replay) : NULL;
	if (replay_error) fprintf(stderr, "nsoload: --pad-replay %s: %s\n", pad_replay, replay_error);
	else if (pad_replay) rt_config.pad_replay = &replay;
	unsigned long long trace_first = 0, trace_last = 0;
	bool trace_error = (gpu_trace != NULL) != (gpu_trace_frames != NULL) ||
					   (gpu_trace_frames && (sscanf(gpu_trace_frames, "%llu-%llu", &trace_first, &trace_last) != 2 || trace_last < trace_first)) ||
					   (rt_config.gpu && !rt_config.shader_dir);
	if (argc < 2 || replay_error || trace_error || (mode != NULL && !list && !unused && !call && !start)) {
		fprintf(stderr,
				"usage: %s <image> [--rom <dir>] [--overlay <dir>] [--aoc <dir>] [--save <dir>] [--temp <dir>] [--dump-shaders <dir>]\n"
				"       [--dump-commands <file>] [--frames <n>] [--trace] [--display] [--no-video] [--dump-frame <file.ppm>]\n"
				"       [--pad-replay <frame>:<mask>[,<frame>:<mask>]...] [--probe <hex>[:<hits>][,...]]\n"
				"       [--dump-frame-every <n>] [--gpu --shaders <dir> [--texture-limit <texels>]] [--asset-cache <MB>] [--cold-cache <dir>] [--gpu-trace <file> --gpu-trace-frames <first>-<last>]\n"
				"       [--shader-cache <dir>] [--vram-budget <MB>] [--etc2 | --no-etc2] [--ring-mb <MB>] [--legacy]\n"
				"       [--res <W>x<H>] [--world-scale <pct>] [--offline-only] [--brick]\n"
				"       [--potion-mode <auto|dpad|brick-quick|brick-l1|brick-r1|brick-fn>]\n"
				"       [--unresolved | --unused | --call-entry <int> | --run [game arguments] |"
				" --survey [game arguments]]\n",
				argv[0]);
		fprintf(stderr,
				"--pad-replay: the handheld reports hex Npad button <mask> once decimal <frame> frames have been\n"
				"       presented, instead of reading the controller; e.g. 30:1,35:0,90:400,95:0. At most %d events,\n"
				"       frames strictly increasing and below --frames <n> (required), the last mask 0.\n",
				PAD_REPLAY_MAX);
		return 2;
	}
	if (rt_config.brick_edition) {
		if (rt_config.res_width == 0 && rt_config.res_height == 0) {
			rt_config.res_width = 1024;
			rt_config.res_height = 768;
		}
		rt_config.offline_only = true;
		rt_config.no_video = true;
		if (rt_config.etc2_textures == 0) rt_config.etc2_textures = 1;
		if (rt_config.texture_limit == 0) rt_config.texture_limit = 64;
		if (rt_config.vram_budget_mb == 0) rt_config.vram_budget_mb = 64;
		if (rt_config.ring_mb == 0) rt_config.ring_mb = 16;
		if (asset_cache_mb == 0) asset_cache_mb = 64;
		if (!rt_config.overlay_dir) {
			static char auto_overlay[1024];
			static const char *const candidates[] = {"brick-mod", "../brick-mod"};
			for (size_t i = 0; i < sizeof candidates / sizeof candidates[0]; i++) {
				char probe[1200];
				snprintf(probe, sizeof probe, "%s/mods/brick/brick.mpq/modinfo.json", candidates[i]);
				if (access(probe, R_OK) == 0) {
					rt_config.overlay_dir = candidates[i];
					break;
				}
			}
			if (!rt_config.overlay_dir && rt_config.rom_dir) {
				char probe[1200];
				snprintf(auto_overlay, sizeof auto_overlay, "%s/../brick-mod", rt_config.rom_dir);
				snprintf(probe, sizeof probe, "%s/mods/brick/brick.mpq/modinfo.json", auto_overlay);
				if (access(probe, R_OK) == 0) rt_config.overlay_dir = auto_overlay;
			}
		}
	}
	if (rt_config.potion_mode == 0) {
		const char *pm_env = getenv("D2R_POTION_MODE");
		if (pm_env && pm_env[0]) {
			PadPotionMode pm = PAD_POTION_AUTO;
			if (!pad_potion_mode_parse(pm_env, &pm))
				die("D2R_POTION_MODE=%s: expected auto, dpad, brick-quick, brick-l1, brick-r1 or brick-fn", pm_env);
			rt_config.potion_mode = (int)pm;
		}
	}
	if (rt_config.overlay_dir) setenv("D2R_OVERLAY_DIR", rt_config.overlay_dir, 1);
	if (rt_config.shader_cache_dir) setenv("D2R_SHADER_CACHE", rt_config.shader_cache_dir, 1);
	if (rt_config.vram_budget_mb) {
		char buf[32];
		snprintf(buf, sizeof buf, "%zu", rt_config.vram_budget_mb);
		setenv("D2R_VRAM_BUDGET_MB", buf, 1);
	}
	if (rt_config.etc2_textures != 0) setenv("D2R_ETC2", rt_config.etc2_textures > 0 ? "1" : "0", 1);
	if (rt_config.ring_mb) {
		char buf[32];
		snprintf(buf, sizeof buf, "%zu", rt_config.ring_mb);
		setenv("D2R_RING_MB", buf, 1);
	}
	if (gpu_trace) gputrace_start(gpu_trace, trace_first, trace_last);
	load(argv[1]);
	if (asset_cache_mb) tune_asset_cache(asset_cache_mb);
	if (start) soften_asset_cache();
	if (start && rt_config.res_width > 0 && rt_config.res_height > 0) patch_resolution(rt_config.res_width, rt_config.res_height);
	if (start) allow_offline_play();
	if (start) keep_stalled_game();
	if (start && rt_config.offline_only) disable_telemetry();
	if (start) find_renderer_toggle();
	if (start) index_texture_users();
	if (start) skip_unshown_passes();
	if (start) skip_unseen_poses();
	if (start) skip_unseen_3d_prep();
	if (cold_dir) rt_cold_start(cold_dir);
	if (start) rt_malloc_frugal();
	for (const char *p = probe_list; p != NULL && *p != '\0';) {
		char *end;
		unsigned long offset = strtoul(p, &end, 16), hits = 1;
		bool valid = end != p;
		if (valid && *end == ':') {
			const char *count = end + 1;
			hits = strtoul(count, &end, 10);
			valid = end != count && hits >= 1 && hits <= 100000;
		}
		if (!valid || (*end != ',' && *end != '\0') || (offset & 3) || offset + 8 > mod.hdr.text_size || probe_count == PROBES_MAX)
			die("--probe %s: not a list of at most %d <hex text offset>[:<hits>]", probe_list, PROBES_MAX);
		uint32_t *insn = (uint32_t *)(mod.base + offset);
		uintptr_t page = (uintptr_t)insn & ~(uintptr_t)(PAGE - 1);
		if (mprotect((void *)page, 2 * PAGE, PROT_READ | PROT_WRITE | PROT_EXEC) != 0) die("--probe: cannot write the text segment");
		probes[probe_count].at = insn;
		probes[probe_count].original = insn[0];
		probes[probe_count].next_original = insn[1];
		atomic_store(&probes[probe_count].hits_left, (int)hits);
		probe_count++;
		poke(insn, PROBE_INSN);
		p = *end == ',' ? end + 1 : end;
	}
	const ImageHeader *h = &mod.hdr;
	printf("MAP base=%p span=0x%zx text=0x%x rodata=0x%x data=0x%x bss=0x%x\n", (void *)mod.base, mod.span, h->text_size, h->ro_size,
		   h->data_size, h->bss_size);
	printf("RELOC relative=%u symbolic=%u\n", mod.n_relative, mod.n_symbolic);
	printf("IMPORTS self=%u host=%u cxx=%u weak_null=%u unresolved=%u\n", mod.counts[SYM_SELF], mod.counts[SYM_HOST],
		   mod.counts[SYM_CXX], mod.counts[SYM_WEAK_NULL], mod.counts[SYM_UNRESOLVED]);
	for (uint32_t i = 0; list && i < h->dynsym_count; i++)
		if (mod.sym_state[i] == SYM_UNRESOLVED) printf("UNRESOLVED %s\n", mod.strtab + mod.symtab[i].st_name);
	// Runtime functions the module does not import. For the game this list should hold nothing with an SDK
	// name: an entry there is a mistyped name, bound to nothing.
	for (size_t t = 0; unused && t < sizeof import_tables / sizeof import_tables[0]; t++)
		for (size_t i = 0; i < import_tables[t]->count; i++) {
			uint32_t s = 0;
			const char *name = import_tables[t]->entries[i].name;
			while (s < h->dynsym_count && (mod.sym_state[s] != SYM_HOST || strcmp(mod.strtab + mod.symtab[s].st_name, name)))
				s++;
			if (s == h->dynsym_count) printf("UNUSED %s\n", name);
		}
	fflush(stdout);
	if (call) {
		rt_init(mod.span, 1, argv + 1);
		int (*entry)(int) = (int (*)(int))(uintptr_t)mod.base;
		printf("ENTRY_RETURN=%d\n", entry(atoi(argv[at + 1])));
	}
	if (start) {
		if (rt_config.brick_edition || rt_config.offline_only) seed_brick_settings();
		// The game's argv[0] is the image path, followed by everything after --run.
		int game_argc = argc - at;
		bool has_mod_arg = false;
		for (int i = at + 1; i < argc; i++)
			if (strcmp(argv[i], "-mod") == 0) has_mod_arg = true;
		bool add_brick_mod = rt_config.brick_edition && !has_mod_arg && has_brick_mod();
		char **game_argv = calloc((size_t)(game_argc + (add_brick_mod ? 2 : 0) + 1), sizeof *game_argv);
		if (!game_argv) die("out of memory");
		game_argv[0] = argv[1];
		for (int i = 1; i < game_argc; i++) game_argv[i] = argv[at + i];
		if (add_brick_mod) {
			game_argv[game_argc++] = "-mod";
			game_argv[game_argc++] = "brick";
		}
		rt_init(mod.span, game_argc, game_argv);
		run();
		free(game_argv);
	}
	return 0;
}
