// Direct-display present path; see display.h. Mirrors bench/gpubench.c: SDL2 fullscreen GLES 3.0 window.
// SDL2 and GLES entry points are resolved at run time so nothing here adds a link dependency.
#define _GNU_SOURCE
#include "display.h"
#include "glctx.h"

#include <SDL2/SDL.h>
#include <SDL2/SDL_opengles2.h>
#include <dlfcn.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef GL_RGBA8
#define GL_RGBA8 0x8058
#endif
#ifndef GL_R8
#define GL_R8 0x8229
#endif
#ifndef GL_RG8
#define GL_RG8 0x822B
#endif
#ifndef GL_RED
#define GL_RED 0x1903
#endif
#ifndef GL_RG
#define GL_RG 0x8227
#endif
#ifndef GL_UNPACK_ALIGNMENT
#define GL_UNPACK_ALIGNMENT 0x0CF5
#endif
#ifndef GL_UNPACK_ROW_LENGTH
#define GL_UNPACK_ROW_LENGTH 0x0CF2
#endif

typedef struct {
	int (*InitSubSystem)(Uint32);
	void (*QuitSubSystem)(Uint32);
	const char *(*GetError)(void);
	int (*GL_SetAttribute)(SDL_GLattr, int);
	SDL_Window *(*CreateWindow)(const char *, int, int, int, int, Uint32);
	void (*DestroyWindow)(SDL_Window *);
	SDL_GLContext (*GL_CreateContext)(SDL_Window *);
	void (*GL_DeleteContext)(SDL_GLContext);
	int (*GL_MakeCurrent)(SDL_Window *, SDL_GLContext);
	int (*GL_SetSwapInterval)(int);
	void (*GL_GetDrawableSize)(SDL_Window *, int *, int *);
	void (*GL_SwapWindow)(SDL_Window *);
	void *(*GL_GetProcAddress)(const char *);
	int (*GetDesktopDisplayMode)(int, SDL_DisplayMode *);
} Sdl;

typedef struct {
	const GLubyte *(*GetString)(GLenum);
	GLenum (*GetError)(void);
	GLuint (*CreateShader)(GLenum);
	void (*ShaderSource)(GLuint, GLsizei, const GLchar *const *, const GLint *);
	void (*CompileShader)(GLuint);
	void (*GetShaderiv)(GLuint, GLenum, GLint *);
	void (*GetShaderInfoLog)(GLuint, GLsizei, GLsizei *, GLchar *);
	void (*DeleteShader)(GLuint);
	GLuint (*CreateProgram)(void);
	void (*AttachShader)(GLuint, GLuint);
	void (*LinkProgram)(GLuint);
	void (*GetProgramiv)(GLuint, GLenum, GLint *);
	void (*GetProgramInfoLog)(GLuint, GLsizei, GLsizei *, GLchar *);
	void (*DeleteProgram)(GLuint);
	void (*UseProgram)(GLuint);
	GLint (*GetUniformLocation)(GLuint, const GLchar *);
	void (*Uniform1i)(GLint, GLint);
	void (*GenTextures)(GLsizei, GLuint *);
	void (*DeleteTextures)(GLsizei, const GLuint *);
	void (*BindTexture)(GLenum, GLuint);
	void (*ActiveTexture)(GLenum);
	void (*TexParameteri)(GLenum, GLenum, GLint);
	void (*TexImage2D)(GLenum, GLint, GLint, GLsizei, GLsizei, GLint, GLenum, GLenum, const void *);
	void (*TexSubImage2D)(GLenum, GLint, GLint, GLint, GLsizei, GLsizei, GLenum, GLenum, const void *);
	void (*PixelStorei)(GLenum, GLint);
	void (*Viewport)(GLint, GLint, GLsizei, GLsizei);
	void (*ClearColor)(GLfloat, GLfloat, GLfloat, GLfloat);
	void (*Clear)(GLbitfield);
	void (*Disable)(GLenum);
	void (*DrawArrays)(GLenum, GLint, GLsizei);
} Gl;

static struct {
	void *sdl_lib, *gl_lib;
	Sdl sdl;
	Gl gl;
	bool video_up, failed;
	SDL_Window *win;
	SDL_GLContext ctx;
	GLuint prog, tex;
	GLuint prog_nv12, tex_y, tex_uv;
	unsigned tex_w, tex_h; // current RGBA texture storage; 0 = not allocated
	unsigned nv_w, nv_h;   // current NV12 Y-plane storage; 0 = not allocated
	GLint tex_filter;      // current RGBA texture min/mag filter (GL_LINEAR or GL_NEAREST)
} D;

