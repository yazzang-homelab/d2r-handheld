// Optional native VP8/VP9 WebM decoding through the device's FFmpeg 6.x libraries (libavformat.so.60,
// libavcodec.so.60, libavutil.so.58), loaded with dlopen on first film_open: no link-time dependency
// (link with -ldl only where libc does not already provide dlopen), no CLI, no child process, no network.
// Input is a caller-supplied byte source; the container must be WebM/Matroska with a VP8 or VP9 video stream.
// A Film is synchronous and not thread-safe; use one Film from one thread at a time.
#ifndef D2R_FILM_H
#define D2R_FILM_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct Film Film;

// Reads up to len bytes at absolute offset into buffer; returns the bytes read. Returning 0 (or fewer than
// requested only at the end) for offset < bytes is treated as an I/O error. Must not be called past `bytes`.
typedef size_t (*FilmRead)(void *ctx, int64_t offset, void *buffer, size_t len);

// Opens a stream of `bytes` bytes. Returns NULL when the libraries are missing or incompatible, the container
// is not WebM/Matroska, there is no VP8/VP9 8-bit 4:2:0 video stream, or the picture exceeds 4096x4096 /
// 9437184 pixels. Single decoder thread, probe limited to 2 MiB / 2 s.
Film *film_open(FilmRead read, void *ctx, int64_t bytes);
void film_close(Film *f);

// Seeks back to the first frame. False on failure (the Film should then be closed).
bool film_rewind(Film *f);

int film_width(Film *f);
int film_height(Film *f);
// Container duration in microseconds, 0 when unknown.
int64_t film_duration_us(Film *f);
// "video/x-vnd.on2.vp8" or "video/x-vnd.on2.vp9".
const char *film_mime(Film *f);

// Decodes the next frame as contiguous planar I420 (Y w*h, then U and V each ((w+1)/2)*((h+1)/2), no padding).
// capacity must be at least w*h + 2*((w+1)/2)*((h+1)/2). *time_us (optional) receives the presentation time
// relative to the stream start. Returns 1 frame written, 0 end of stream, -1 error (bad arguments, corrupt
// data, I/O error, or mid-stream format/size change).
int film_decode(Film *f, uint8_t *dst, size_t capacity, int64_t *time_us);

#endif
