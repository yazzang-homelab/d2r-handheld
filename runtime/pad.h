// Brick evdev snapshot -> one Npad sample. Linux button numbers are not the printed face labels.
#ifndef RUNTIME_PAD_H
#define RUNTIME_PAD_H
#include <linux/input.h>
#include <stdint.h>
#include <stddef.h>
#include <string.h>

typedef struct {
	uint64_t sampling_number, buttons;
	int32_t lx, ly, rx, ry;
	uint32_t attributes, reserved;
} PadState;
_Static_assert(sizeof(PadState) == 40 && offsetof(PadState, attributes) == 32, "NpadState layout");

// Not an Npad button: asks the runtime for the game's renderer switch (rt_config.toggle_renderer) when it
// goes down. A replay names it like a button; the controller gives it for both stick buttons, or both of the
// auxiliary buttons, held together. The game never sees it.
#define PAD_TOGGLE_RENDERER (UINT64_C(1) << 62)

typedef struct {
	uint8_t pressed[(KEY_CNT + 7) / 8];
	int x, y, hat_x, hat_y;
} BrickInput;

static inline int held(const BrickInput *input, int code) {
	return (input->pressed[code / 8] >> (code % 8)) & 1;
}

static inline uint32_t directions(int x, int y) {
	return (x < -16383) | ((y > 16383) << 1) | ((x > 16383) << 2) | ((y < -16383) << 3);
}

typedef enum {
	PAD_POTION_AUTO = 0,        // auto per device: Brick -> BRICK_QUICK, RG34XXSP/deeplay -> DPAD
	PAD_POTION_DPAD = 1,        // native independent D-pad = belt slots 1-4 (RG34XXSP default)
	PAD_POTION_BRICK_QUICK = 2, // Brick default: L1+Y/X/B/A = Belt 1/2/3/4 (←/↑/↓/→) while moving; F1=Slot 1, F2=Slot 2 while moving; F1+F2 = renderer toggle
	PAD_POTION_BRICK_L1 = 3,    // L1+Y/X/B/A (while moving) or L1+D-pad = Slots 1-4; F1+D-pad = Slots 1-4; F2+D-pad = Right Stick
	PAD_POTION_BRICK_R1 = 4,    // R1+Y/X/B/A = Slots 1-4 while moving; F1 = Slot 1, F2 = Slot 2 while moving
	PAD_POTION_BRICK_FN = 5,    // classic Brick: F1+D-pad = Slots 1-4, F2+D-pad = Right Stick
} PadPotionMode;

static inline const char *pad_potion_mode_name(PadPotionMode mode) {
	switch (mode) {
	case PAD_POTION_DPAD: return "dpad";
	case PAD_POTION_BRICK_QUICK: return "brick-quick";
	case PAD_POTION_BRICK_L1: return "brick-l1";
	case PAD_POTION_BRICK_R1: return "brick-r1";
	case PAD_POTION_BRICK_FN: return "brick-fn";
	default: return "auto";
	}
}

static inline int pad_potion_mode_parse(const char *s, PadPotionMode *out) {
	if (!s || !s[0]) return 0;
	if (strcmp(s, "auto") == 0) *out = PAD_POTION_AUTO;
	else if (strcmp(s, "dpad") == 0) *out = PAD_POTION_DPAD;
	else if (strcmp(s, "brick-quick") == 0) *out = PAD_POTION_BRICK_QUICK;
	else if (strcmp(s, "brick-l1") == 0) *out = PAD_POTION_BRICK_L1;
	else if (strcmp(s, "brick-r1") == 0) *out = PAD_POTION_BRICK_R1;
	else if (strcmp(s, "brick-fn") == 0) *out = PAD_POTION_BRICK_FN;
	else return 0;
	return 1;
}