static const char *VS =
	"#version 300 es\n"
	"out vec2 uv;\n"
	"void main(){ vec2 p=vec2(float((gl_VertexID<<1)&2),float(gl_VertexID&2));\n"
	"  uv=vec2(p.x,1.0-p.y); gl_Position=vec4(p*2.0-1.0,0.0,1.0); }\n"; // fullscreen triangle, row 0 on top
static const char *FS =
	"#version 300 es\nprecision mediump float;\n"
	"in vec2 uv; uniform sampler2D t; out vec4 o;\n"
	"void main(){ o=vec4(texture(t,uv).rgb,1.0); }\n"; // alpha is not meaningful on a panel

static const char *FS_NV12 =
	"#version 300 es\nprecision mediump float;\n"
	"in vec2 uv; uniform sampler2D ty; uniform sampler2D tuv; out vec4 o;\n"
	"void main(){ float y=(texture(ty,uv).r-16.0/255.0)*(255.0/219.0);\n"
	"  vec2 c=(texture(tuv,uv).rg-128.0/255.0)*(255.0/224.0);\n" // BT.709 limited range
	"  vec3 rgb=vec3(y+1.5748*c.y, y-0.187324*c.x-0.468124*c.y, y+1.8556*c.x);\n"
	"  o=vec4(clamp(rgb,0.0,1.0),1.0); }\n";

static bool fail(const char *what, const char *detail, const char *hint) {
	fprintf(stderr, "display: %s failed: %s. %s\n", what, detail ? detail : "unknown", hint);
	return false;
}

static void *open_first(const char *const *names) {
	for (; *names; names++) {
		void *h = dlopen(*names, RTLD_NOW | RTLD_LOCAL);
		if (h) return h;
	}
	return NULL;
}

// dlsym/GetProcAddress return object pointers; copy the bits into the function pointer (no aliasing cast).
#define FN_FROM_PTR(dst, src)                \
	do {                                     \
		void *fn_ptr_ = (src);               \
		memcpy(&(dst), &fn_ptr_, sizeof(dst)); \
	} while (0)

#define SYM(lib, st, field, name)                                                                                 \
	do {                                                                                                         \
		FN_FROM_PTR((st).field, dlsym((lib), (name)));                                                           \
		if (!(st).field) {                                                                                       \
			fprintf(stderr, "display: missing symbol %s in the loaded library; wrong library version?\n", name); \
			return false;                                                                                        \
		}                                                                                                        \
	} while (0)

static bool load_sdl(void) {
	static const char *const names[] = {"libSDL2-2.0.so.0", "libSDL2.so", NULL};
	D.sdl_lib = open_first(names);
	if (!D.sdl_lib) {
		fprintf(stderr, "display: cannot load libSDL2 (%s). Install SDL2 or set LD_LIBRARY_PATH to its directory.\n",
				dlerror());
		return false;
	}
	Sdl *s = &D.sdl;
	void *l = D.sdl_lib;
	SYM(l, *s, InitSubSystem, "SDL_InitSubSystem");
	SYM(l, *s, QuitSubSystem, "SDL_QuitSubSystem");
	SYM(l, *s, GetError, "SDL_GetError");
	SYM(l, *s, GL_SetAttribute, "SDL_GL_SetAttribute");
	SYM(l, *s, CreateWindow, "SDL_CreateWindow");
	SYM(l, *s, DestroyWindow, "SDL_DestroyWindow");
	SYM(l, *s, GL_CreateContext, "SDL_GL_CreateContext");
	SYM(l, *s, GL_DeleteContext, "SDL_GL_DeleteContext");
	SYM(l, *s, GL_MakeCurrent, "SDL_GL_MakeCurrent");
	SYM(l, *s, GL_SetSwapInterval, "SDL_GL_SetSwapInterval");
	SYM(l, *s, GL_GetDrawableSize, "SDL_GL_GetDrawableSize");
	SYM(l, *s, GL_SwapWindow, "SDL_GL_SwapWindow");
	SYM(l, *s, GL_GetProcAddress, "SDL_GL_GetProcAddress");
	SYM(l, *s, GetDesktopDisplayMode, "SDL_GetDesktopDisplayMode");
	return true;
}

