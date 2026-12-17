#include "../runtime/pad.h"
#include <assert.h>
#include <stdio.h>

static void reject(const char *spec, uint64_t frames) {
	PadReplay replay;
	assert(pad_replay_parse(spec, frames, &replay) != NULL);
}

static void replay_tests(void) {
	PadReplay replay;
	assert(pad_replay_parse("30:1,35:0,90:400,95:0", 100, &replay) == NULL && replay.count == 4);
	assert(replay.frame[2] == 90 && replay.buttons[2] == 0x400 && replay.buttons[3] == 0);
	// Transitions take effect once that many frames have been presented and hold until the next event.
	assert(pad_replay_buttons(&replay, 0) == 0 && pad_replay_buttons(&replay, 29) == 0);
	assert(pad_replay_buttons(&replay, 30) == 1 && pad_replay_buttons(&replay, 34) == 1);
	assert(pad_replay_buttons(&replay, 35) == 0 && pad_replay_buttons(&replay, 89) == 0);
	assert(pad_replay_buttons(&replay, 90) == 0x400 && pad_replay_buttons(&replay, 94) == 0x400);
	assert(pad_replay_buttons(&replay, 95) == 0 && pad_replay_buttons(&replay, UINT64_MAX) == 0);
	assert(pad_replay_parse("0:FfFfFfFfFfFfFfFf,1:0", 2, &replay) == NULL && replay.buttons[0] == UINT64_MAX);
	assert(pad_replay_buttons(&replay, 0) == UINT64_MAX && pad_replay_buttons(&replay, 1) == 0);
	assert(pad_replay_parse("99:0", 100, &replay) == NULL && replay.count == 1);

	reject("30:1,35:0", 0);		   // no --frames
	reject("30:1,100:0", 100);	   // event at the frame limit
	reject("30:1", 100);		   // never released
	reject("30:1,35:2", 100);	   // final event holds a button
	reject("35:1,30:0", 100);	   // decreasing
	reject("30:1,30:0", 100);	   // repeated frame
	reject("", 100);			   // empty
	reject("30", 100);			   // missing mask
	reject("30:", 100);			   // empty mask
	reject(":1,35:0", 100);		   // missing frame
	reject("30:1,35:0,", 100);	   // trailing comma
	reject("30:1,35:0x", 100);	   // trailing garbage
	reject("30:0x1,35:0", 100);	   // prefixed mask
	reject("30:1;35:0", 100);	   // wrong separator
	reject(" 30:1,35:0", 100);	   // whitespace
	reject("-1:1,35:0", 100);	   // sign
	reject("+30:1,35:0", 100);	   // sign
	reject("30:1:2,35:0", 100);	   // extra field
	reject("30:g,35:0", 100);	   // not hex
	reject("1:10000000000000000,2:0", 100); // mask wider than 64 bits
	reject("18446744073709551616:0", UINT64_MAX); // frame wider than 64 bits

	// 64 events are the most a replay can hold.
	char spec[1024];
	size_t n = 0;
	for (int i = 0; i < PAD_REPLAY_MAX; i++)
		n += (size_t)snprintf(spec + n, sizeof spec - n, "%s%d:%x", i ? "," : "", i, i == PAD_REPLAY_MAX - 1 ? 0 : i + 1);
	assert(pad_replay_parse(spec, PAD_REPLAY_MAX, &replay) == NULL && replay.count == PAD_REPLAY_MAX);
	assert(pad_replay_buttons(&replay, 62) == 63 && pad_replay_buttons(&replay, 63) == 0);
	reject(spec, PAD_REPLAY_MAX - 1); // last event at the limit
	n += (size_t)snprintf(spec + n, sizeof spec - n, ",%d:0", PAD_REPLAY_MAX);
	reject(spec, 1000); // 65 events
}

static void press(BrickInput *input, int code) {
	input->pressed[code / 8] |= 1u << (code % 8);
}

