// Native replacements for the Nintendo SDK functions a game module imports. The loader binds a module's
// imports against the tables declared here; anything absent from them stays unresolved and stops the process
// with the symbol name on first use.
#ifndef RUNTIME_RT_H
#define RUNTIME_RT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct {
	const char *name; // symbol name exactly as the module imports it (Itanium-mangled for C++)
	void *addr;
} RtImport;

typedef struct {
	const RtImport *entries;
	size_t count;
} RtImportTable;

extern const RtImportTable rt_os_imports;	// nn::os threads, locks, events and ticks, the nnos* C wrappers
extern const RtImportTable rt_mem_imports;	// nn::os memory heap, nn::mem::StandardAllocator, nn::lmem
extern const RtImportTable rt_libc_imports; // C library functions served by the host, nn::diag, nnResult*
extern const RtImportTable rt_fs_imports;	// nn::fs on host directories, C library functions that take a path
extern const RtImportTable rt_device_imports;	// nn::vi, nv, nn::hid, nn::swkbd
extern const RtImportTable rt_nvn_imports;	// nvnBootstrapLoader: the renderer's functions, looked up by name
extern const RtImportTable rt_service_imports; // nn::oe, nn::time, nn::nifm, nn::socket, nn::aoc, nn::friends
extern const RtImportTable rt_wake_imports; // local event descriptors and select
extern const RtImportTable rt_audio_imports; // PCM output through SDL2
extern const RtImportTable rt_opus_imports; // Opus streaming through libopus
extern const RtImportTable rt_movie_imports; // media allocator and buffer ranges

// Set by the loader before rt_init. A directory left NULL stops the process when the game mounts it.
typedef struct {
	const char *rom_dir;  // extracted RomFS, mounted read-only
	const char *save_dir; // save data; created when missing
	const char *temp_dir; // temporary storage; created when missing
	bool trace;			  // report service calls through rt_trace
	bool display; // use the native SDL video backend at present time
	bool no_video; // report optional movies as unsupported
	const char *frame_dump; // PPM snapshot of the last RGBA frame at --frames
	uint64_t frame_dump_every; // also snapshot every this many frames, as <frame_dump>.<frame>.ppm; 0: only the last
	bool gpu;				// draw with the OpenGL ES renderer (gpu.c) instead of the software UI path
	bool render_thread;		// --render-thread: the renderer draws on a thread of its own (nvncmd.c)
	bool no_vsync;			// --no-vsync: a picture is shown when it is done, without waiting for the panel's refresh
	int present_interval;	// --present-interval <n>: a picture every n panel refreshes whatever the game asks for (it asks for 2); 0: as asked
	const char *shader_dir; // translated shaders for the renderer
	int texture_limit;		// the renderer leaves out the levels of textures that are longer than this; 0: none
	const char *shader_dump_dir; // existing directory to save every shader the game loads into, or NULL
	const char *command_dump;	 // file to write every submitted graphics command to, as text, or NULL
	uint64_t frame_limit;		 // leave (exit status 0) after presenting this many frames; 0 for no limit
	// --pad-replay: scripted handheld buttons by presented frame instead of the controller; NULL to use evdev.
	const struct PadReplay *pad_replay;
	// The game's own switch between its remastered renderer and the original 2D one, found by the loader
	// (NULL when this build has none at the known place). Takes no arguments; called on the game's thread.
	void (*toggle_renderer)(void);
	// What that switch works on, for --legacy and the trace: the game being played (NULL outside one) and
	// the blend between the renderers (current, from, to: 1 remastered, 0 original).
	void *const *game_session;
	const float *renderer_blend;
	bool legacy_start; // --legacy: switch to the original renderer whenever a game is entered
	const char *shader_cache_dir; // --shader-cache: directory for GLES program binary cache, or NULL
	size_t vram_budget_mb;        // --vram-budget: GL texture VRAM budget in MiB; 0: unlimited
	int etc2_textures;            // --etc2 / --no-etc2: -1 auto, 0 disabled, 1 enabled
	size_t ring_mb;               // --ring-mb: GPU upload ring size in MiB; 0: default
	const char *overlay_dir;      // --overlay: read-only overlay directory checked before rom_dir
	const char *aoc_dir;          // --aoc: unpacked Add-On Content (.cnmt) directory, or NULL
	int res_width, res_height;    // --res <W>x<H>: native resolution override; 0: stock (1600x900)
	int world_scale;              // --world-scale <pct>: Resolution Scale for Settings.json seeder; 0: default (60)
	bool offline_only;            // --offline-only: disable telemetry and suppress network retries
	bool brick_edition;           // --brick: Trimui Brick Edition preset
	int potion_mode;              // --potion-mode: 0=auto (Brick: brick-quick, RG34XXSP: dpad), see PadPotionMode
	// For functions the game looks up by name while it runs: an address that, when called, stops the process
	// naming `name` (the same way calling an unresolved import does).
	void *(*missing_function)(const char *name);
} RtConfig;
extern RtConfig rt_config;
// A debugging aid (libc.c): prints the mappings with at least `least_kb` resident as MEMORY lines.
void rt_memory_report(const char *why, size_t least_kb);
void rt_memory_report_start(void);
void rt_large_report(const char *why);
// Cold blocks (mem.c): large blocks whose contents have stopped changing are mapped from files in a directory.
void rt_cold_start(const char *dir);
// Makes the C library give freed memory back to the machine (runtime/mem.c); once, before the game starts.
void rt_malloc_frugal(void);
bool rt_cold_fault(uintptr_t addr, size_t size);

// Sets up the calling thread as the game's main thread. `program_size` is the mapped size of the module;
// argc/argv are what nn::os::GetHostArgc/GetHostArgv report.
void rt_init(size_t program_size, int argc, char **argv);

// Reports a condition the runtime cannot continue from and aborts.
_Noreturn void rt_die(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

// Prints one "TRACE ..." line. Callers test rt_config.trace first, so a disabled trace costs one load.
bool rt_legacy_pending(void); // device.c: --legacy has yet to switch the game just entered to the original renderer
void rt_trace(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

// Shared between runtime files.
uint32_t *rt_socket_error(void);
size_t rt_program_size(void);
void rt_thread_stats(size_t *stack_total, int *thread_count);
// Sends `sig` to every running game thread (the loader's stack report), and the calling game thread's name.
void rt_signal_threads(int sig);
const char *rt_thread_name(void);
// nn::os::InitializeMutex on 32 bytes of storage, for SDK objects that embed a mutex.
void rt_initialize_mutex(void *mutex, bool recursive);
// Makes 48 bytes of nn::os::SystemEvent storage an unsignaled event.
void rt_initialize_system_event(void *system_event, bool auto_clear);
void rt_signal_system_event(void *system_event);
void rt_signal_event(void *event);
bool rt_movie_present(void);
// Publishes the number of frames presented so far; the input replay and pad trace read it.
void rt_pad_present(uint64_t frames);

// Zero-cost-when-off D2R_LOAD_PROFILE=1 filesystem counters (runtime/fs.c).
void rt_fs_profile_snapshot(uint64_t *opens, uint64_t *open_us, uint64_t *reads, uint64_t *read_bytes,
							uint64_t *read_us, uint64_t *data_reads, uint64_t *data_bytes, uint64_t *data_us);
void rt_fs_note_frame(uint64_t frame);

// nn::Result value of nn::os::ResultOutOfMemory (module 3, description 8).
#define RT_RESULT_OUT_OF_MEMORY ((8u << 9) | 3u)

#endif
