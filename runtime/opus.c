// nn::codec::HardwareOpusDecoder / nn::codec::OpusDecoder, decoded by the host libopus.
// The game constructs one of the two classes in caller-provided storage (0x40 / 0x30 bytes) and then only calls
// virtual methods, so both constructors install the same vtable. Slot layout, from the callers at 0xe5d5e4-0xe5db04:
//   0 ~D1(this)                              1 ~D0 (never called by the game)
//   2 GetWorkBufferSize(rate, channels)->int 3 IsInitialized()->bool
//   4 Initialize(rate, channels, work, size)->Result   5 Finalize()
//   8 Reset()                                9 DecodeInterleaved(size_t *consumed, int *samples, int16_t *out,
//                                                  size_t out_size, const void *in, size_t in_size)->Result
// Slots 6 and 7 are not used by the game; calling one stops the process.
// The input carries the Switch packet header: u32 big-endian payload size, u32 big-endian final range, payload.
#include "rt.h"
#include <dlfcn.h>
#include <pthread.h>
#include <stdint.h>

enum { OPUS_RESET_STATE_REQUEST = 4028, OPUS_OK = 0, HEADER = 8, MAX_CHANNELS = 2 };
// Failure values are this runtime's own nn::Result codes (module 111); the game only distinguishes zero.
#define OPUS_RESULT(description) ((uint32_t)(((description) << 9) | 111))
enum { RESULT_INVALID_ARGUMENT = 2, RESULT_BAD_STATE = 3, RESULT_DECODE = 4 };

static struct {
	int (*get_size)(int channels);
	int (*init)(void *decoder, int32_t rate, int channels);
	int (*decode)(void *decoder, const unsigned char *data, int32_t len, int16_t *pcm, int frame_size, int fec);
	int (*ctl)(void *decoder, int request, ...);
} opus;
static pthread_once_t once = PTHREAD_ONCE_INIT;

static void load_opus(void) {
	void *lib = dlopen("libopus.so.0", RTLD_NOW | RTLD_LOCAL);
	if (!lib) rt_die("nn::codec: libopus.so.0 is not available: %s", dlerror());
	opus.get_size = dlsym(lib, "opus_decoder_get_size");
	opus.init = dlsym(lib, "opus_decoder_init");
	opus.decode = dlsym(lib, "opus_decode");
	opus.ctl = dlsym(lib, "opus_decoder_ctl");
	if (!opus.get_size || !opus.init || !opus.decode || !opus.ctl)
		rt_die("nn::codec: libopus.so.0 lacks a required function");
}

typedef struct {
	const void *const *vtable;
	void *decoder; // libopus state, placed in the game's work buffer
	int32_t rate;
	int32_t channels;
} Decoder;
_Static_assert(sizeof(Decoder) <= 0x30, "decoder object must fit the smaller game allocation");

static bool valid_format(int rate, int channels) {
	return (rate == 8000 || rate == 12000 || rate == 16000 || rate == 24000 || rate == 48000) &&
		   (channels == 1 || channels == MAX_CHANNELS);
}

static int work_buffer_size(Decoder *self, int rate, int channels) {
	(void)self;
	pthread_once(&once, load_opus);
	if (!valid_format(rate, channels)) return 0;
	return (opus.get_size(channels) + 15) & ~15;
}

static bool is_initialized(Decoder *self) { return self->decoder != NULL; }

static uint32_t initialize(Decoder *self, int rate, int channels, void *work, size_t size) {
	pthread_once(&once, load_opus);
	if (self->decoder) return OPUS_RESULT(RESULT_BAD_STATE);
	if (!valid_format(rate, channels) || !work || ((uintptr_t)work & 15)) return OPUS_RESULT(RESULT_INVALID_ARGUMENT);
	if (size < (size_t)opus.get_size(channels)) return OPUS_RESULT(RESULT_INVALID_ARGUMENT);
	if (opus.init(work, rate, channels) != OPUS_OK) return OPUS_RESULT(RESULT_INVALID_ARGUMENT);
	self->decoder = work;
	self->rate = rate;
	self->channels = channels;
	return 0;
}

static uint32_t finalize(Decoder *self) {
	self->decoder = NULL;
	return 0;
}

static void destroy(Decoder *self) { self->decoder = NULL; }

static void reset(Decoder *self) {
	if (!self->decoder) rt_die("nn::codec: Reset on an uninitialized decoder");
	if (opus.ctl(self->decoder, OPUS_RESET_STATE_REQUEST) != OPUS_OK) rt_die("nn::codec: opus reset failed");
}

static uint32_t be32(const uint8_t *p) { return (uint32_t)p[0] << 24 | p[1] << 16 | p[2] << 8 | p[3]; }

static uint32_t decode(Decoder *self, size_t *consumed, int *samples, int16_t *out, size_t out_size, const void *in,
					   size_t in_size) {
	if (!self->decoder) return OPUS_RESULT(RESULT_BAD_STATE);
	if (!consumed || !samples || !out || !in || in_size < HEADER) return OPUS_RESULT(RESULT_INVALID_ARGUMENT);
	const uint8_t *data = in;
	uint32_t payload = be32(data);
	if (payload == 0 || payload > in_size - HEADER) return OPUS_RESULT(RESULT_INVALID_ARGUMENT);
	size_t frame_bytes = (size_t)self->channels * sizeof(int16_t);
	size_t frames = out_size / frame_bytes;
	if (frames > 5760) frames = 5760;
	if (frames == 0) return OPUS_RESULT(RESULT_INVALID_ARGUMENT);
	int decoded = opus.decode(self->decoder, data + HEADER, (int32_t)payload, out, (int)frames, 0);
	if (decoded <= 0) return OPUS_RESULT(RESULT_DECODE);
	*consumed = HEADER + payload;
	*samples = decoded;
	return 0;
}

static void unused_slot(void) { rt_die("nn::codec: unused OpusDecoder virtual method called"); }

static const void *const vtable[10] = {
	destroy, unused_slot, work_buffer_size, is_initialized, initialize,
	finalize, unused_slot, unused_slot, reset, decode,
};

static Decoder *construct(Decoder *self) {
	pthread_once(&once, load_opus);
	self->vtable = vtable;
	self->decoder = NULL;
	self->rate = 0;
	self->channels = 0;
	return self;
}

static Decoder *hardware_constructor(Decoder *self, int unused) {
	(void)unused;
	return construct(self);
}
static Decoder *software_constructor(Decoder *self) { return construct(self); }

#define F(n, f) {n, (void *)f}
static const RtImport entries[] = {
	F("_ZN2nn5codec19HardwareOpusDecoderC1Ei", hardware_constructor),
	F("_ZN2nn5codec11OpusDecoderC1Ev", software_constructor),
};
const RtImportTable rt_opus_imports = {entries, sizeof entries / sizeof entries[0]};
