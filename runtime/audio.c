// nn::audio::AudioOut. The module owns each PCM buffer until it is released by the callback.
// SDL is available on the Brick, but not a dependency of the AArch64 loader on headless hosts.
#include "rt.h"
#include <SDL2/SDL_audio.h>
#include <dlfcn.h>
#include <pthread.h>
#include <stdatomic.h>
#include <string.h>

static struct {
	__typeof__(&SDL_AudioInit) init;
	__typeof__(&SDL_GetCurrentAudioDriver) driver;
	__typeof__(&SDL_OpenAudioDevice) open;
	__typeof__(&SDL_PauseAudioDevice) pause;
	__typeof__(&SDL_CloseAudioDevice) close;
	__typeof__(&SDL_GetError) error;
	bool available;
} audio;
static pthread_once_t once = PTHREAD_ONCE_INIT;

static void load_audio(void) {
	void *lib = dlopen("libSDL2-2.0.so.0", RTLD_NOW | RTLD_LOCAL);
	if (!lib) return;
	audio.init = dlsym(lib, "SDL_AudioInit");
	audio.driver = dlsym(lib, "SDL_GetCurrentAudioDriver");
	audio.open = dlsym(lib, "SDL_OpenAudioDevice");
	audio.pause = dlsym(lib, "SDL_PauseAudioDevice");
	audio.close = dlsym(lib, "SDL_CloseAudioDevice");
	audio.error = dlsym(lib, "SDL_GetError");
	if (!audio.init || !audio.driver || !audio.open || !audio.pause || !audio.close || !audio.error) {
		dlclose(lib);
		return;
	}
	audio.available = audio.driver() != NULL || audio.init(NULL) == 0;
	if (rt_config.trace) rt_trace("audio driver=%s", audio.available ? audio.driver() : audio.error());
}

typedef struct {
	uint32_t rate;
	uint16_t channels, tag;
} Parameters;

typedef struct {
	uint64_t reserved;
	const uint8_t *data;
	size_t capacity, size;
} Buffer;
_Static_assert(sizeof(Parameters) == 8 && offsetof(Buffer, size) == 24, "audio argument layout");

enum { PCM16 = 2, STARTED = 0, STOPPED = 1, SLOTS = 32, AUDIO_UNAVAILABLE = (1 << 9) | 153 };
static const char device_name[] = "Default";

// Positions in one ring, in order: returned to caller <= consumed by SDL <= appended by caller.
// The callback never allocates and holds the lock only while copying PCM and advancing the ring.
typedef struct {
	SDL_AudioDeviceID id;
	int rate, channels;
	_Atomic int state;
	void *event;
	pthread_mutex_t lock;
	Buffer *ring[SLOTS];
	unsigned returned, consumed, appended;
	size_t offset;
} Output;
_Static_assert(sizeof(Output) <= 0x168, "AudioOut storage");

// The Brick has stereo output, not an ALSA surround51 PCM. Mix interleaved L,R,C,LFE,SL,SR
// with headroom for simultaneous full-scale samples, preserving the game's six-channel clock.
static void stereo(uint8_t *dst, const uint8_t *src, size_t frames, int channels) {
	if (channels == 2) {
		memcpy(dst, src, frames * 4);
		return;
	}
	for (size_t i = 0; i < frames; i++, src += 12, dst += 4) {
		int16_t v[6];
		memcpy(v, src, sizeof v);
		int common = 6 * v[2] + 2 * v[3];
		int16_t pair[] = {(8 * v[0] + 4 * v[4] + common) / 20, (8 * v[1] + 4 * v[5] + common) / 20};
		memcpy(dst, pair, sizeof pair);
	}
}

static void render(void *user, uint8_t *stream, int len) {
	Output *out = user;
	size_t remaining = (size_t)len / 4, frame_size = 2 * out->channels;
	pthread_mutex_lock(&out->lock);
	unsigned before = out->consumed;
	while (remaining && out->consumed != out->appended) {
		Buffer *b = out->ring[out->consumed % SLOTS];
		size_t take = (b->size - out->offset) / frame_size;
		if (take > remaining) take = remaining;
		stereo(stream, b->data + out->offset, take, out->channels);
		stream += take * 4;
		remaining -= take;
		out->offset += take * frame_size;
		if (out->offset == b->size) {
			out->offset = 0;
			out->consumed++;
		}
	}
	bool notify = before != out->consumed;
	pthread_mutex_unlock(&out->lock);
	memset(stream, 0, remaining * 4);
	if (notify) rt_signal_system_event(out->event);
}

static int list_outputs(char *names, int capacity) {
	pthread_once(&once, load_audio);
	if (rt_config.trace) rt_trace("audio ListAudioOuts available=%d", audio.available);
	if (!audio.available || !names || capacity < 1) return 0;
	memcpy(names, device_name, sizeof device_name);
	return 1;
}

static void init_parameters(Parameters *p) {
	*p = (Parameters){.tag = 0xcafe};
}