static inline uint64_t brick_face_to_belt(uint64_t face_bits) {
	// Match Switch D2R Belt HUD icons: Slot1=Left(12), Slot2=Up(13), Slot3=Down(15), Slot4=Right(14).
	uint64_t belt = 0;
	if (face_bits & (UINT64_C(1) << 3)) belt |= UINT64_C(1) << 12; // Y (Left)   -> Slot 1 (←)
	if (face_bits & (UINT64_C(1) << 2)) belt |= UINT64_C(1) << 13; // X (Top)    -> Slot 2 (↑)
	if (face_bits & (UINT64_C(1) << 1)) belt |= UINT64_C(1) << 15; // B (Bottom) -> Slot 3 (↓)
	if (face_bits & (UINT64_C(1) << 0)) belt |= UINT64_C(1) << 14; // A (Right)  -> Slot 4 (→)
	return belt;
}

static inline PadState brick_sample_mode(const BrickInput *input, uint64_t number, PadPotionMode mode) {
	static const int codes[] = {BTN_EAST, BTN_SOUTH, BTN_NORTH, BTN_WEST, BTN_THUMBL, BTN_THUMBR,
								BTN_TL, BTN_TR, BTN_TL2, BTN_TR2, BTN_START, BTN_SELECT};
	PadState sample = {.sampling_number = number, .attributes = 3}; // connected, wired
	for (size_t i = 0; i < sizeof codes / sizeof codes[0]; i++)
		sample.buttons |= (uint64_t)held(input, codes[i]) << i;

	// muOS reports the d-pad on HAT0 or X/Y.
	int x = input->hat_x ? input->hat_x * 32767 : input->x;
	int y = input->hat_y ? -input->hat_y * 32767 : -input->y;
	uint32_t dir = directions(x, y);
	if ((held(input, BTN_0) && held(input, BTN_1)) || (held(input, BTN_THUMBL) && held(input, BTN_THUMBR))) {
		// Neither the stick buttons nor a direction reach the game while the switch is asked for.
		sample.buttons = (sample.buttons & ~(uint64_t)0x30) | PAD_TOGGLE_RENDERER;
		return sample;
	}
	if (mode == PAD_POTION_AUTO || mode == PAD_POTION_DPAD) mode = PAD_POTION_BRICK_QUICK;

	if (mode == PAD_POTION_BRICK_FN) {
		if (held(input, BTN_0)) {
			sample.buttons |= (uint64_t)dir << 12;
			return sample;
		}
		if (x * (int64_t)x + y * (int64_t)y > 32767LL * 32767) {
			double scale = 32767.0 / __builtin_sqrt((double)x * x + (double)y * y);
			x = (int)(x * scale);
			y = (int)(y * scale);
		}
		if (held(input, BTN_1)) {
			sample.rx = x;
			sample.ry = y;
			sample.buttons |= (uint64_t)dir << 20;
		} else {
			sample.lx = x;
			sample.ly = y;
			sample.buttons |= (uint64_t)dir << 16;
		}
		return sample;
	}

	if (mode == PAD_POTION_BRICK_L1) {
		if (held(input, BTN_0)) {
			sample.buttons |= (uint64_t)dir << 12;
			return sample;
		}
		if (held(input, BTN_TL)) {
			uint64_t face = sample.buttons & UINT64_C(0xF);
			if (face != 0) {
				sample.buttons = (sample.buttons & ~(UINT64_C(0xF) | (UINT64_C(1) << 6))) | brick_face_to_belt(face);
			} else if (dir != 0) {
				sample.buttons = (sample.buttons & ~(UINT64_C(1) << 6)) | ((uint64_t)dir << 12);
				return sample;
			}
		}
		if (x * (int64_t)x + y * (int64_t)y > 32767LL * 32767) {
			double scale = 32767.0 / __builtin_sqrt((double)x * x + (double)y * y);
			x = (int)(x * scale);
			y = (int)(y * scale);
		}
		if (held(input, BTN_1)) {
			sample.rx = x;
			sample.ry = y;
			sample.buttons |= (uint64_t)dir << 20;
		} else {
			sample.lx = x;
			sample.ly = y;
			sample.buttons |= (uint64_t)dir << 16;
		}
		return sample;
	}

	// PAD_POTION_BRICK_QUICK (L1+Y/X/B/A = slots 1-4 while moving) and PAD_POTION_BRICK_R1 (R1+Y/X/B/A = slots 1-4):
	// Plus one-tap F1 = Slot 1 (D-pad Left) and F2 = Slot 2 (D-pad Up) even while moving on D-pad.
	// L2 (bit 8) stays untouched so L2 + potion combo natively feeds the Mercenary.
	int chord_key = (mode == PAD_POTION_BRICK_R1) ? BTN_TR : BTN_TL;
	unsigned chord_bit = (mode == PAD_POTION_BRICK_R1) ? 7u : 6u;
	uint64_t face = sample.buttons & UINT64_C(0xF);
	if (held(input, chord_key) && face != 0) {
		sample.buttons = (sample.buttons & ~(UINT64_C(0xF) | (UINT64_C(1) << chord_bit))) | brick_face_to_belt(face);
	}
	if (x * (int64_t)x + y * (int64_t)y > 32767LL * 32767) {
		double scale = 32767.0 / __builtin_sqrt((double)x * x + (double)y * y);
		x = (int)(x * scale);
		y = (int)(y * scale);
	}
	sample.lx = x;
	sample.ly = y;
	sample.buttons |= (uint64_t)dir << 16;
	if (held(input, BTN_0)) sample.buttons |= UINT64_C(1) << 12; // Belt Slot 1 (←)
	if (held(input, BTN_1)) sample.buttons |= UINT64_C(1) << 13; // Belt Slot 2 (↑)
	return sample;
}