static bool load_gl(void) {
	static const char *const names[] = {"libGLESv2.so.2", "libGLESv2.so", NULL};
	D.gl_lib = open_first(names); // keeps the library resident; entry points come from the context
	if (!D.gl_lib) {
		fprintf(stderr, "display: cannot load libGLESv2 (%s). The GPU driver's GLES library must be on the library path.\n",
				dlerror());
		return false;
	}
	Gl *g = &D.gl;
#define GLSYM(field, name)                                                                                       \
	do {                                                                                                         \
		FN_FROM_PTR(g->field, D.sdl.GL_GetProcAddress(name));                                                    \
		if (!g->field) FN_FROM_PTR(g->field, dlsym(D.gl_lib, name));                                             \
		if (!g->field) {                                                                                         \
			fprintf(stderr, "display: GLES entry point %s unavailable; GLES 3.0 is required.\n", name);          \
			return false;                                                                                        \
		}                                                                                                        \
	} while (0)
	GLSYM(GetString, "glGetString");
	GLSYM(GetError, "glGetError");
	GLSYM(CreateShader, "glCreateShader");
	GLSYM(ShaderSource, "glShaderSource");
	GLSYM(CompileShader, "glCompileShader");
	GLSYM(GetShaderiv, "glGetShaderiv");
	GLSYM(GetShaderInfoLog, "glGetShaderInfoLog");
	GLSYM(DeleteShader, "glDeleteShader");
	GLSYM(CreateProgram, "glCreateProgram");
	GLSYM(AttachShader, "glAttachShader");
	GLSYM(LinkProgram, "glLinkProgram");
	GLSYM(GetProgramiv, "glGetProgramiv");
	GLSYM(GetProgramInfoLog, "glGetProgramInfoLog");
	GLSYM(DeleteProgram, "glDeleteProgram");
	GLSYM(UseProgram, "glUseProgram");
	GLSYM(GetUniformLocation, "glGetUniformLocation");
	GLSYM(Uniform1i, "glUniform1i");
	GLSYM(GenTextures, "glGenTextures");
	GLSYM(DeleteTextures, "glDeleteTextures");
	GLSYM(BindTexture, "glBindTexture");
	GLSYM(ActiveTexture, "glActiveTexture");
	GLSYM(TexParameteri, "glTexParameteri");
	GLSYM(TexImage2D, "glTexImage2D");
	GLSYM(TexSubImage2D, "glTexSubImage2D");
	GLSYM(PixelStorei, "glPixelStorei");
	GLSYM(Viewport, "glViewport");
	GLSYM(ClearColor, "glClearColor");
	GLSYM(Clear, "glClear");
	GLSYM(Disable, "glDisable");
	GLSYM(DrawArrays, "glDrawArrays");
#undef GLSYM
	return true;
}

static GLuint compile(GLenum type, const char *src) {
	Gl *g = &D.gl;
	GLuint s = g->CreateShader(type);
	g->ShaderSource(s, 1, &src, NULL);
	g->CompileShader(s);
	GLint ok = 0;
	g->GetShaderiv(s, GL_COMPILE_STATUS, &ok);
	if (!ok) {
		char log[512];
		g->GetShaderInfoLog(s, sizeof log, NULL, log);
		fprintf(stderr, "display: shader compile failed: %s\n", log);
		g->DeleteShader(s);
		return 0;
	}
	return s;
}

static bool build_program(const char *fs_src, const char *what, GLuint *out) {
	Gl *g = &D.gl;
	GLuint vs = compile(GL_VERTEX_SHADER, VS), fs = compile(GL_FRAGMENT_SHADER, fs_src);
	if (!vs || !fs) {
		if (vs) g->DeleteShader(vs);
		if (fs) g->DeleteShader(fs);
		return false;
	}
	GLuint p = g->CreateProgram();
	g->AttachShader(p, vs);
	g->AttachShader(p, fs);
	g->LinkProgram(p);
	g->DeleteShader(vs);
	g->DeleteShader(fs);
	GLint ok = 0;
	g->GetProgramiv(p, GL_LINK_STATUS, &ok);
	if (!ok) {
		char log[512];
		g->GetProgramInfoLog(p, sizeof log, NULL, log);
		fprintf(stderr, "display: %s program link failed: %s\n", what, log);
		g->DeleteProgram(p);
		return false;
	}
	*out = p;
	return true;
}

