#include "film.h"

#include <dlfcn.h>
#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// Minimal FFmpeg 6.1 public ABI (libavformat 60 / libavcodec 60 / libavutil 58, LP64). No headers are
// available, so the few struct fields that have no accessor are read at fixed offsets taken from the n6.1
// headers (LP64).
#define AV_NOPTS ((int64_t)INT64_MIN)
#define AVERR_EOF (-0x20464F45)  // -MKTAG('E','O','F',' ')
#define AVSEEK_SIZE 0x10000
#define AVSEEK_FORCE 0x20000
#define AVSEEK_FLAG_BACKWARD 1
#define AV_CODEC_ID_VP8 139
#define AV_CODEC_ID_VP9 167
#define AVMEDIA_TYPE_VIDEO 0
#define AV_PIX_FMT_YUV420P 0
#define AV_PIX_FMT_YUVJ420P 12
#define IO_BUFFER 32768
#define MAX_DIM 4096
#define MAX_PIXELS (4096 * 2304)

typedef struct { int num, den; } Rational;

// AVFormatContext: ... pb@32, nb_streams@44, streams@48, url@56, start_time@64, duration@72
#define FMT_PB 32
#define FMT_NB_STREAMS 44
#define FMT_STREAMS 48
#define FMT_DURATION 72
// AVStream: codecpar@16, time_base@32, start_time@40
#define ST_CODECPAR 16
#define ST_TIME_BASE 32
#define ST_START_TIME 40
// AVCodecParameters: codec_type@0, codec_id@4, format@28, width@56, height@60
#define PAR_CODEC_TYPE 0
#define PAR_CODEC_ID 4
#define PAR_FORMAT 28
#define PAR_WIDTH 56
#define PAR_HEIGHT 60
// AVPacket: stream_index@36 (size 4 after data@24,size@32)
#define PKT_STREAM_INDEX 36
// AVFrame: data[8]@0, linesize[8]@64, width@104, height@108, format@116, pts@136
#define FR_DATA 0
#define FR_LINESIZE 64
#define FR_WIDTH 104
#define FR_HEIGHT 108
#define FR_FORMAT 116
#define FR_PTS 136
// AVIOContext begins with av_class, followed by the current (possibly reallocated) buffer.
#define IO_BUFFER_OFFSET 8

typedef struct {
	void *lavf, *lavc, *lavu;
	unsigned (*avformat_version)(void);
	unsigned (*avcodec_version)(void);
	unsigned (*avutil_version)(void);
	void *(*avformat_alloc_context)(void);
	int (*avformat_open_input)(void **ps, const char *url, const void *fmt, void **options);
	int (*avformat_find_stream_info)(void *ic, void **options);
	void (*avformat_close_input)(void **ps);
	void *(*av_find_input_format)(const char *name);
	int (*av_read_frame)(void *ic, void *pkt);
	int (*av_seek_frame)(void *ic, int stream, int64_t ts, int flags);
	void *(*avio_alloc_context)(unsigned char *buffer, int size, int write_flag, void *opaque,
								int (*read)(void *, uint8_t *, int), int (*write)(void *, uint8_t *, int),
								int64_t (*seek)(void *, int64_t, int));
	void (*avio_context_free)(void **s);
	void *(*avcodec_find_decoder)(int id);
	void *(*avcodec_alloc_context3)(const void *codec);
	int (*avcodec_parameters_to_context)(void *ctx, const void *par);
	int (*avcodec_open2)(void *ctx, const void *codec, void **options);
	int (*avcodec_send_packet)(void *ctx, const void *pkt);
	int (*avcodec_receive_frame)(void *ctx, void *frame);
	void (*avcodec_flush_buffers)(void *ctx);
	void (*avcodec_free_context)(void **ctx);
	void *(*av_packet_alloc)(void);
	void (*av_packet_free)(void **pkt);
	void (*av_packet_unref)(void *pkt);
	void *(*av_frame_alloc)(void);
	void (*av_frame_free)(void **frame);
	void (*av_frame_unref)(void *frame);
	void *(*av_malloc)(size_t size);
	void (*av_free)(void *p);
	int (*av_dict_set)(void **pm, const char *key, const char *value, int flags);
	void (*av_dict_free)(void **pm);
} Lib;

