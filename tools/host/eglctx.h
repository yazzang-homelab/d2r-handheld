// A GLES 3.2 context without a window, for host tools (Mesa). Returns false and prints why on failure.
#ifndef TOOLS_HOST_EGLCTX_H
#define TOOLS_HOST_EGLCTX_H
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <stdbool.h>
#include <stdio.h>

static inline bool eglctx_open(void) {
	EGLDisplay d = EGL_NO_DISPLAY;
#if defined(EGL_PLATFORM_SURFACELESS_MESA) && !defined(PROBE_PBUFFER)
	d = eglGetPlatformDisplay(EGL_PLATFORM_SURFACELESS_MESA, EGL_DEFAULT_DISPLAY, NULL);
#endif
	if (d == EGL_NO_DISPLAY) d = eglGetDisplay(EGL_DEFAULT_DISPLAY);
	EGLint major, minor;
	if (d == EGL_NO_DISPLAY || !eglInitialize(d, &major, &minor)) return fprintf(stderr, "eglctx: no EGL display\n"), false;
	eglBindAPI(EGL_OPENGL_ES_API);
	const EGLint config_attribs[] = {EGL_SURFACE_TYPE, EGL_PBUFFER_BIT, EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT, EGL_NONE};
	EGLConfig config;
	EGLint count = 0;
	if (!eglChooseConfig(d, config_attribs, &config, 1, &count) || count < 1) return fprintf(stderr, "eglctx: no config\n"), false;
	const EGLint context_attribs[] = {EGL_CONTEXT_MAJOR_VERSION, 3, EGL_CONTEXT_MINOR_VERSION, 2, EGL_NONE};
	EGLContext c = eglCreateContext(d, config, EGL_NO_CONTEXT, context_attribs);
	if (c == EGL_NO_CONTEXT) return fprintf(stderr, "eglctx: no GLES 3.2 context (0x%x)\n", eglGetError()), false;
	const EGLint pbuffer_attribs[] = {EGL_WIDTH, 16, EGL_HEIGHT, 16, EGL_NONE};
	EGLSurface s = eglCreatePbufferSurface(d, config, pbuffer_attribs);
	if (!eglMakeCurrent(d, s, s, c)) return fprintf(stderr, "eglctx: cannot make current (0x%x)\n", eglGetError()), false;
	return true;
}
#endif
