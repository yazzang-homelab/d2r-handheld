// The console's own devices: nn::vi (display), nv (graphics driver set-up), nn::hid (controls), nn::swkbd
// (software keyboard).
#define _GNU_SOURCE
#include "rt.h"
#include "pad.h"
#include <fcntl.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

// --- nn::vi ---
// The game opens the default display, creates one layer on it and takes the layer's native window, which
// it then gives to the renderer. All three are opaque to it; the renderer replacement is what turns the
// native window into something on screen.

static struct {
	char display, layer, native_window; // distinct addresses to hand out
} vi;

static void vi_initialize(void) {}

static uint32_t open_default_display(void **display) {
	*display = &vi.display;
	return 0;
}

static uint32_t create_layer(void **layer, void *display) {
	if (display != &vi.display) rt_die("nn::vi::CreateLayer on a display that was not opened");
	*layer = &vi.layer;
	return 0;
}

static uint32_t get_native_window(void **window, void *layer) {
	if (layer != &vi.layer) rt_die("nn::vi::GetNativeWindow on a layer that was not created");
	*window = &vi.native_window;
	return 0;
}

// --- nv ---
// Process-wide set-up of the console's graphics driver: the allocator it should use and a block of memory
// for its own bookkeeping. That driver does not exist here, so its allocator is never called and the block
// is never touched (it stays uncommitted address space).

static void set_graphics_allocator(void *allocate, void *release, void *reallocate, void *user) {
	(void)allocate, (void)release, (void)reallocate, (void)user;
}

static void initialize_graphics(void *memory, size_t size) {
	(void)memory, (void)size;
}

// --- nn::hid ---

// The device has no touch screen, so there is nothing to start.
static void initialize_touch_screen(void) {}

static int touch_states(void *states, int capacity) {
	(void)states, (void)capacity;
	return 0;
}

typedef struct {
	bool present;
	int code, min, max, flat;
} PadAxis;

enum { HANDHELD_ID = 32, HANDHELD_STYLE = 2, HANDHELD_DISABLED = 2 };
static struct {
	pthread_mutex_t lock;
	int fd, activation;
	bool supported;
	bool deeplay;
	PadPotionMode potion_mode;
	PadAxis ax_lx, ax_ly, ax_rx, ax_ry, ax_hx, ax_hy;
	uint32_t styles;
	uint64_t number;
	bool sampled; // a sample has been reported; `last` holds its buttons
	uint64_t last;
	bool toggle_held; // PAD_TOGGLE_RENDERER was in the previous sample
	void *_Atomic session; // the game that --legacy has dealt with
} pad = {.lock = PTHREAD_MUTEX_INITIALIZER, .fd = -1};

// Frames presented so far, published by the renderer.
static _Atomic uint64_t presented;

void rt_pad_present(uint64_t frames) {
	atomic_store_explicit(&presented, frames, memory_order_release);
}

static void probe_axis(int fd, const uint8_t *absbits, int code, PadAxis *out) {
	*out = (PadAxis){.code = code};
	if (!(absbits[code / 8] & (1u << (code % 8)))) return;
	struct input_absinfo info;
	if (ioctl(fd, EVIOCGABS(code), &info) < 0) return;
	out->present = true;
	out->min = info.minimum;
	out->max = info.maximum;
	out->flat = info.flat;
}

