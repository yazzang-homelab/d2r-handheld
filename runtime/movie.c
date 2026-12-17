// Media memory supplied by the application. A default-constructed Buffer borrows its backing
// store; only an owned buffer is released through the application's allocator.
#include "rt.h"
#include "film.h"
#include "display.h"
#include <pthread.h>
#include <stdlib.h>
#include <string.h>

typedef void *(*Allocate)(size_t, size_t, void *);
typedef void (*Release)(void *, void *);
typedef void *(*Resize)(void *, size_t, void *);
typedef struct {
	Allocate allocate;
	Release release;
	Resize resize;
	void *user;
} MovieAllocator;
static MovieAllocator allocator;
static pthread_mutex_t allocator_lock = PTHREAD_MUTEX_INITIALIZER;

static void set_allocator(Allocate allocate, Release release, Resize resize, void *user) {
	if (!allocate || !release || !resize) rt_die("movie::SetAllocator: incomplete callbacks");
	pthread_mutex_lock(&allocator_lock);
	allocator = (MovieAllocator){allocate, release, resize, user};
	pthread_mutex_unlock(&allocator_lock);
	if (rt_config.trace) rt_trace("movie SetAllocator");
}

typedef struct {
	int32_t offset, size;
	uint64_t reserved;
	bool owned;
	size_t capacity;
	uint64_t metadata;
	uint8_t *data;
	uint64_t extra[2];
} MovieBuffer;
_Static_assert(sizeof(MovieBuffer) == 64 && offsetof(MovieBuffer, owned) == 16 &&
			   offsetof(MovieBuffer, capacity) == 24 && offsetof(MovieBuffer, data) == 40, "movie buffer layout");

static void construct(MovieBuffer *b) {
	*b = (MovieBuffer){0};
}

static void destroy(MovieBuffer *b) {
	if (b->owned && b->data) {
		pthread_mutex_lock(&allocator_lock);
		MovieAllocator a = allocator;
		pthread_mutex_unlock(&allocator_lock);
		if (!a.release) rt_die("movie::Buffer: no allocator for owned storage");
		a.release(b->data, a.user);
	}
	b->data = NULL;
	b->owned = false;
}

static void set_data(MovieBuffer *b, void *data, size_t capacity) {
	if (!data && capacity) rt_die("movie::Buffer: null backing storage");
	destroy(b);
	b->data = data;
	b->capacity = capacity;
}

static void set_range(MovieBuffer *b, int32_t offset, int32_t size) {
	if (offset < 0 || size < 0 || (size_t)offset > b->capacity || (size_t)size > b->capacity - offset)
		rt_die("movie::Buffer: range %d+%d exceeds capacity %zu", offset, size, b->capacity);
	b->offset = offset;
	b->size = size;
}

static void *data(const MovieBuffer *b) {
	if ((size_t)b->offset + (size_t)b->size > b->capacity) rt_die("movie::Buffer: range exceeds new storage");
	return b->data ? b->data + b->offset : NULL;
}

static int32_t size(const MovieBuffer *b) { return b->size; }
static int32_t offset(const MovieBuffer *b) { return b->offset; }

// The module supplies its own reader for files in its archives. All offsets are absolute and
// the reader owns the handle. No game path is ever passed to the host filesystem or FFmpeg.
typedef struct Reader Reader;
typedef struct {
	void *destructors[2];
	bool (*open)(Reader *, const char *, void **);
	size_t (*read)(Reader *, void *, int64_t, void *, size_t);
	bool (*close)(Reader *, void *);
	void (*length)(Reader *, void *, int64_t *);
} ReaderOps;
struct Reader { const ReaderOps *ops; };

// The player compares the timestamp of the next frame before retiring the previous one.
// Leave space for one decode in flight in addition to the two pictures in the comparison.
enum { MOVIE_ERROR = 0x1008, MOVIE_END = 0x2000, EOS_FLAG = 4, FRAME_SLOTS = 3 };
typedef struct {
	Reader *reader;
	void *handle;
	Film *film;
	int width, height, frame_bytes;
	int64_t time;
	unsigned frames;
	bool selected, eof;
} Stream;