static void setup_tex(GLuint tex, GLenum unit) {
	Gl *g = &D.gl;
	g->ActiveTexture(unit);
	g->BindTexture(GL_TEXTURE_2D, tex);
	g->TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
	g->TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
	g->TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
	g->TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
}

static bool open_display(void) {
	if (!load_sdl()) return false;
	Sdl *s = &D.sdl;
	// SDL would turn SIGTERM and SIGINT into quit events, which nothing here reads: the process could then only
	// be killed. They keep ending it.
	setenv("SDL_NO_SIGNAL_HANDLERS", "1", 1);
	if (s->InitSubSystem(SDL_INIT_VIDEO) != 0)
		return fail("SDL video init", s->GetError(),
					"Run on the device with the frontend stopped and the SDL video environment set (see bench/run_gpubench.sh).");
	D.video_up = true;
	s->GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, SDL_GL_CONTEXT_PROFILE_ES);
	s->GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 3);
	s->GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 2); // the renderer (gpu.c) shares this context and needs 3.2
	s->GL_SetAttribute(SDL_GL_RED_SIZE, 8);
	s->GL_SetAttribute(SDL_GL_GREEN_SIZE, 8);
	s->GL_SetAttribute(SDL_GL_BLUE_SIZE, 8);
	s->GL_SetAttribute(SDL_GL_ALPHA_SIZE, 8); // Allwinner DE2 ARGB8888 hardware layer blends with per-pixel alpha
	s->GL_SetAttribute(SDL_GL_DEPTH_SIZE, 0);
	// The window is the panel: 1024x768 on the Brick, other handhelds report their own.
	SDL_DisplayMode mode = {0};
	if (s->GetDesktopDisplayMode(0, &mode) != 0 || mode.w <= 0 || mode.h <= 0) mode.w = 1024, mode.h = 768;
	D.win = s->CreateWindow("d2r-brick", 0, 0, mode.w, mode.h, SDL_WINDOW_OPENGL | SDL_WINDOW_FULLSCREEN);
	if (!D.win)
		return fail("SDL_CreateWindow", s->GetError(), "Another process may own the display; stop the frontend first.");
	D.ctx = s->GL_CreateContext(D.win);
	if (!D.ctx) {
		fprintf(stderr, "display: GL_CreateContext with ALPHA_SIZE=8 failed (%s), retrying with ALPHA_SIZE=0\n",
				s->GetError());
		s->DestroyWindow(D.win);
		s->GL_SetAttribute(SDL_GL_ALPHA_SIZE, 0);
		D.win = s->CreateWindow("d2r-brick", 0, 0, mode.w, mode.h, SDL_WINDOW_OPENGL | SDL_WINDOW_FULLSCREEN);
		if (!D.win)
			return fail("SDL_CreateWindow", s->GetError(), "Another process may own the display; stop the frontend first.");
		D.ctx = s->GL_CreateContext(D.win);
	}
	if (!D.ctx) return fail("SDL_GL_CreateContext", s->GetError(), "A GLES 3.2 capable driver is required.");
	s->GL_SetSwapInterval(1); // best effort; a refusal only costs vsync
	if (!load_gl()) return false;
	if (!build_program(FS, "RGBA", &D.prog)) return false;
	if (!build_program(FS_NV12, "NV12", &D.prog_nv12)) return false;
	D.gl.UseProgram(D.prog);
	D.gl.Uniform1i(D.gl.GetUniformLocation(D.prog, "t"), 0);
	D.gl.UseProgram(D.prog_nv12);
	D.gl.Uniform1i(D.gl.GetUniformLocation(D.prog_nv12, "ty"), 0);
	D.gl.Uniform1i(D.gl.GetUniformLocation(D.prog_nv12, "tuv"), 1);
	D.gl.GenTextures(1, &D.tex);
	D.gl.GenTextures(1, &D.tex_y);
	D.gl.GenTextures(1, &D.tex_uv);
	setup_tex(D.tex, GL_TEXTURE0);
	D.tex_filter = GL_LINEAR;
	setup_tex(D.tex_y, GL_TEXTURE0);
	setup_tex(D.tex_uv, GL_TEXTURE1);
	D.gl.ActiveTexture(GL_TEXTURE0);
	D.gl.Disable(GL_DEPTH_TEST);
	D.gl.Disable(GL_BLEND);
	return true;
}

