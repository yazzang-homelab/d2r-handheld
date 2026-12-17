// GE8300 throughput probe for the Trimui Brick.
// Renders synthetic workloads into an offscreen FBO at several internal resolutions, upscales to the
// panel, and reports offscreen GPU time (glFinish on the FBO) and full frame time (incl. upscale + swap).
// The workloads are proxies, not the game: they bound what the GPU can do per frame.
#include <SDL2/SDL.h>
#include <GLES3/gl3.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define TEX_SIZE 1024
#define GRID 224 // 224*224*2 = 100352 triangles

static const char *VS =
	"#version 300 es\n"
	"layout(location=0) in vec3 p; layout(location=1) in vec2 t;\n"
	"uniform float zs;\n"
	"out vec2 uv; out vec3 wpos; out vec3 nrm;\n"
	"void main(){ uv=t*4.0; wpos=vec3(p.xy*10.0,p.z); nrm=normalize(vec3(sin(t.x*40.0)*0.2,cos(t.y*40.0)*0.2,1.0));\n"
	"  gl_Position=vec4(p.xy,p.z*zs,1.0); }\n";

static const char *FS_TEX =
	"#version 300 es\nprecision mediump float;\n"
	"in vec2 uv; in vec3 wpos; in vec3 nrm; uniform sampler2D tA; uniform vec4 tint; out vec4 o;\n"
	"void main(){ o=texture(tA,uv)*tint; }\n";

// Forward PBR proxy: 4 texture fetches, normal perturbation, 3 GGX lights, shadow-map-style fetch.
static const char *FS_PBR =
	"#version 300 es\nprecision highp float;\n"
	"in vec2 uv; in vec3 wpos; in vec3 nrm;\n"
	"uniform sampler2D tA,tN,tM,tS; uniform vec4 tint; uniform vec4 lp[3]; out vec4 o;\n"
	"void main(){\n"
	"  vec3 alb=texture(tA,uv).rgb; vec3 tn=texture(tN,uv).xyz*2.0-1.0; vec3 orm=texture(tM,uv).rgb;\n"
	"  vec3 N=normalize(nrm+tn*0.5); vec3 V=normalize(vec3(0.0,0.0,12.0)-wpos);\n"
	"  float rough=clamp(orm.g,0.08,1.0); float a=rough*rough; float a2=a*a; float metal=orm.b;\n"
	"  vec3 F0=mix(vec3(0.04),alb,metal); float NdV=max(dot(N,V),1e-3); vec3 col=vec3(0.0);\n"
	"  for(int i=0;i<3;i++){\n"
	"    vec3 Lv=lp[i].xyz-wpos; float d2=dot(Lv,Lv); vec3 L=Lv*inversesqrt(d2); vec3 H=normalize(L+V);\n"
	"    float NdL=max(dot(N,L),0.0); float NdH=max(dot(N,H),0.0); float VdH=max(dot(V,H),0.0);\n"
	"    float dn=NdH*NdH*(a2-1.0)+1.0; float D=a2/(3.14159*dn*dn);\n"
	"    float k=a*0.5; float G=(NdL/(NdL*(1.0-k)+k))*(NdV/(NdV*(1.0-k)+k));\n"
	"    vec3 F=F0+(1.0-F0)*pow(1.0-VdH,5.0);\n"
	"    vec3 spec=F*(D*G/(4.0*NdL*NdV+1e-3)); vec3 dif=alb*(1.0-metal)*0.3183;\n"
	"    col+=(dif+spec)*NdL*lp[i].w/(1.0+d2*0.02);\n"
	"  }\n"
	"  float sh=texture(tS,wpos.xy*0.05+0.5).r*0.5+0.5;\n"
	"  o=vec4(col*sh*orm.r+alb*0.03,1.0)*tint; }\n";

typedef struct {
	GLuint prog;
	GLint tint, zs, lp;
} Shader;

static GLuint compile(GLenum type, const char *src) {
	GLuint s = glCreateShader(type);
	glShaderSource(s, 1, &src, NULL);
	glCompileShader(s);
	GLint ok = 0;
	glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
	if (!ok) {
		char log[1024];
		glGetShaderInfoLog(s, sizeof log, NULL, log);
		fprintf(stderr, "shader compile failed: %s\n", log);
		exit(1);
	}
	return s;
}