// One pointer of metadata. Its owner is the extractor. The module destroys the decoder before
// releasing the extractor, and only after joining its video event thread.
typedef struct { Stream *stream; } Metadata;
typedef struct { const void *const *ops; Stream *stream; } Extractor;
typedef struct { void *input, *output, *format, *error; } Events;
typedef struct {
	uint8_t *pixels;
	int64_t time;
	uint32_t flags;
	enum { FREE, INPUT, READY, OUTPUT } state;
} Frame;
typedef struct {
	Stream *stream;
	Events events;
	pthread_mutex_t lock;
	Frame frames[FRAME_SLOTS];
	unsigned head, tail;
	bool running, finished;
} Playback;
typedef struct { const void *const *ops; Playback *play; } Decoder;
_Static_assert(sizeof(Extractor) == 16 && sizeof(Decoder) == 16 && sizeof(Metadata) == 8, "movie objects");

static void release_object(void *object) {
	pthread_mutex_lock(&allocator_lock);
	MovieAllocator a = allocator;
	pthread_mutex_unlock(&allocator_lock);
	if (!a.release) rt_die("movie: deleting an object without a registered allocator");
	a.release(object, a.user);
}

static size_t stream_read(void *context, int64_t pos, void *dst, size_t len) {
	Stream *s = context;
	return s->reader->ops->read(s->reader, s->handle, pos, dst, len);
}

static void extractor_destroy(Extractor *e) {
	Stream *s = e->stream;
	if (!s) return;
	if (s->film) film_close(s->film);
	if (s->handle) s->reader->ops->close(s->reader, s->handle);
	free(s);
	e->stream = NULL;
}

static void extractor_delete(Extractor *e) {
	extractor_destroy(e);
	release_object(e);
}

static int set_source(Extractor *e, Reader *reader, const char *path) {
	extractor_destroy(e);
	if (!reader || !path) return MOVIE_ERROR;
	Stream *s = e->stream = calloc(1, sizeof *s);
	if (!s) return MOVIE_ERROR;
	s->reader = reader;
	if (!reader->ops->open(reader, path, &s->handle) || !s->handle) goto fail;
	int64_t bytes = 0;
	reader->ops->length(reader, s->handle, &bytes);
	if (rt_config.trace) rt_trace("movie client stream bytes=%lld", (long long)bytes);
	if (bytes <= 0 || rt_config.no_video) goto fail;
	s->film = film_open(stream_read, s, bytes);
	if (!s->film) goto fail;
	s->width = film_width(s->film);
	s->height = film_height(s->film);
	if (s->width <= 0 || s->height <= 0 || s->width > 4096 || s->height > 2160 || (s->width | s->height) & 1) goto fail;
	s->frame_bytes = s->width * s->height * 3 / 2;
	if (rt_config.trace) rt_trace("movie track %dx%d", s->width, s->height);
	return 0;
fail:
	extractor_destroy(e);
	if (rt_config.trace) rt_trace("movie no supported video track");
	return MOVIE_ERROR;
}

static int track_count(Extractor *e, int *count) {
	*count = e->stream != NULL;
	return *count ? 0 : MOVIE_ERROR;
}

static int track_config(Extractor *e, int index, Metadata *m) {
	m->stream = index == 0 ? e->stream : NULL;
	return m->stream ? 0 : MOVIE_ERROR;
}

static int select_track(Extractor *e, int index) {
	if (!e->stream || index != 0) return MOVIE_ERROR;
	e->stream->selected = true;
	return 0;
}

static int seek_start(Extractor *e, int64_t time) {
	Stream *s = e->stream;
	if (!s || time || !film_rewind(s->film)) return MOVIE_ERROR;
	s->eof = false;
	s->time = 0;
	return 0;
}

// Demux and decode are fused on the existing application movie thread. Its input slot holds one
// decoded I420 frame, not a second compressed packet. No additional worker or frame backlog.
static int read_frame(Extractor *e, MovieBuffer *b) {
	Stream *s = e->stream;
	if (!s || !s->selected || !b->data || b->capacity < (size_t)s->frame_bytes) return MOVIE_ERROR;
	int result = film_decode(s->film, b->data, b->capacity, &s->time);
	if (rt_config.trace && s->frames < 3) rt_trace("movie decode result=%d pts=%lld", result, (long long)s->time);
	if (result <= 0) {
		s->eof = true;
		if (rt_config.trace) rt_trace("movie end decoder=%d", result);
		return MOVIE_END;
	}
	set_range(b, 0, s->frame_bytes);
	s->frames++;
	return 0;
}