void display_close(void) {
	if (D.ctx) {
		if (D.gl.DeleteTextures && D.tex) D.gl.DeleteTextures(1, &D.tex);
		if (D.gl.DeleteTextures && D.tex_y) D.gl.DeleteTextures(1, &D.tex_y);
		if (D.gl.DeleteTextures && D.tex_uv) D.gl.DeleteTextures(1, &D.tex_uv);
		if (D.gl.DeleteProgram && D.prog) D.gl.DeleteProgram(D.prog);
		if (D.gl.DeleteProgram && D.prog_nv12) D.gl.DeleteProgram(D.prog_nv12);
		D.sdl.GL_DeleteContext(D.ctx);
	}
	if (D.win) D.sdl.DestroyWindow(D.win);
	if (D.video_up) D.sdl.QuitSubSystem(SDL_INIT_VIDEO);
	// Libraries stay mapped: the driver may hold threads/atexit hooks that must not lose their code.
	void *sdl_lib = D.sdl_lib, *gl_lib = D.gl_lib;
	memset(&D, 0, sizeof D);
	D.sdl_lib = sdl_lib;
	D.gl_lib = gl_lib;
}

static bool ensure_display(void) {
	if (D.failed) return false;
	if (!D.ctx) {
		if (!open_display()) {
			display_close();
			D.failed = true;
			return false;
		}
	}
	return true;
}

static bool draw_and_swap(GLuint prog, unsigned width, unsigned height);

bool display_present_rgba(const void *pixels, unsigned width, unsigned height, size_t pitch) {
	if (!pixels || width == 0 || height == 0) {
		fprintf(stderr, "display: invalid frame (pixels=%p %ux%u)\n", pixels, width, height);
		return false;
	}
	if (width > 16384 || height > 16384 || pitch < (size_t)width * 4 || (pitch & 3) || pitch / 4 > 0x7fffffff) {
		fprintf(stderr, "display: invalid pitch %zu for width %u (need a multiple of 4, >= width*4; size <= 16384)\n",
				pitch, width);
		return false;
	}
	if (!ensure_display()) return false;

	Gl *g = &D.gl;
	g->ActiveTexture(GL_TEXTURE0);
	g->BindTexture(GL_TEXTURE_2D, D.tex);
	g->PixelStorei(GL_UNPACK_ROW_LENGTH, (GLint)(pitch / 4));
	if (D.tex_w != width || D.tex_h != height) {
		g->TexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, (GLsizei)width, (GLsizei)height, 0, GL_RGBA, GL_UNSIGNED_BYTE, pixels);
		D.tex_w = width;
		D.tex_h = height;
	} else {
		g->TexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, (GLsizei)width, (GLsizei)height, GL_RGBA, GL_UNSIGNED_BYTE, pixels);
	}
	g->PixelStorei(GL_UNPACK_ROW_LENGTH, 0);
	GLenum err = g->GetError();
	if (err != GL_NO_ERROR) {
		fprintf(stderr, "display: texture upload failed (GL error 0x%04x) for %ux%u frame; frame dropped.\n", err, width,
				height);
		D.tex_w = D.tex_h = 0; // force re-allocation next time
		return false;
	}

	return draw_and_swap(D.prog, width, height);
}

