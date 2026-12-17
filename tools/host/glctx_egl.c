// glctx.h for host tools: a GLES 3.2 context on a small pbuffer (Mesa), nothing on screen.
#include "../../runtime/glctx.h"
#include "eglctx.h"
#include <dlfcn.h>

bool glctx_open(int *width, int *height) {
	static bool open;
	if (!open && !eglctx_open()) return false;
	open = true;
	*width = 1280;
	*height = 720;
	return true;
}

void *glctx_lookup(const char *name) {
	void *function = (void *)(uintptr_t)eglGetProcAddress(name);
	return function ? function : dlsym(RTLD_DEFAULT, name);
}

void glctx_swap(void) {}
void glctx_vsync(bool on) {
	(void)on;
}
void glctx_close(void) {}