static int advance(Extractor *e) {
	return e->stream && !e->stream->eof ? 0 : MOVIE_END;
}

static int sample_time(Extractor *e, int64_t *time) {
	if (!e->stream) return MOVIE_ERROR;
	*time = e->stream->time;
	return 0;
}

static void metadata_clear(Metadata *m) { m->stream = NULL; }

static bool find_string(const Metadata *m, const char *name, const char **value) {
	if (!m->stream || strcmp(name, "mime")) return false;
	*value = film_mime(m->stream->film);
	return *value != NULL;
}

static bool find_long(const Metadata *m, const char *name, int64_t *value) {
	if (!m->stream || strcmp(name, "durationUs")) return false;
	*value = film_duration_us(m->stream->film);
	return *value > 0;
}

static bool find_int(const Metadata *m, const char *name, int32_t *value) {
	Stream *s = m->stream;
	if (!s) return false;
	if (!strcmp(name, "width") || !strcmp(name, "nv12-y-stride")) *value = s->width;
	else if (!strcmp(name, "height")) *value = s->height;
	else if (!strcmp(name, "nv12-y-offset")) *value = 0;
	else if (!strcmp(name, "nv12-uv-offset")) *value = s->width * s->height;
	else return false;
	return true;
}

// NV12 is delivered on the movie consumer thread. Keep one owned copy until the presentation
// thread consumes it, never a pointer to the application's immediately reusable output buffer.
static struct {
	pthread_mutex_t lock;
	Playback *owner;
	uint8_t *nv12;
	size_t bytes;
	bool changed;
} surface = {.lock = PTHREAD_MUTEX_INITIALIZER};

static void publish(Playback *p, const uint8_t *nv12) {
	pthread_mutex_lock(&surface.lock);
	size_t bytes = p->stream->frame_bytes;
	if (surface.bytes < bytes) {
		uint8_t *larger = realloc(surface.nv12, bytes);
		if (!larger) rt_die("movie: cannot allocate scanout");
		surface.nv12 = larger;
		surface.bytes = bytes;
	}
	memcpy(surface.nv12, nv12, bytes);
	surface.owner = p;
	surface.changed = true;
	pthread_mutex_unlock(&surface.lock);
}

bool rt_movie_present(void) {
	pthread_mutex_lock(&surface.lock);
	bool active = surface.owner != NULL;
	if (active && surface.changed) {
		Stream *s = surface.owner->stream;
		if (!display_present_nv12(surface.nv12, s->width, s->height)) rt_die("movie: display failed");
		surface.changed = false;
		if (rt_config.trace) rt_trace("nvn scanout NV12 %dx%d", s->width, s->height);
	}
	pthread_mutex_unlock(&surface.lock);
	return active;
}

static void decoder_destroy(Decoder *d) {
	Playback *p = d->play;
	if (!p) return;
	pthread_mutex_lock(&surface.lock);
	if (surface.owner == p) {
		free(surface.nv12);
		surface.nv12 = NULL;
		surface.bytes = 0;
		surface.owner = NULL;
	}
	pthread_mutex_unlock(&surface.lock);
	for (unsigned i = 0; i < FRAME_SLOTS; i++) free(p->frames[i].pixels);
	pthread_mutex_destroy(&p->lock);
	free(p);
	d->play = NULL;
}

static void decoder_delete(Decoder *d) {
	decoder_destroy(d);
	release_object(d);
}

static int configure(Decoder *d, const Metadata *m) {
	if (!m->stream || !m->stream->selected || d->play->stream) return MOVIE_ERROR;
	d->play->stream = m->stream;
	return 0;
}

static int register_events(Decoder *d, const Events *events) {
	if (!events || !events->input || !events->output) return MOVIE_ERROR;
	d->play->events = *events;
	return 0;
}

static int start(Decoder *d) {
	Playback *p = d->play;
	if (!p->stream || !p->events.input) return MOVIE_ERROR;
	if (rt_config.trace) rt_trace("movie start");
	pthread_mutex_lock(&p->lock);
	p->running = true;
	pthread_mutex_unlock(&p->lock);
	rt_signal_event(p->events.input);
	return 0;
}