// Only open the dedicated controller. Do not grab it: muOS still handles the system hotkeys.
static int open_pad(void) {
	for (int i = 0; i < 32; i++) {
		char path[80], name[80];
		snprintf(path, sizeof path, "/sys/class/input/event%d/device/name", i);
		FILE *f = fopen(path, "re");
		if (!f) continue;
		bool match = fgets(name, sizeof name, f) && strcmp(name, "muOS-Keys\n") == 0;
		fclose(f);
		if (!match) continue;
		snprintf(path, sizeof path, "/dev/input/event%d", i);
		int fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
		if (fd < 0) continue;
		if (ioctl(fd, EVIOCGNAME(sizeof name), name) >= 0 && strcmp(name, "muOS-Keys") == 0) {
			struct input_id id = {0};
			uint8_t absbits[(ABS_CNT + 7) / 8] = {0};
			(void)ioctl(fd, EVIOCGID, &id);
			(void)ioctl(fd, EVIOCGBIT(EV_ABS, sizeof absbits), absbits);
			bool has_x = (absbits[ABS_X / 8] & (1u << (ABS_X % 8))) != 0;
			bool has_y = (absbits[ABS_Y / 8] & (1u << (ABS_Y % 8))) != 0;
			bool has_z = (absbits[ABS_Z / 8] & (1u << (ABS_Z % 8))) != 0;
			pad.deeplay = (id.bustype == 0x19 && id.vendor == 1 && id.product == 1) || (!has_x && has_y && has_z);
			if (pad.deeplay) {
				probe_axis(fd, absbits, ABS_Y, &pad.ax_lx);
				probe_axis(fd, absbits, ABS_Z, &pad.ax_ly);
				probe_axis(fd, absbits, ABS_RY, &pad.ax_rx);
				probe_axis(fd, absbits, ABS_RZ, &pad.ax_ry);
				probe_axis(fd, absbits, ABS_HAT0X, &pad.ax_hx);
				probe_axis(fd, absbits, ABS_HAT0Y, &pad.ax_hy);
			}
			pad.potion_mode = rt_config.potion_mode
				? (PadPotionMode)rt_config.potion_mode
				: (pad.deeplay ? PAD_POTION_DPAD : PAD_POTION_BRICK_QUICK);
			if (rt_config.trace)
				rt_trace("hid controller=%s profile=%s potion=%s id=%04x:%04x:%04x", path,
						 pad.deeplay ? "rg34-deeplay" : "brick", pad_potion_mode_name(pad.potion_mode),
						 id.bustype, id.vendor, id.product);
			return fd;
		}
		close(fd);
	}
	return -1;
}

// With --pad-replay the handheld is always connected and the controller is never opened, so scripted
// input cannot mix with (or leak into) the device's own.
static bool connected(void) {
	return rt_config.pad_replay != NULL || pad.fd >= 0;
}

static void initialize_npad(void) {
	pthread_mutex_lock(&pad.lock);
	if (rt_config.pad_replay == NULL && pad.fd < 0) pad.fd = open_pad();
	if (rt_config.trace)
		rt_trace("hid InitializeNpad connected=%d source=%s", connected(), rt_config.pad_replay ? "replay" : "evdev");
	pthread_mutex_unlock(&pad.lock);
}

static void set_styles(uint32_t styles) {
	pthread_mutex_lock(&pad.lock);
	pad.styles = styles;
	pthread_mutex_unlock(&pad.lock);
}

static void set_ids(const uint32_t *ids, size_t count) {
	bool supported = false;
	for (size_t i = 0; i < count; i++) supported |= ids[i] == HANDHELD_ID;
	pthread_mutex_lock(&pad.lock);
	pad.supported = supported;
	if (rt_config.trace) rt_trace("hid handheld requested=%d styles=%u", supported, pad.styles);
	pthread_mutex_unlock(&pad.lock);
}

static void set_activation(int mode) {
	pthread_mutex_lock(&pad.lock);
	pad.activation = mode;
	pthread_mutex_unlock(&pad.lock);
}

static bool active(uint32_t id) {
	return id == HANDHELD_ID && connected() && pad.supported && (pad.styles & HANDHELD_STYLE) &&
		   pad.activation != HANDHELD_DISABLED;
}

static uint32_t get_style(const uint32_t *id) {
	pthread_mutex_lock(&pad.lock);
	uint32_t style = active(*id) ? HANDHELD_STYLE : 0;
	pthread_mutex_unlock(&pad.lock);
	return style;
}