bool display_present_nv12(const void *pixels, unsigned width, unsigned height) {
	if (!pixels || width == 0 || height == 0) {
		fprintf(stderr, "display: invalid NV12 frame (pixels=%p %ux%u)\n", pixels, width, height);
		return false;
	}
	if (width > 16384 || height > 16384 || (width & 1) || (height & 1)) {
		fprintf(stderr, "display: invalid NV12 size %ux%u (need even width and height, <= 16384)\n", width, height);
		return false;
	}
	if (!ensure_display()) return false;

	Gl *g = &D.gl;
	const uint8_t *y = pixels, *uv = y + (size_t)width * height;
	unsigned cw = width / 2, ch = height / 2;
	g->PixelStorei(GL_UNPACK_ALIGNMENT, 1); // planes are tightly packed; width*2 need not be a multiple of 4
	g->PixelStorei(GL_UNPACK_ROW_LENGTH, 0);
	g->ActiveTexture(GL_TEXTURE0);
	g->BindTexture(GL_TEXTURE_2D, D.tex_y);
	if (D.nv_w != width || D.nv_h != height)
		g->TexImage2D(GL_TEXTURE_2D, 0, GL_R8, (GLsizei)width, (GLsizei)height, 0, GL_RED, GL_UNSIGNED_BYTE, y);
	else
		g->TexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, (GLsizei)width, (GLsizei)height, GL_RED, GL_UNSIGNED_BYTE, y);
	g->ActiveTexture(GL_TEXTURE1);
	g->BindTexture(GL_TEXTURE_2D, D.tex_uv);
	if (D.nv_w != width || D.nv_h != height)
		g->TexImage2D(GL_TEXTURE_2D, 0, GL_RG8, (GLsizei)cw, (GLsizei)ch, 0, GL_RG, GL_UNSIGNED_BYTE, uv);
	else
		g->TexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, (GLsizei)cw, (GLsizei)ch, GL_RG, GL_UNSIGNED_BYTE, uv);
	g->PixelStorei(GL_UNPACK_ALIGNMENT, 4);
	g->ActiveTexture(GL_TEXTURE0);
	D.nv_w = width;
	D.nv_h = height;
	GLenum err = g->GetError();
	if (err != GL_NO_ERROR) {
		fprintf(stderr,
				"display: NV12 texture upload failed (GL error 0x%04x) for %ux%u frame; the driver may lack R8/RG8 support. Frame dropped.\n",
				err, width, height);
		D.nv_w = D.nv_h = 0; // force re-allocation next time
		return false;
	}
	// Texture 1 must stay bound for the draw; ActiveTexture(0) above only changes the active unit.
	return draw_and_swap(D.prog_nv12, width, height);
}

static bool draw_and_swap(GLuint prog, unsigned width, unsigned height) {
	Gl *g = &D.gl;
	GLenum err;
	int dw = 0, dh = 0;
	D.sdl.GL_GetDrawableSize(D.win, &dw, &dh);
	if (dw <= 0 || dh <= 0) {
		fprintf(stderr, "display: drawable has zero size; display is not active.\n");
		return false;
	}
	bool exact = ((unsigned)dw == width && (unsigned)dh == height);
	if (prog == D.prog) {
		GLint filter = exact ? GL_NEAREST : GL_LINEAR;
		if (D.tex_filter != filter) {
			g->ActiveTexture(GL_TEXTURE0);
			g->BindTexture(GL_TEXTURE_2D, D.tex);
			g->TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, filter);
			g->TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, filter);
			D.tex_filter = filter;
		}
	}
	if (exact) {
		// 1:1 native scanout (e.g. 1024x768 on Brick): fullscreen quad covers every pixel, no clear needed.
		g->Viewport(0, 0, dw, dh);
	} else {
		// Largest centred rectangle with the frame's aspect ratio (integer cross-multiplication, no float drift).
		int vw = dw, vh = dh;
		if ((uint64_t)dw * height > (uint64_t)dh * width) vw = (int)((uint64_t)dh * width / height); // pillarbox
		else vh = (int)((uint64_t)dw * height / width); // letterbox
		if (vw < 1) vw = 1;
		if (vh < 1) vh = 1;
		g->Viewport(0, 0, dw, dh);
		g->ClearColor(0.0f, 0.0f, 0.0f, 1.0f);
		g->Clear(GL_COLOR_BUFFER_BIT);
		g->Viewport((dw - vw) / 2, (dh - vh) / 2, vw, vh);
	}
	g->UseProgram(prog);
	g->DrawArrays(GL_TRIANGLES, 0, 3);
	err = g->GetError();
	if (err != GL_NO_ERROR) {
		fprintf(stderr, "display: draw failed (GL error 0x%04x) for %ux%u frame; frame not shown.\n", err, width, height);
		return false;
	}
	D.sdl.GL_SwapWindow(D.win);
	return true;
}

// --- glctx.h: the same window and context, for the renderer ---

bool glctx_open(int *width, int *height) {
	if (!ensure_display()) return false;
	D.sdl.GL_GetDrawableSize(D.win, width, height);
	if (*width > 0 && *height > 0) return true;
	fprintf(stderr, "display: drawable has zero size; display is not active.\n");
	return false;
}

void *glctx_lookup(const char *name) {
	void *function = D.sdl.GL_GetProcAddress(name);
	return function ? function : dlsym(D.gl_lib, name);
}

void glctx_swap(void) {
	D.sdl.GL_SwapWindow(D.win);
}

void glctx_vsync(bool on) {
	D.sdl.GL_SetSwapInterval(on ? 1 : 0);
}

void glctx_close(void) {
	display_close();
}