static int stop(Decoder *d) {
	pthread_mutex_lock(&d->play->lock);
	d->play->running = false;
	pthread_mutex_unlock(&d->play->lock);
	return 0;
}

static int acquire_input(Decoder *d, int *index, int *more) {
	Playback *p = d->play;
	pthread_mutex_lock(&p->lock);
	*more = 0;
	*index = -1;
	unsigned slot = p->tail % FRAME_SLOTS;
	Frame *f = &p->frames[slot];
	if (p->running && !p->finished && f->state == FREE) {
		if (!f->pixels) f->pixels = malloc(p->stream->frame_bytes);
		if (f->pixels) {
			f->state = INPUT;
			*index = (int)slot;
		}
	}
	pthread_mutex_unlock(&p->lock);
	return *index >= 0 ? 0 : MOVIE_ERROR;
}

static int input_buffer(Decoder *d, unsigned index, MovieBuffer *b) {
	Playback *p = d->play;
	if (index >= FRAME_SLOTS || p->frames[index].state != INPUT) return MOVIE_ERROR;
	set_data(b, p->frames[index].pixels, p->stream->frame_bytes);
	return 0;
}

static int send_input(Decoder *d, unsigned index, int off, int bytes, int64_t time, uint32_t flags) {
	Playback *p = d->play;
	if (index >= FRAME_SLOTS || off || (bytes && bytes != p->stream->frame_bytes)) return MOVIE_ERROR;
	pthread_mutex_lock(&p->lock);
	Frame *f = &p->frames[index];
	if (index != p->tail % FRAME_SLOTS || f->state != INPUT) {
		pthread_mutex_unlock(&p->lock);
		return MOVIE_ERROR;
	}
	if (!bytes && !(flags & EOS_FLAG)) {
		// The client just rewound a looping stream. Request a fresh input instead of publishing
		// a zero-byte frame containing pixels from the previous loop.
		f->state = FREE;
	} else {
		f->flags = flags;
		f->time = time;
		f->state = READY;
		p->tail++;
		p->finished = (flags & EOS_FLAG) != 0;
	}
	bool want = !p->finished && p->frames[p->tail % FRAME_SLOTS].state == FREE;
	pthread_mutex_unlock(&p->lock);
	if (bytes || (flags & EOS_FLAG)) rt_signal_event(p->events.output);
	if (want) rt_signal_event(p->events.input);
	return 0;
}

static int acquire_output(Decoder *d, int *index, int64_t *time, uint32_t *flags, int *more) {
	Playback *p = d->play;
	pthread_mutex_lock(&p->lock);
	*more = 0;
	int status = MOVIE_ERROR;
	unsigned slot = p->head % FRAME_SLOTS;
	Frame *f = &p->frames[slot];
	if (f->state == READY) {
		f->state = OUTPUT;
		*index = slot;
		*time = f->time;
		*flags = f->flags;
		if (rt_config.trace && p->head < 3) rt_trace("movie output index=%u pts=%lld", slot, (long long)*time);
		p->head++;
		*more = p->tail - p->head;
		status = (f->flags & EOS_FLAG) ? MOVIE_END : 0;
	}
	pthread_mutex_unlock(&p->lock);
	return status;
}

static int output_format(Decoder *d, unsigned index, Metadata *m) {
	Playback *p = d->play;
	if (rt_config.trace && p->stream->frames <= FRAME_SLOTS) rt_trace("movie format index=%u", index);
	if (index >= FRAME_SLOTS || p->frames[index].state != OUTPUT || (p->frames[index].flags & EOS_FLAG)) return MOVIE_ERROR;
	m->stream = p->stream;
	return 0;
}

static int output_size(Decoder *d, int *bytes, int *alignment) {
	if (!d->play->stream) return MOVIE_ERROR;
	*bytes = d->play->stream->frame_bytes;
	*alignment = 16;
	return 0;
}