int main(void) {
	replay_tests();
	BrickInput input = {.hat_x = -1, .hat_y = -1};
	press(&input, BTN_EAST);
	press(&input, BTN_TR2);
	press(&input, BTN_START);
	PadState state = brick_sample(&input, 42);
	assert(state.sampling_number == 42 && state.attributes == 3);
	assert(state.buttons == 0x30601 && state.lx == -23169 && state.ly == 23169);
	assert(state.rx == 0 && state.ry == 0);
	press(&input, BTN_0);
	state = brick_sample(&input, 43);
	assert(state.buttons == 0x3601 && !state.lx && !state.ly);
	input = (BrickInput){.hat_y = 1};
	press(&input, BTN_1);
	state = brick_sample(&input, 44);
	assert(state.buttons == 0x800000 && !state.ly && state.ry == -32767);
	input = (BrickInput){.x = 32767};
	state = brick_sample(&input, 45);
	assert(state.buttons == 0x40000 && state.lx == 32767 && !state.ry);
	state = brick_sample(&(BrickInput){0}, 46);
	assert(!state.buttons && !state.lx && !state.ly && !state.rx && !state.ry);

	// Per-device potion mode parsing
	PadPotionMode pm = PAD_POTION_AUTO;
	assert(pad_potion_mode_parse("auto", &pm) && pm == PAD_POTION_AUTO);
	assert(pad_potion_mode_parse("dpad", &pm) && pm == PAD_POTION_DPAD);
	assert(pad_potion_mode_parse("brick-quick", &pm) && pm == PAD_POTION_BRICK_QUICK);
	assert(pad_potion_mode_parse("brick-l1", &pm) && pm == PAD_POTION_BRICK_L1);
	assert(pad_potion_mode_parse("brick-r1", &pm) && pm == PAD_POTION_BRICK_R1);
	assert(pad_potion_mode_parse("brick-fn", &pm) && pm == PAD_POTION_BRICK_FN);
	assert(!pad_potion_mode_parse("bogus", &pm));

	// PAD_POTION_BRICK_QUICK: F1/F2 drink belt slots 1 & 2 even while moving on D-pad
	input = (BrickInput){.hat_x = 1};
	press(&input, BTN_0);
	state = brick_sample_mode(&input, 47, PAD_POTION_BRICK_QUICK);
	assert(state.lx == 32767 && state.ly == 0);
	assert((state.buttons & (UINT64_C(1) << 12)) && (state.buttons & (UINT64_C(1) << 18)));

	input = (BrickInput){.hat_x = -1};
	press(&input, BTN_1);
	state = brick_sample_mode(&input, 48, PAD_POTION_BRICK_QUICK);
	assert(state.lx == -32767 && state.ly == 0);
	assert((state.buttons & (UINT64_C(1) << 13)) && (state.buttons & (UINT64_C(1) << 16)));

	// PAD_POTION_BRICK_QUICK: L1 + Y/X/B/A -> Belt Slots 1/2/3/4 (←/↑/↓/→) while moving; L1 & face bits cleared
	input = (BrickInput){.hat_x = 1};
	press(&input, BTN_TL);
	press(&input, BTN_WEST); // Y -> Slot 1 (Left, bit 12)
	state = brick_sample_mode(&input, 49, PAD_POTION_BRICK_QUICK);
	assert(state.lx == 32767 && state.ly == 0);
	assert(state.buttons == ((UINT64_C(1) << 12) | (UINT64_C(1) << 18)));

	input = (BrickInput){.hat_x = 1};
	press(&input, BTN_TL);
	press(&input, BTN_NORTH); // X -> Slot 2 (Up, bit 13)
	state = brick_sample_mode(&input, 50, PAD_POTION_BRICK_QUICK);
	assert(state.lx == 32767 && state.ly == 0);
	assert(state.buttons == ((UINT64_C(1) << 13) | (UINT64_C(1) << 18)));

	input = (BrickInput){.hat_y = -1};
	press(&input, BTN_TL);
	press(&input, BTN_SOUTH); // B -> Slot 3 (Down, bit 15)
	state = brick_sample_mode(&input, 51, PAD_POTION_BRICK_QUICK);
	assert(state.lx == 0 && state.ly == 32767);
	assert(state.buttons == ((UINT64_C(1) << 15) | (UINT64_C(1) << 17)));

	input = (BrickInput){0};
	press(&input, BTN_TL);
	press(&input, BTN_EAST); // A -> Slot 4 (Right, bit 14)
	state = brick_sample_mode(&input, 52, PAD_POTION_BRICK_QUICK);
	assert(state.lx == 0 && state.ly == 0);
	assert(state.buttons == (UINT64_C(1) << 14));

	// L2 + L1 + X while moving -> Mercenary potion (L2 bit 8 preserved, Slot 2 bit 13, stick active)
	input = (BrickInput){.hat_x = 1};
	press(&input, BTN_TL2);
	press(&input, BTN_TL);
	press(&input, BTN_NORTH);
	state = brick_sample_mode(&input, 53, PAD_POTION_BRICK_QUICK);
	assert(state.lx == 32767 && state.ly == 0);
	assert(state.buttons == ((UINT64_C(1) << 8) | (UINT64_C(1) << 13) | (UINT64_C(1) << 18)));

	// L1 alone while moving on D-pad -> passes L1 (Show Loot) + keeps moving, NO belt bits 12..15
	input = (BrickInput){.hat_x = 1};
	press(&input, BTN_TL);
	state = brick_sample_mode(&input, 54, PAD_POTION_BRICK_QUICK);
	assert(state.lx == 32767 && state.ly == 0);
	assert(state.buttons == ((UINT64_C(1) << 6) | (UINT64_C(1) << 18)));

	// F1 + F2 -> renderer toggle
	input = (BrickInput){0};
	press(&input, BTN_0);
	press(&input, BTN_1);
	state = brick_sample_mode(&input, 55, PAD_POTION_BRICK_QUICK);
	assert(state.buttons == PAD_TOGGLE_RENDERER);

	// PAD_POTION_BRICK_R1: R1 + X while moving -> Belt Slot 2 (bit 13), R1 & X cleared, stick active
	input = (BrickInput){.hat_x = 1};
	press(&input, BTN_TR);
	press(&input, BTN_NORTH);
	state = brick_sample_mode(&input, 56, PAD_POTION_BRICK_R1);
	assert(state.lx == 32767 && state.ly == 0);
	assert(state.buttons == ((UINT64_C(1) << 13) | (UINT64_C(1) << 18)));

	// PAD_POTION_BRICK_L1: L1 + D-pad Right (no face button) -> Slot 4 (bit 14), stick zeroed; L1 + X -> Slot 2 while moving
	input = (BrickInput){.hat_x = 1};
	press(&input, BTN_TL);
	state = brick_sample_mode(&input, 57, PAD_POTION_BRICK_L1);
	assert(state.lx == 0 && state.ly == 0 && state.buttons == (UINT64_C(1) << 14));

	input = (BrickInput){.hat_x = 1};
	press(&input, BTN_TL);
	press(&input, BTN_NORTH);
	state = brick_sample_mode(&input, 58, PAD_POTION_BRICK_L1);
	assert(state.lx == 32767 && state.ly == 0);
	assert(state.buttons == ((UINT64_C(1) << 13) | (UINT64_C(1) << 18)));

	// RG34XXSP deeplay_sample: independent Left Stick + simultaneous D-pad Up (Belt Slot 2)
	DeeplayInput din = {.lx = 32767, .hat_y = -1};
	state = deeplay_sample(&din, 59);
	assert(state.lx == 32767 && (state.buttons & (UINT64_C(1) << 13)) && (state.buttons & (UINT64_C(1) << 18)));
}