static bool axis(int code, int *out) {
	struct input_absinfo info;
	if (ioctl(pad.fd, EVIOCGABS(code), &info) < 0) return false;
	*out = info.value;
	return true;
}

// Reports the first sample and every change of buttons, with the frame it was taken at.
static void trace_sample(const PadState *state, uint64_t frames) {
	if (pad.sampled && pad.last == state->buttons) return;
	pad.sampled = true;
	pad.last = state->buttons;
	rt_trace("hid pad frame=%llu source=%s buttons=0x%llx",
			 (unsigned long long)frames,
			 rt_config.pad_replay ? "replay" : "evdev", (unsigned long long)state->buttons);
}

// --legacy, and a game has been entered that has not been switched to the original renderer yet: the switch
// is about to be asked for, or the game has not taken it so far. What the remastered renderer would draw until
// then is thrown away by the switch, so the loader does not let it draw (skip_unshown_passes).
bool rt_legacy_pending(void) {
	if (!rt_config.legacy_start || !rt_config.toggle_renderer) return false;
	void *session = *rt_config.game_session;
	return session && session != atomic_load(&pad.session);
}

// The game's renderer switch, asked for by the pad or by --legacy on entering a game. The game polls the
// pad on the thread that handles its input, which is where it calls the switch itself.
static void renderer_switch(PadState *state) {
	bool asked = (state->buttons & PAD_TOGGLE_RENDERER) != 0, pressed = asked && !pad.toggle_held;
	pad.toggle_held = asked;
	state->buttons &= ~PAD_TOGGLE_RENDERER;
	if (!rt_config.toggle_renderer) return;
	void *session = *rt_config.game_session;
	// How much of the remastered picture shows, where a switch started from and where it is going: 1 is the
	// remastered renderer, 0 the original one.
	const float *blend = rt_config.renderer_blend;
	// A game has been entered: the original renderer once, when nothing is blending and the remastered one
	// shows. The game refuses while the loading door is up, so keep asking until a switch has started.
	bool entered = rt_config.legacy_start && session && session != atomic_load(&pad.session) && blend[0] >= 1 && blend[1] == blend[2];
	if (!session) atomic_store(&pad.session, NULL);
	if (entered) {
		uint8_t kind = ((const uint8_t *)session)[92];
		if (kind < 1 || kind > 3) {
			atomic_store(&pad.session, session);
			entered = false;
		}
	}
	if (!pressed && !entered) return;
	float before[3] = {blend[0], blend[1], blend[2]};
	rt_config.toggle_renderer();
	bool taken = blend[1] != before[1] || blend[2] != before[2];
	if (entered && taken) {
		// No blend from a remastered picture that was never drawn (rt_legacy_pending): the switch is over at
		// once, as the game leaves it when its blend has run out.
		float *now = (float *)(uintptr_t)blend;
		now[0] = now[1] = now[2];
		atomic_store(&pad.session, session);
	}
	if (rt_config.trace && (pressed || taken))
		rt_trace("hid renderer switch %s session=%d kind=%d blend=%g from=%g to=%g then from=%g to=%g", pressed ? "pad" : "entered", session != NULL,
				 session ? ((const uint8_t *)session)[92] : -1, (double)before[0], (double)before[1], (double)before[2], (double)blend[1], (double)blend[2]);
}