static int output_buffer(Decoder *d, unsigned index, MovieBuffer *b) {
	Playback *p = d->play;
	Stream *s = p->stream;
	if (index >= FRAME_SLOTS || p->frames[index].state != OUTPUT || !b->data || b->size < s->frame_bytes) return MOVIE_ERROR;
	uint8_t *dst = data(b), *src = p->frames[index].pixels;
	size_t area = (size_t)s->width * s->height;
	memcpy(dst, src, area);
	for (size_t i = 0; i < area / 4; i++) {
		dst[area + 2 * i] = src[area + i];
		dst[area + 2 * i + 1] = src[area + area / 4 + i];
	}
	if (rt_config.display && !rt_config.gpu) publish(p, dst); // with --gpu the game draws the frame itself
	if (rt_config.trace && p->frames[index].time < 120000)
		rt_trace("movie NV12 frame bytes=%d pts=%lld", s->frame_bytes, (long long)p->frames[index].time);
	return 0;
}

static int release_output(Decoder *d, unsigned index) {
	Playback *p = d->play;
	pthread_mutex_lock(&p->lock);
	if (index >= FRAME_SLOTS || p->frames[index].state != OUTPUT) {
		pthread_mutex_unlock(&p->lock);
		return MOVIE_ERROR;
	}
	p->frames[index].state = FREE;
	bool want = p->running && !p->finished;
	pthread_mutex_unlock(&p->lock);
	if (want) rt_signal_event(p->events.input);
	return 0;
}

// AArch64 Itanium vtable address points; unused operations stop diagnostically instead of
// returning a successful configuration for an unsupported operation.
static _Noreturn void unsupported(void) { rt_die("movie: unsupported virtual method"); }
static const void *const extractor_ops[] = {
	extractor_destroy, extractor_delete, unsupported, unsupported, track_count, track_config, select_track,
	unsupported, seek_start, unsupported, read_frame, advance, sample_time, unsupported, unsupported, set_source,
};
static const void *const decoder_ops[] = {
	decoder_destroy, decoder_delete, configure, register_events, unsupported, start, stop, unsupported, unsupported,
	acquire_input, input_buffer, send_input, acquire_output, output_buffer, output_size, release_output,
	unsupported, unsupported, output_format,
};

static void new_extractor(Extractor *e, int container) {
	*e = (Extractor){.ops = extractor_ops};
	if (rt_config.trace) rt_trace("movie Extractor container=%d", container);
}

static void new_decoder(Decoder *d, int codec, int layout, int mode, int priority) {
	if (layout != 4 || mode != 1) rt_die("movie: unsupported layout %d mode %d", layout, mode);
	*d = (Decoder){.ops = decoder_ops, .play = calloc(1, sizeof(Playback))};
	if (!d->play || pthread_mutex_init(&d->play->lock, NULL)) rt_die("movie: cannot create decoder");
	if (rt_config.trace) rt_trace("movie Decoder codec=%d priority=%d", codec, priority);
}

static int movie_priority(void) { return 16; } // same as the client's movie event thread

#define F(name, function) {name, (void *)(uintptr_t)(function)}
static const RtImport entries[] = {
	F("_ZN5movie9ExtractorC1ENS_13ContainerTypeE", new_extractor),
	F("_ZN5movie7DecoderC1ENS_11DecoderTypeENS_19DecoderOutputFormatENS_11DecoderModeEi", new_decoder),
	F("_ZN5movie17GetThreadPriorityEv", movie_priority),
	F("_ZN5movie9MediaDataC1Ev", metadata_clear),
	F("_ZN5movie9MediaDataD1Ev", metadata_clear),
	F("_ZNK5movie9MediaData9FindInt32EPKcPi", find_int),
	F("_ZNK5movie9MediaData9FindInt64EPKcPl", find_long),
	F("_ZNK5movie9MediaData10FindStringEPKcPS2_", find_string),
	F("_ZN5movie12SetAllocatorEPFPvmmS0_EPFvS0_S0_EPFS0_S0_mS0_ES0_", set_allocator),
	F("_ZN5movie6BufferC1Ev", construct),
	F("_ZN5movie6BufferD1Ev", destroy),
	F("_ZN5movie6Buffer18SetDataAndCapacityEPvm", set_data),
	F("_ZN5movie6Buffer8SetRangeEii", set_range),
	F("_ZNK5movie6Buffer4DataEv", data),
	F("_ZNK5movie6Buffer4SizeEv", size),
	F("_ZNK5movie6Buffer6OffsetEv", offset),
};
const RtImportTable rt_movie_imports = {entries, sizeof entries / sizeof entries[0]};