static uint32_t open_output(Output *out, void *event, const char *name, const Parameters *p) {
	pthread_once(&once, load_audio);
	if (!audio.available || !event || (name && *name && strcmp(name, device_name)) || p->tag != 0xcafe)
		return AUDIO_UNAVAILABLE;
	if ((p->rate && p->rate != 48000 && p->rate != 32000) || (p->channels && p->channels != 2 && p->channels != 6))
		return AUDIO_UNAVAILABLE;
	*out = (Output){.rate = p->rate ? (int)p->rate : 48000, .channels = p->channels ? p->channels : 2,
					.state = STOPPED, .event = event};
	if (pthread_mutex_init(&out->lock, NULL)) return AUDIO_UNAVAILABLE;
	SDL_AudioSpec want = {.freq = out->rate, .channels = 2, .format = AUDIO_S16LSB,
						  .samples = 512, .callback = render, .userdata = out};
	out->id = audio.open(NULL, 0, &want, NULL, 0);
	if (!out->id) {
		if (rt_config.trace) rt_trace("audio open failed: %s", audio.error());
		pthread_mutex_destroy(&out->lock);
		return AUDIO_UNAVAILABLE;
	}
	rt_initialize_system_event(event, true);
	if (rt_config.trace) rt_trace("audio OpenAudioOut rate=%d channels=%d", out->rate, out->channels);
	return 0;
}

static void set_buffer(Buffer *b, const void *data, size_t capacity, size_t size) {
	b->data = data;
	b->capacity = capacity;
	b->size = size;
}

static bool append_buffer(Output *out, Buffer *b) {
	if (!b || !b->data || !b->size || b->size > b->capacity || b->size % (2 * out->channels)) return false;
	pthread_mutex_lock(&out->lock);
	bool space = out->appended - out->returned < SLOTS;
	for (unsigned i = out->returned; space && i != out->appended; i++)
		if (out->ring[i % SLOTS] == b) space = false;
	if (space) out->ring[out->appended++ % SLOTS] = b;
	pthread_mutex_unlock(&out->lock);
	return space;
}

static Buffer *released(Output *out) {
	pthread_mutex_lock(&out->lock);
	Buffer *b = out->returned == out->consumed ? NULL : out->ring[out->returned++ % SLOTS];
	pthread_mutex_unlock(&out->lock);
	return b;
}

static uint32_t start_output(Output *out) {
	out->state = STARTED;
	audio.pause(out->id, 0);
	if (rt_config.trace) rt_trace("audio StartAudioOut");
	return 0;
}

static uint32_t stop_output(Output *out) {
	audio.pause(out->id, 1);
	out->state = STOPPED;
	return 0;
}

static void close_output(Output *out) {
	audio.close(out->id); // waits for the last callback before the module reclaims the storage
	pthread_mutex_destroy(&out->lock);
	out->id = 0;
}

static const void *buffer_data(const Buffer *b) { return b->data; }
static size_t buffer_size(const Buffer *b) { return b->size; }
static int rate(const Output *out) { return out->rate; }
static int channels(const Output *out) { return out->channels; }
static int format(const Output *out) { (void)out; return PCM16; }
static int state(const Output *out) { return out->state; }

#define F(name, function) {name, (void *)(uintptr_t)(function)}
static const RtImport entries[] = {
	F("_ZN2nn5audio13ListAudioOutsEPNS0_12AudioOutInfoEi", list_outputs),
	F("_ZN2nn5audio27InitializeAudioOutParameterEPNS0_17AudioOutParameterE", init_parameters),
	F("_ZN2nn5audio12OpenAudioOutEPNS0_8AudioOutEPNS_2os11SystemEventEPKcRKNS0_17AudioOutParameterE", open_output),
	F("_ZN2nn5audio13CloseAudioOutEPNS0_8AudioOutE", close_output),
	F("_ZN2nn5audio13StartAudioOutEPNS0_8AudioOutE", start_output),
	F("_ZN2nn5audio12StopAudioOutEPNS0_8AudioOutE", stop_output),
	F("_ZN2nn5audio16GetAudioOutStateEPKNS0_8AudioOutE", state),
	F("_ZN2nn5audio21GetAudioOutSampleRateEPKNS0_8AudioOutE", rate),
	F("_ZN2nn5audio23GetAudioOutChannelCountEPKNS0_8AudioOutE", channels),
	F("_ZN2nn5audio23GetAudioOutSampleFormatEPKNS0_8AudioOutE", format),
	F("_ZN2nn5audio21SetAudioOutBufferInfoEPNS0_14AudioOutBufferEPvmm", set_buffer),
	F("_ZN2nn5audio20AppendAudioOutBufferEPNS0_8AudioOutEPNS0_14AudioOutBufferE", append_buffer),
	F("_ZN2nn5audio25GetReleasedAudioOutBufferEPNS0_8AudioOutE", released),
	F("_ZN2nn5audio28GetAudioOutBufferDataPointerEPKNS0_14AudioOutBufferE", buffer_data),
	F("_ZN2nn5audio25GetAudioOutBufferDataSizeEPKNS0_14AudioOutBufferE", buffer_size),
};
const RtImportTable rt_audio_imports = {entries, sizeof entries / sizeof entries[0]};