// Query current state rather than consuming input events. A button held at launch is visible and
// dropping queued events during a long load cannot leave a button stuck.
static void handheld_state(PadState *state, const uint32_t *id) {
	pthread_mutex_lock(&pad.lock);
	*state = (PadState){0};
	if (active(*id) && rt_config.pad_replay != NULL) {
		uint64_t frames = atomic_load_explicit(&presented, memory_order_acquire);
		*state = (PadState){.sampling_number = ++pad.number, .attributes = 3, // connected, wired
							.buttons = pad_replay_buttons(rt_config.pad_replay, frames)};
		if (rt_config.trace) trace_sample(state, frames);
	} else if (active(*id)) {
		if (pad.deeplay) {
			DeeplayInput input = {0};
			bool ok = ioctl(pad.fd, EVIOCGKEY(sizeof input.pressed), input.pressed) >= 0;
			int v = 0;
			if (ok && pad.ax_lx.present) { ok = axis(pad.ax_lx.code, &v); input.lx = pad_norm_axis(v, pad.ax_lx.min, pad.ax_lx.max, pad.ax_lx.flat); }
			if (ok && pad.ax_ly.present) { ok = axis(pad.ax_ly.code, &v); input.ly = -pad_norm_axis(v, pad.ax_ly.min, pad.ax_ly.max, pad.ax_ly.flat); }
			if (ok && pad.ax_rx.present) { ok = axis(pad.ax_rx.code, &v); input.rx = pad_norm_axis(v, pad.ax_rx.min, pad.ax_rx.max, pad.ax_rx.flat); }
			if (ok && pad.ax_ry.present) { ok = axis(pad.ax_ry.code, &v); input.ry = -pad_norm_axis(v, pad.ax_ry.min, pad.ax_ry.max, pad.ax_ry.flat); }
			if (ok && pad.ax_hx.present) ok = axis(pad.ax_hx.code, &input.hat_x);
			if (ok && pad.ax_hy.present) ok = axis(pad.ax_hy.code, &input.hat_y);
			if (ok) {
				*state = deeplay_sample(&input, ++pad.number);
				if (rt_config.trace) trace_sample(state, atomic_load_explicit(&presented, memory_order_acquire));
			} else {
				close(pad.fd);
				pad.fd = -1;
				if (rt_config.trace) rt_trace("hid controller disconnected");
			}
		} else {
			BrickInput input;
			if (ioctl(pad.fd, EVIOCGKEY(sizeof input.pressed), input.pressed) >= 0 &&
				axis(ABS_X, &input.x) && axis(ABS_Y, &input.y) && axis(ABS_HAT0X, &input.hat_x) && axis(ABS_HAT0Y, &input.hat_y)) {
				*state = brick_sample_mode(&input, ++pad.number, pad.potion_mode);
				if (rt_config.trace) trace_sample(state, atomic_load_explicit(&presented, memory_order_acquire));
			} else {
				close(pad.fd);
				pad.fd = -1;
				if (rt_config.trace) rt_trace("hid controller disconnected");
			}
		}
	}
	pthread_mutex_unlock(&pad.lock);
	renderer_switch(state);
}

// No external pad or haptics backend is registered.
static void full_state(PadState *state, const uint32_t *id) {
	(void)id;
	*state = (PadState){0};
}

static int vibration_handles(void *out, int count, const uint32_t *id, uint32_t style) {
	(void)out, (void)count, (void)id, (void)style;
	return 0;
}

static bool vibration_permitted(void) {
	return false;
}

// --- nn::swkbd ---

// The SDK fills in the defaults of the chosen preset. The configuration is read by the keyboard applet
// only, never by the game, so until this runtime has a keyboard of its own it is just cleared.
enum { KEYBOARD_CONFIG_SIZE = 0x4d0 };

static void make_preset(void *keyboard_config, int preset) {
	(void)preset;
	memset(keyboard_config, 0, KEYBOARD_CONFIG_SIZE);
}

// The keyboard applet itself. The game asks for UTF-8 text (it measures the result with strlen) and accepts
// any non-empty answer, so the text is the one it suggested, else D2R_CHARACTER_NAME, else "Player": a
// character name it takes (letters only, 2 to 15 of them). A handheld without a keyboard answers at once.
enum { KEYBOARD_WORK_SIZE = 0xd000, KEYBOARD_STRING_SIZE = 0x7d4 };
static char keyboard_initial[64];

static size_t keyboard_work_size(bool ime) {
	(void)ime;
	return KEYBOARD_WORK_SIZE;
}

static size_t keyboard_string_size(void) {
	return KEYBOARD_STRING_SIZE;
}

