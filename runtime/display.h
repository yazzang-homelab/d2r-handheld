// Native direct-display path: presents a linear RGBA8 buffer full-screen through SDL2 + GLES 3.0, the same
// stack bench/gpubench.c proves on the Brick (KMSDRM/mali-less panel, no window system needed).
// SDL2 and libGLESv2 are loaded with dlopen at first present, so callers have no link-time dependency
// (link with -ldl only where libc does not already provide dlopen).
#ifndef D2R_DISPLAY_H
#define D2R_DISPLAY_H

#include <stdbool.h>
#include <stddef.h>

// Uploads width x height pixels (bytes R,G,B,A; row stride `pitch` bytes, a multiple of 4 and >= width*4)
// to the panel, preserving aspect ratio with black bars, and swaps. The first call opens the display.
// Returns false, with one actionable line on stderr, on bad arguments or any SDL/GL failure. An init
// failure is latched: later calls return false immediately without retrying (no fake frames are ever drawn).
// Not thread-safe; call from one thread (the one that owns the GL context).
bool display_present_rgba(const void *pixels, unsigned width, unsigned height, size_t pitch);

// Presents one contiguous, tightly packed NV12 frame (width*height Y bytes, then width*(height/2) interleaved
// U,V bytes; top row first, BT.709 limited range) through the same display, aspect handling and swap as RGBA.
// width and height must be even. Conversion runs in the GPU fragment shader. Same failure semantics as above.
bool display_present_nv12(const void *pixels, unsigned width, unsigned height);

// Releases the GL objects, context, window and video subsystem. Safe to call repeatedly or without a prior
// present. Clears a latched failure so a later present may retry. Changes no system settings.
void display_close(void);

#endif
