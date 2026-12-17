// The OpenGL ES context the renderer draws with. On the device it is the panel (display.c); host tools have
// an off-screen one (tools/host/glctx_egl.c). Both are current on the thread that opened them.
#ifndef RUNTIME_GLCTX_H
#define RUNTIME_GLCTX_H
#include <stdbool.h>

// Opens the context (once) and makes it current on the calling thread; gives the default framebuffer's size.
// False, with the reason on stderr, when there is no context to be had.
bool glctx_open(int *width, int *height);
// A driver function by name ("glDrawArrays"), or NULL.
void *glctx_lookup(const char *name);
// Shows the default framebuffer. Off screen this does nothing.
void glctx_swap(void);
// Whether glctx_swap waits for the screen's refresh (it does unless told otherwise). Best effort.
void glctx_vsync(bool on);
void glctx_close(void);

#endif