static inline PadState brick_sample(const BrickInput *input, uint64_t number) {
	return brick_sample_mode(input, number, PAD_POTION_BRICK_FN);
}

typedef struct {
	uint8_t pressed[(KEY_CNT + 7) / 8];
	int lx, ly, rx, ry, hat_x, hat_y;
} DeeplayInput;

static inline int pad_held_bits(const uint8_t *pressed, int code) {
	return (pressed[code / 8] >> (code % 8)) & 1;
}

static inline int pad_norm_axis(int val, int mn, int mx, int flat) {
	if (mx <= mn) return 0;
	int64_t mid = ((int64_t)mn + (int64_t)mx) / 2;
	int64_t half = ((int64_t)mx - (int64_t)mn) / 2;
	if (half <= 0) return 0;
	int64_t d = (int64_t)val - mid;
	int64_t dz = half / 12; // ~8% deadzone
	if (flat > dz) dz = flat;
	if (d > -dz && d < dz) return 0;
	int64_t out = (d * 32767) / half;
	if (out > 32767) out = 32767;
	if (out < -32767) out = -32767;
	return (int)out;
}

static inline void pad_clamp_circle(int *x, int *y) {
	int64_t xx = *x, yy = *y;
	if (xx * xx + yy * yy > 32767LL * 32767) {
		double scale = 32767.0 / __builtin_sqrt((double)xx * xx + (double)yy * yy);
		*x = (int)(xx * scale);
		*y = (int)(yy * scale);
	}
}