static Shader make_shader(const char *fs) {
	Shader sh;
	sh.prog = glCreateProgram();
	glAttachShader(sh.prog, compile(GL_VERTEX_SHADER, VS));
	glAttachShader(sh.prog, compile(GL_FRAGMENT_SHADER, fs));
	glLinkProgram(sh.prog);
	GLint ok = 0;
	glGetProgramiv(sh.prog, GL_LINK_STATUS, &ok);
	if (!ok) {
		char log[1024];
		glGetProgramInfoLog(sh.prog, sizeof log, NULL, log);
		fprintf(stderr, "program link failed: %s\n", log);
		exit(1);
	}
	glUseProgram(sh.prog);
	static const char *names[4] = {"tA", "tN", "tM", "tS"};
	for (int i = 0; i < 4; i++) {
		GLint loc = glGetUniformLocation(sh.prog, names[i]);
		if (loc >= 0) glUniform1i(loc, i);
	}
	sh.tint = glGetUniformLocation(sh.prog, "tint");
	sh.zs = glGetUniformLocation(sh.prog, "zs");
	sh.lp = glGetUniformLocation(sh.prog, "lp");
	return sh;
}

static GLuint make_texture(unsigned seed) {
	unsigned char *px = malloc((size_t)TEX_SIZE * TEX_SIZE * 4);
	unsigned s = seed * 2654435761u + 1u;
	for (int y = 0; y < TEX_SIZE; y++)
		for (int x = 0; x < TEX_SIZE; x++) {
			s = s * 1664525u + 1013904223u;
			unsigned char *p = px + ((size_t)y * TEX_SIZE + x) * 4;
			unsigned char base = (unsigned char)(((x >> 4) ^ (y >> 4)) * 13 + seed * 40);
			p[0] = (unsigned char)(base + (s >> 28));
			p[1] = (unsigned char)(128 + ((x * 3 + y * 5) & 63) + (s >> 29));
			p[2] = (unsigned char)((x + y * 2) >> 3);
			p[3] = 255;
		}
	GLuint t;
	glGenTextures(1, &t);
	glBindTexture(GL_TEXTURE_2D, t);
	glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, TEX_SIZE, TEX_SIZE, 0, GL_RGBA, GL_UNSIGNED_BYTE, px);
	glGenerateMipmap(GL_TEXTURE_2D);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR_MIPMAP_LINEAR);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
	free(px);
	return t;
}

// Upload one 4x4 ASTC void-extent block as a real compressed texture; returns the GL error.
static GLenum astc_upload_check(void) {
	static const unsigned char blk[16] = {0xFC, 0xFD, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF,
										  0xFF, 0xFF, 0x00, 0x80, 0x00, 0x40, 0xFF, 0xFF};
	GLuint t;
	glGenTextures(1, &t);
	glBindTexture(GL_TEXTURE_2D, t);
	while (glGetError() != GL_NO_ERROR) {}
	glCompressedTexImage2D(GL_TEXTURE_2D, 0, 0x93B0 /* COMPRESSED_RGBA_ASTC_4x4_KHR */, 4, 4, 0, 16, blk);
	GLenum e = glGetError();
	glDeleteTextures(1, &t);
	return e;
}

static int cmp_double(const void *a, const void *b) {
	double d = *(const double *)a - *(const double *)b;
	return (d > 0) - (d < 0);
}

static double now_ms(void) {
	return (double)SDL_GetPerformanceCounter() * 1000.0 / (double)SDL_GetPerformanceFrequency();
}

typedef struct {
	const char *name;
	int opaque_pbr; // 1 = heavy shader on the opaque pass, 0 = single-texture shader
	int grid;		// 1 = 100k-triangle grid, 0 = one fullscreen quad, -1 = no opaque pass
	int draws;		// draw calls the opaque pass is split into
	int blend_layers; // extra blended fullscreen single-texture layers (transparency overdraw)
} Workload;