static Lib lib;
static pthread_once_t lib_once = PTHREAD_ONCE_INIT;
static bool lib_ready;

struct Film {
	FilmRead read;
	void *ctx;
	int64_t bytes, pos;
	void *fmt, *io, *dec, *pkt, *frame;
	int stream;
	int width, height;
	int codec_id;
	int64_t duration_us, start_us, last_us;
	Rational tb;
	bool eof_sent;
};

static void lib_load(void) {
	lib.lavu = dlopen("libavutil.so.58", RTLD_NOW | RTLD_LOCAL);
	lib.lavc = dlopen("libavcodec.so.60", RTLD_NOW | RTLD_LOCAL);
	lib.lavf = dlopen("libavformat.so.60", RTLD_NOW | RTLD_LOCAL);
	if (!lib.lavu || !lib.lavc || !lib.lavf) return;
#define SYM(h, name) \
	if (!(lib.name = dlsym(lib.h, #name))) return
	SYM(lavf, avformat_version);
	SYM(lavc, avcodec_version);
	SYM(lavu, avutil_version);
	SYM(lavf, avformat_alloc_context);
	SYM(lavf, avformat_open_input);
	SYM(lavf, avformat_find_stream_info);
	SYM(lavf, avformat_close_input);
	SYM(lavf, av_find_input_format);
	SYM(lavf, av_read_frame);
	SYM(lavf, av_seek_frame);
	SYM(lavf, avio_alloc_context);
	SYM(lavf, avio_context_free);
	SYM(lavc, avcodec_find_decoder);
	SYM(lavc, avcodec_alloc_context3);
	SYM(lavc, avcodec_parameters_to_context);
	SYM(lavc, avcodec_open2);
	SYM(lavc, avcodec_send_packet);
	SYM(lavc, avcodec_receive_frame);
	SYM(lavc, avcodec_flush_buffers);
	SYM(lavc, avcodec_free_context);
	SYM(lavc, av_packet_alloc);
	SYM(lavc, av_packet_free);
	SYM(lavc, av_packet_unref);
	SYM(lavu, av_frame_alloc);
	SYM(lavu, av_frame_free);
	SYM(lavu, av_frame_unref);
	SYM(lavu, av_malloc);
	SYM(lavu, av_free);
	SYM(lavu, av_dict_set);
	SYM(lavu, av_dict_free);
#undef SYM
	// The struct offsets above are valid for FFmpeg 6.x only: require exactly majors 60 / 60 / 58.
	if ((lib.avformat_version() >> 16) != 60 || (lib.avcodec_version() >> 16) != 60 || (lib.avutil_version() >> 16) != 58)
		return;
	lib_ready = true;
}

#define FIELD(p, T, off) (*(T *)((char *)(p) + (off)))

static int io_read(void *opaque, uint8_t *buf, int size) {
	Film *f = opaque;
	if (size <= 0) return 0;
	if (f->pos >= f->bytes) return AVERR_EOF;
	int64_t left = f->bytes - f->pos;
	size_t want = (int64_t)size > left ? (size_t)left : (size_t)size;
	size_t got = f->read(f->ctx, f->pos, buf, want);
	if (got == 0 || got > want) return -EIO;
	f->pos += (int64_t)got;
	return (int)got;
}

static int64_t io_seek(void *opaque, int64_t offset, int whence) {
	Film *f = opaque;
	if (whence & AVSEEK_SIZE) return f->bytes;
	int64_t base;
	switch (whence & ~AVSEEK_FORCE) {
	case SEEK_SET: base = 0; break;
	case SEEK_CUR: base = f->pos; break;
	case SEEK_END: base = f->bytes; break;
	default: return -EINVAL;
	}
	if ((offset > 0 && base > INT64_MAX - offset) || (offset < 0 && base + offset < 0)) return -EINVAL;
	int64_t target = base + offset;
	if (target < 0 || target > f->bytes) return -EINVAL;
	f->pos = target;
	return target;
}

static int64_t to_us(const Film *f, int64_t ts) {
	if (ts == AV_NOPTS || f->tb.den <= 0 || f->tb.num <= 0) return AV_NOPTS;
	return (int64_t)((__int128)ts * f->tb.num * 1000000 / f->tb.den);
}

void film_close(Film *f) {
	if (!f) return;
	if (f->frame) lib.av_frame_free(&f->frame);
	if (f->pkt) lib.av_packet_free(&f->pkt);
	if (f->dec) lib.avcodec_free_context(&f->dec);
	if (f->fmt) lib.avformat_close_input(&f->fmt);
	if (f->io) {
		lib.av_free(FIELD(f->io, void *, IO_BUFFER_OFFSET));
		lib.avio_context_free(&f->io);
	}
	free(f);
}

Film *film_open(FilmRead read, void *ctx, int64_t bytes) {
	pthread_once(&lib_once, lib_load);
	if (!read || bytes <= 0 || !lib_ready) return NULL;
	Film *f = calloc(1, sizeof *f);
	if (!f) return NULL;
	f->read = read;
	f->ctx = ctx;
	f->bytes = bytes;
	f->stream = -1;

	void *iobuf = lib.av_malloc(IO_BUFFER);
	if (!iobuf) goto fail;
	f->io = lib.avio_alloc_context(iobuf, IO_BUFFER, 0, f, io_read, NULL, io_seek);
	if (!f->io) {
		lib.av_free(iobuf);
		goto fail;
	}
	const void *webm = lib.av_find_input_format("matroska,webm");
	if (!webm) goto fail;
	void *ic = lib.avformat_alloc_context();
	if (!ic) goto fail;
	FIELD(ic, void *, FMT_PB) = f->io;

	void *opts = NULL;
	lib.av_dict_set(&opts, "probesize", "2097152", 0);
	lib.av_dict_set(&opts, "analyzeduration", "2000000", 0);
	lib.av_dict_set(&opts, "max_streams", "16", 0);
	int r = lib.avformat_open_input(&ic, "", webm, &opts);
	lib.av_dict_free(&opts);
	if (r < 0) goto fail; // ic freed by avformat_open_input; io is released below
	f->fmt = ic;
	if (lib.avformat_find_stream_info(ic, NULL) < 0) goto fail;

	unsigned n = FIELD(ic, unsigned, FMT_NB_STREAMS);
	void **streams = FIELD(ic, void **, FMT_STREAMS);
	void *st = NULL, *par = NULL;
	for (unsigned i = 0; i < n && streams; i++) {
		void *p = FIELD(streams[i], void *, ST_CODECPAR);
		if (p && FIELD(p, int, PAR_CODEC_TYPE) == AVMEDIA_TYPE_VIDEO) {
			st = streams[i];
			par = p;
			f->stream = (int)i;
			break;
		}
	}
	if (!st) goto fail;
	f->codec_id = FIELD(par, int, PAR_CODEC_ID);
	if (f->codec_id != AV_CODEC_ID_VP8 && f->codec_id != AV_CODEC_ID_VP9) goto fail;
	f->width = FIELD(par, int, PAR_WIDTH);
	f->height = FIELD(par, int, PAR_HEIGHT);
	if (f->width <= 0 || f->height <= 0 || f->width > MAX_DIM || f->height > MAX_DIM ||
		(int64_t)f->width * f->height > MAX_PIXELS)
		goto fail;
	int pf = FIELD(par, int, PAR_FORMAT);
	if (pf != -1 && pf != AV_PIX_FMT_YUV420P && pf != AV_PIX_FMT_YUVJ420P) goto fail;

	f->tb = FIELD(st, Rational, ST_TIME_BASE);
	if (f->tb.num <= 0 || f->tb.den <= 0) goto fail;
	int64_t sv = FIELD(st, int64_t, ST_START_TIME);
	f->start_us = sv == AV_NOPTS ? 0 : to_us(f, sv);
	int64_t dur = FIELD(ic, int64_t, FMT_DURATION);
	f->duration_us = (dur == AV_NOPTS || dur < 0) ? 0 : dur; // AV_TIME_BASE units are microseconds

	const void *codec = lib.avcodec_find_decoder(f->codec_id);
	if (!codec) goto fail;
	f->dec = lib.avcodec_alloc_context3(codec);
	if (!f->dec || lib.avcodec_parameters_to_context(f->dec, par) < 0) goto fail;
	opts = NULL;
	char px[24];
	snprintf(px, sizeof px, "%d", MAX_PIXELS);
	lib.av_dict_set(&opts, "threads", "1", 0);
	lib.av_dict_set(&opts, "max_pixels", px, 0);
	r = lib.avcodec_open2(f->dec, codec, &opts);
	lib.av_dict_free(&opts);
	if (r < 0) goto fail;
	f->pkt = lib.av_packet_alloc();
	f->frame = lib.av_frame_alloc();
	if (!f->pkt || !f->frame) goto fail;
	f->last_us = 0;
	return f;
fail:
	film_close(f);
	return NULL;
}

bool film_rewind(Film *f) {
	if (!f) return false;
	if (lib.av_seek_frame(f->fmt, f->stream, 0, AVSEEK_FLAG_BACKWARD) < 0) return false;
	lib.avcodec_flush_buffers(f->dec);
	lib.av_packet_unref(f->pkt);
	lib.av_frame_unref(f->frame);
	f->eof_sent = false;
	f->last_us = 0;
	return true;
}

int film_width(Film *f) { return f ? f->width : 0; }
int film_height(Film *f) { return f ? f->height : 0; }
int64_t film_duration_us(Film *f) { return f ? f->duration_us : 0; }
const char *film_mime(Film *f) {
	if (!f) return NULL;
	return f->codec_id == AV_CODEC_ID_VP8 ? "video/x-vnd.on2.vp8" : "video/x-vnd.on2.vp9";
}

static void copy_plane(uint8_t *dst, const uint8_t *src, int stride, int w, int h) {
	for (int y = 0; y < h; y++) memcpy(dst + (size_t)y * w, src + (ptrdiff_t)y * stride, (size_t)w);
}

int film_decode(Film *f, uint8_t *dst, size_t capacity, int64_t *time_us) {
	if (!f || !dst) return -1;
	int w = f->width, h = f->height, cw = (w + 1) / 2, ch = (h + 1) / 2;
	size_t need = (size_t)w * h + 2 * (size_t)cw * ch;
	if (capacity < need) return -1;
	for (;;) {
		int r = lib.avcodec_receive_frame(f->dec, f->frame);
		if (r == 0) {
			void *fr = f->frame;
			int fmt = FIELD(fr, int, FR_FORMAT);
			uint8_t **data = (uint8_t **)((char *)fr + FR_DATA);
			int *ls = (int *)((char *)fr + FR_LINESIZE);
			if (FIELD(fr, int, FR_WIDTH) != w || FIELD(fr, int, FR_HEIGHT) != h ||
				(fmt != AV_PIX_FMT_YUV420P && fmt != AV_PIX_FMT_YUVJ420P) || !data[0] || !data[1] || !data[2] ||
				ls[0] < w || ls[1] < cw || ls[2] < cw) {
				lib.av_frame_unref(fr);
				return -1;
			}
			copy_plane(dst, data[0], ls[0], w, h);
			copy_plane(dst + (size_t)w * h, data[1], ls[1], cw, ch);
			copy_plane(dst + (size_t)w * h + (size_t)cw * ch, data[2], ls[2], cw, ch);
			int64_t t = to_us(f, FIELD(fr, int64_t, FR_PTS));
			t = t == AV_NOPTS ? f->last_us : t - f->start_us;
			if (t < 0) t = 0;
			f->last_us = t;
			if (time_us) *time_us = t;
			lib.av_frame_unref(fr);
			return 1;
		}
		if (r == AVERR_EOF) return 0;
		if (r != -EAGAIN) return -1;
		if (f->eof_sent) return 0;
		r = lib.av_read_frame(f->fmt, f->pkt);
		if (r < 0) {
			if (r != AVERR_EOF) return -1;
			f->eof_sent = true;
			if (lib.avcodec_send_packet(f->dec, NULL) < 0) return -1;
			continue;
		}
		if (FIELD(f->pkt, int, PKT_STREAM_INDEX) != f->stream) {
			lib.av_packet_unref(f->pkt);
			continue;
		}
		r = lib.avcodec_send_packet(f->dec, f->pkt);
		lib.av_packet_unref(f->pkt);
		if (r < 0 && r != -EAGAIN) return -1;
	}
}