// Anbernic H700 / RG34XXSP muOS-Keys (Deeplay) dual-stick + independent D-pad snapshot -> Npad sample.
static inline PadState deeplay_sample(const DeeplayInput *input, uint64_t number) {
	// Bits 0..11: A, B, X, Y, L3, R3, L1, R1, L2, R2, Plus(Start), Minus(Select)
	static const int codes[] = {BTN_SOUTH, BTN_EAST, BTN_NORTH, BTN_C, BTN_TR2, BTN_MODE,
								BTN_WEST, BTN_Z, BTN_SELECT, BTN_START, BTN_TR, BTN_TL};
	PadState sample = {.sampling_number = number, .attributes = 3};
	for (size_t i = 0; i < sizeof codes / sizeof codes[0]; i++)
		sample.buttons |= (uint64_t)pad_held_bits(input->pressed, codes[i]) << i;

	if (pad_held_bits(input->pressed, BTN_TR2) && pad_held_bits(input->pressed, BTN_MODE)) {
		sample.buttons = (sample.buttons & ~(uint64_t)0x30) | PAD_TOGGLE_RENDERER;
		return sample;
	}

	// Independent D-pad (HAT0) -> Npad D-pad bits 12..15 (Left=12, Up=13, Right=14, Down=15)
	uint32_t dpad = (uint32_t)((input->hat_x < 0) | ((input->hat_y < 0) << 1) |
							   ((input->hat_x > 0) << 2) | ((input->hat_y > 0) << 3));
	sample.buttons |= (uint64_t)dpad << 12;

	int lx = input->lx, ly = input->ly;
	pad_clamp_circle(&lx, &ly);
	sample.lx = lx;
	sample.ly = ly;
	sample.buttons |= (uint64_t)directions(lx, ly) << 16;

	int rx = input->rx, ry = input->ry;
	pad_clamp_circle(&rx, &ry);
	sample.rx = rx;
	sample.ry = ry;
	sample.buttons |= (uint64_t)directions(rx, ry) << 20;
	return sample;
}

// --pad-replay FRAME:MASK[,FRAME:MASK]...: from the moment FRAME frames have been presented the handheld
// reports MASK (hex Npad buttons, no prefix) until the next event. FRAME is decimal and strictly increasing,
// every FRAME is below the --frames limit and the last MASK is 0, so a replay never leaves a button held.
enum { PAD_REPLAY_MAX = 64 };
typedef struct PadReplay {
	size_t count;
	uint64_t frame[PAD_REPLAY_MAX], buttons[PAD_REPLAY_MAX];
} PadReplay;

// Returns NULL on success, otherwise why `spec` was rejected (and `out` is unspecified).
static inline const char *pad_replay_parse(const char *spec, uint64_t frame_limit, PadReplay *out) {
	out->count = 0;
	if (frame_limit == 0) return "needs --frames <n>";
	const char *p = spec;
	for (;;) {
		if (out->count == PAD_REPLAY_MAX) return "more than 64 events";
		uint64_t frame = 0, buttons = 0;
		if (*p < '0' || *p > '9') return "expected a decimal frame number";
		for (; *p >= '0' && *p <= '9'; p++) {
			if (frame > (UINT64_MAX - (uint64_t)(*p - '0')) / 10) return "frame number out of range";
			frame = frame * 10 + (uint64_t)(*p - '0');
		}
		if (*p++ != ':') return "expected ':' after the frame number";
		int digits = 0;
		for (;; p++, digits++) {
			int v = *p >= '0' && *p <= '9' ? *p - '0'
					: *p >= 'a' && *p <= 'f' ? *p - 'a' + 10
					: *p >= 'A' && *p <= 'F' ? *p - 'A' + 10
											 : -1;
			if (v < 0) break;
			if (digits == 16) return "button mask out of range";
			buttons = buttons << 4 | (uint64_t)v;
		}
		if (digits == 0) return "expected a hex button mask";
		if (out->count && frame <= out->frame[out->count - 1]) return "frame numbers not strictly increasing";
		if (frame >= frame_limit) return "event frame not below --frames";
		out->frame[out->count] = frame;
		out->buttons[out->count++] = buttons;
		if (*p == '\0') break;
		if (*p++ != ',') return "expected ',' between events";
	}
	if (out->buttons[out->count - 1] != 0) return "last event must release all buttons (mask 0)";
	return NULL;
}

// Buttons held once `frames` frames have been presented.
static inline uint64_t pad_replay_buttons(const PadReplay *replay, uint64_t frames) {
	uint64_t buttons = 0;
	for (size_t i = 0; i < replay->count && replay->frame[i] <= frames; i++) buttons = replay->buttons[i];
	return buttons;
}
#endif