int main(int argc, char **argv) {
	double budget_ms = argc > 1 ? atof(argv[1]) : 2500.0;
	if (SDL_Init(SDL_INIT_VIDEO) != 0) {
		fprintf(stderr, "SDL_Init: %s\n", SDL_GetError());
		return 1;
	}
	SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, SDL_GL_CONTEXT_PROFILE_ES);
	SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 3);
	SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 0);
	SDL_GL_SetAttribute(SDL_GL_DEPTH_SIZE, 0);
	SDL_Window *win = SDL_CreateWindow("gpubench", 0, 0, 1024, 768, SDL_WINDOW_OPENGL | SDL_WINDOW_FULLSCREEN);
	if (!win) {
		fprintf(stderr, "SDL_CreateWindow: %s\n", SDL_GetError());
		return 1;
	}
	SDL_GLContext ctx = SDL_GL_CreateContext(win);
	if (!ctx) {
		fprintf(stderr, "SDL_GL_CreateContext: %s\n", SDL_GetError());
		return 1;
	}
	int sw_rc = SDL_GL_SetSwapInterval(0);
	int win_w, win_h;
	SDL_GL_GetDrawableSize(win, &win_w, &win_h);

	GLint max_tex = 0;
	glGetIntegerv(GL_MAX_TEXTURE_SIZE, &max_tex);
	printf("INFO video_driver=%s drawable=%dx%d swap_interval0_rc=%d swap_interval=%d\n", SDL_GetCurrentVideoDriver(),
		   win_w, win_h, sw_rc, SDL_GL_GetSwapInterval());
	printf("INFO renderer=%s\nINFO version=%s\nINFO max_texture=%d\n", glGetString(GL_RENDERER),
		   glGetString(GL_VERSION), max_tex);
	printf("INFO astc_4x4_upload_glerror=0x%04x\n", astc_upload_check());

	Shader sh_tex = make_shader(FS_TEX), sh_pbr = make_shader(FS_PBR);
	for (int i = 0; i < 4; i++) {
		glActiveTexture(GL_TEXTURE0 + i);
		make_texture((unsigned)i + 1);
	}

	// Geometry: fullscreen quad followed by the grid, one interleaved VBO (x,y,z,u,v), 32-bit indices.
	int gv = (GRID + 1) * (GRID + 1), gi = GRID * GRID * 6;
	float *vb = malloc(sizeof(float) * 5 * (size_t)(4 + gv));
	unsigned *ib = malloc(sizeof(unsigned) * (size_t)(6 + gi));
	static const float quad[20] = {-1, -1, 0, 0, 0, 1, -1, 0, 1, 0, 1, 1, 0, 1, 1, -1, 1, 0, 0, 1};
	memcpy(vb, quad, sizeof quad);
	static const unsigned qi[6] = {0, 1, 2, 0, 2, 3};
	memcpy(ib, qi, sizeof qi);
	for (int y = 0; y <= GRID; y++)
		for (int x = 0; x <= GRID; x++) {
			float *v = vb + 5 * (4 + y * (GRID + 1) + x);
			float u = (float)x / GRID, w = (float)y / GRID;
			v[0] = u * 2 - 1;
			v[1] = w * 2 - 1;
			v[2] = 0.3f * sinf(u * 9.0f) * cosf(w * 7.0f);
			v[3] = u;
			v[4] = w;
		}
	for (int y = 0, k = 6; y < GRID; y++)
		for (int x = 0; x < GRID; x++) {
			unsigned a = 4 + (unsigned)(y * (GRID + 1) + x), b = a + 1, c = a + GRID + 1, d = c + 1;
			ib[k++] = a; ib[k++] = b; ib[k++] = d;
			ib[k++] = a; ib[k++] = d; ib[k++] = c;
		}
	GLuint vao, vbo, ibo;
	glGenVertexArrays(1, &vao);
	glBindVertexArray(vao);
	glGenBuffers(1, &vbo);
	glBindBuffer(GL_ARRAY_BUFFER, vbo);
	glBufferData(GL_ARRAY_BUFFER, (GLsizeiptr)(sizeof(float) * 5 * (size_t)(4 + gv)), vb, GL_STATIC_DRAW);
	glGenBuffers(1, &ibo);
	glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, ibo);
	glBufferData(GL_ELEMENT_ARRAY_BUFFER, (GLsizeiptr)(sizeof(unsigned) * (size_t)(6 + gi)), ib, GL_STATIC_DRAW);
	glEnableVertexAttribArray(0);
	glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, 20, (void *)0);
	glEnableVertexAttribArray(1);
	glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, 20, (void *)12);
	free(vb);
	free(ib);

	static const int res[][2] = {{1024, 768}, {768, 576}, {640, 480}, {512, 384}};
	static const Workload wl[] = {
		{"clear", 0, -1, 0, 0},			  // FBO clear + upscale only: floor cost of the pipeline
		{"tex1_fill", 0, 0, 1, 0},		  // one textured layer
		{"pbr_fill", 1, 0, 1, 0},		  // one heavy-shaded layer, no geometry cost
		{"geom_100k_400dc", 0, 1, 400, 0}, // vertex + draw-call cost with a trivial pixel shader
		{"scene_proxy", 1, 1, 400, 2},	  // heavy shading + 100k tris + 400 draws + 2 blended layers
		{"draws_2000", 0, 1, 2000, 0},	  // driver/CPU draw-call overhead
	};
	static const float lights[12] = {4, 3, 6, 40, -5, -2, 5, 30, 0, 6, 3, 25};
	static double samples[4096];

	for (size_t r = 0; r < sizeof res / sizeof res[0]; r++) {
		int w = res[r][0], h = res[r][1];
		GLuint fbo, color, depth;
		glActiveTexture(GL_TEXTURE7);
		glGenTextures(1, &color);
		glBindTexture(GL_TEXTURE_2D, color);
		glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA8, w, h);
		glGenRenderbuffers(1, &depth);
		glBindRenderbuffer(GL_RENDERBUFFER, depth);
		glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH_COMPONENT24, w, h);
		glGenFramebuffers(1, &fbo);
		glBindFramebuffer(GL_FRAMEBUFFER, fbo);
		glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, color, 0);
		glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_RENDERBUFFER, depth);
		if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
			fprintf(stderr, "FBO %dx%d incomplete\n", w, h);
			return 1;
		}

		for (size_t k = 0; k < sizeof wl / sizeof wl[0]; k++) {
			const Workload *q = &wl[k];
			int n = 0, warm = 6;
			double frame_total = 0, t_start = now_ms();
			while (n < 4096) {
				double t0 = now_ms();
				glBindFramebuffer(GL_FRAMEBUFFER, fbo);
				glViewport(0, 0, w, h);
				glClearColor(0.05f, 0.05f, 0.08f, 1);
				glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
				if (q->grid >= 0) {
					const Shader *s = q->opaque_pbr ? &sh_pbr : &sh_tex;
					glUseProgram(s->prog);
					glUniform1f(s->zs, 1.0f);
					if (s->lp >= 0) glUniform4fv(s->lp, 3, lights);
					glEnable(GL_DEPTH_TEST);
					glDisable(GL_BLEND);
					if (q->grid) {
						int per = (GRID * GRID * 2 / q->draws) * 3;
						for (int d = 0; d < q->draws; d++) {
							glUniform4f(s->tint, 0.6f + 0.4f * (float)(d & 7) / 7.0f, 1, 1, 1);
							glDrawElements(GL_TRIANGLES, per, GL_UNSIGNED_INT,
										   (void *)(sizeof(unsigned) * (size_t)(6 + d * per)));
						}
					} else {
						glUniform4f(s->tint, 1, 1, 1, 1);
						glDrawElements(GL_TRIANGLES, 6, GL_UNSIGNED_INT, (void *)0);
					}
				}
				if (q->blend_layers) {
					glUseProgram(sh_tex.prog);
					glUniform1f(sh_tex.zs, 0.0f);
					glUniform4f(sh_tex.tint, 1, 1, 1, 0.25f);
					glDisable(GL_DEPTH_TEST);
					glEnable(GL_BLEND);
					glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
					for (int l = 0; l < q->blend_layers; l++)
						glDrawElements(GL_TRIANGLES, 6, GL_UNSIGNED_INT, (void *)0);
				}
				// Offscreen GPU time: finish while the FBO is still the target, before anything touches the
				// display surface (the display path is paced by the panel and would hide costs under one refresh).
				glFinish();
				double t1 = now_ms();
				glBindFramebuffer(GL_READ_FRAMEBUFFER, fbo);
				glBindFramebuffer(GL_DRAW_FRAMEBUFFER, 0);
				glBlitFramebuffer(0, 0, w, h, 0, 0, win_w, win_h, GL_COLOR_BUFFER_BIT, GL_LINEAR);
				SDL_GL_SwapWindow(win);
				double t2 = now_ms();
				if (warm > 0) {
					warm--;
					t_start = t2;
					continue;
				}
				samples[n++] = t1 - t0;
				frame_total += t2 - t0;
				if (n >= 12 && t2 - t_start >= budget_ms) break;
			}
			double sum = 0;
			for (int i = 0; i < n; i++) sum += samples[i];
			qsort(samples, (size_t)n, sizeof(double), cmp_double);
			double avg = sum / n, p95 = samples[(int)(n * 0.95)], frame = frame_total / n;
			printf("RESULT %-16s %4dx%-4d frames=%-4d offscreen_avg_ms=%7.2f offscreen_p95_ms=%7.2f "
				   "frame_avg_ms=%7.2f frame_fps=%6.1f\n",
				   q->name, w, h, n, avg, p95, frame, 1000.0 / frame);
			fflush(stdout);
		}
		glDeleteFramebuffers(1, &fbo);
		glDeleteRenderbuffers(1, &depth);
		glDeleteTextures(1, &color);
	}
	SDL_GL_DeleteContext(ctx);
	SDL_DestroyWindow(win);
	SDL_Quit();
	return 0;
}