static void keyboard_set_initial_utf8(void *arg, const char *text) {
	(void)arg;
	snprintf(keyboard_initial, sizeof keyboard_initial, "%s", text ? text : "");
}

typedef struct {
	char *text;
	size_t size;
} KeyboardString;

static uint32_t keyboard_show(KeyboardString *out, const void *arg) {
	(void)arg;
	const char *name = keyboard_initial[0] ? keyboard_initial : getenv("D2R_CHARACTER_NAME");
	if (!name || !name[0]) name = "Player";
	if (!out || !out->text || out->size < 2) return 0x29f; // cancelled
	snprintf(out->text, out->size, "%s", name);
	if (rt_config.trace) rt_trace("swkbd ShowKeyboard -> %s", out->text);
	return 0;
}

#define F(name, function) {name, (void *)(uintptr_t)(function)}
static const RtImport device_entries[] = {
	F("_ZN2nn2vi10InitializeEv", vi_initialize),
	F("_ZN2nn2vi18OpenDefaultDisplayEPPNS0_7DisplayE", open_default_display),
	F("_ZN2nn2vi11CreateLayerEPPNS0_5LayerEPNS0_7DisplayE", create_layer),
	F("_ZN2nn2vi15GetNativeWindowEPPvPNS0_5LayerE", get_native_window),
	F("_ZN2nv20SetGraphicsAllocatorEPFPvmmS0_EPFvS0_S0_EPFS0_S0_mS0_ES0_", set_graphics_allocator),
	F("_ZN2nv28SetGraphicsDevtoolsAllocatorEPFPvmmS0_EPFvS0_S0_EPFS0_S0_mS0_ES0_", set_graphics_allocator),
	F("_ZN2nv18InitializeGraphicsEPvm", initialize_graphics),
	F("_ZN2nn3hid21InitializeTouchScreenEv", initialize_touch_screen),
	F("_ZN2nn3hid20GetTouchScreenStatesILm16EEEiPNS0_16TouchScreenStateIXT_EEEi", touch_states),
	F("_ZN2nn3hid14InitializeNpadEv", initialize_npad),
	F("_ZN2nn3hid24SetSupportedNpadStyleSetENS_4util10BitFlagSetILi32ENS0_12NpadStyleTagEEE", set_styles),
	F("_ZN2nn3hid22SetSupportedNpadIdTypeEPKjm", set_ids),
	F("_ZN2nn3hid29SetNpadHandheldActivationModeENS0_26NpadHandheldActivationModeE", set_activation),
	F("_ZN2nn3hid15GetNpadStyleSetERKj", get_style),
	F("_ZN2nn3hid12GetNpadStateEPNS0_17NpadHandheldStateERKj", handheld_state),
	F("_ZN2nn3hid12GetNpadStateEPNS0_16NpadFullKeyStateERKj", full_state),
	F("_ZN2nn3hid25GetVibrationDeviceHandlesEPNS0_21VibrationDeviceHandleEiRKjNS_4util10BitFlagSetILi32ENS0_12NpadStyleTagEEE", vibration_handles),
	F("_ZN2nn3hid20IsVibrationPermittedEv", vibration_permitted),
	F("_ZN2nn5swkbd10MakePresetEPNS0_14KeyboardConfigENS0_6PresetE", make_preset),
	F("_ZN2nn5swkbd25GetRequiredWorkBufferSizeEb", keyboard_work_size),
	F("_ZN2nn5swkbd27GetRequiredStringBufferSizeEv", keyboard_string_size),
	F("_ZN2nn5swkbd18SetInitialTextUtf8EPNS0_15ShowKeyboardArgEPKc", keyboard_set_initial_utf8),
	F("_ZN2nn5swkbd12ShowKeyboardEPNS0_6StringERKNS0_15ShowKeyboardArgE", keyboard_show),
};
const RtImportTable rt_device_imports = {device_entries, sizeof device_entries / sizeof device_entries[0]};
