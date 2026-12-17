// Reports what the device's GLES driver offers: version, limits and extensions the renderer depends on.
// Also compiles a shader that uses the constructs translated game shaders rely on.
#ifdef PROBE_PBUFFER
#include "../tools/host/eglctx.h"
#else
#include <SDL2/SDL.h>
#endif
#include <GLES3/gl32.h>
#include <stdio.h>
#include <string.h>

static void limit(const char *name, GLenum what) {
	GLint v = -1;
	glGetIntegerv(what, &v);
	if (glGetError() != GL_NO_ERROR) v = -1;
	printf("LIMIT %s=%d\n", name, v);
}

static void compile(const char *label, GLenum type, const char *source) {
	GLuint s = glCreateShader(type);
	glShaderSource(s, 1, &source, NULL);
	glCompileShader(s);
	GLint ok = 0;
	char log[2048] = "";
	glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
	glGetShaderInfoLog(s, sizeof log, NULL, log);
	printf("COMPILE %s ok=%d %s\n", label, ok, log);
	glDeleteShader(s);
}

#ifdef PROBE_PBUFFER
static int check_pixels(void) {
	const char *src[] = {
		"#version 320 es\nvoid main(){vec2 p=vec2((gl_VertexID<<1)&2,gl_VertexID&2);gl_Position=vec4(p*2.0-1.0,0.0,1.0);}",
		"#version 320 es\nprecision highp float;out vec4 o;void main(){o=vec4(gl_FragCoord.x>8.0?1.0:0.0,gl_FragCoord.y>8.0?1.0:0.0,1.0,1.0);}"};
	GLuint program = glCreateProgram();
	for (int i = 0; i < 2; i++) {
		GLuint shader = glCreateShader(i ? GL_FRAGMENT_SHADER : GL_VERTEX_SHADER);
		glShaderSource(shader, 1, &src[i], NULL);
		glCompileShader(shader);
		glAttachShader(program, shader);
		glDeleteShader(shader);
	}
	glLinkProgram(program);
	GLint linked = 0;
	glGetProgramiv(program, GL_LINK_STATUS, &linked);
	if (!linked) return 2;
	glUseProgram(program);
	glViewport(0, 0, 16, 16);
	glDrawArrays(GL_TRIANGLES, 0, 3);
	GLubyte pixels[16][16][4] = {0};
	glReadPixels(0, 0, 16, 16, GL_RGBA, GL_UNSIGNED_BYTE, pixels);
	int match = 0;
	for (int y = 0; y < 16; y++) for (int x = 0; x < 16; x++) {
		GLubyte *p = pixels[y][x];
		match += p[0] == (x >= 8 ? 255 : 0) && p[1] == (y >= 8 ? 255 : 0) && p[2] == 255;
	}
	GLenum error = glGetError();
	printf("PIXELS match=%d/256 error=%x\n", match, error);
	return match == 256 && error == GL_NO_ERROR ? 0 : 3;
}
#endif

int main(void) {
#ifdef PROBE_PBUFFER
	if (!eglctx_open()) return 1;
#else
	if (SDL_Init(SDL_INIT_VIDEO) != 0) return fprintf(stderr, "SDL_Init: %s\n", SDL_GetError()), 1;
	SDL_Window *win = NULL;
	SDL_GLContext ctx = NULL;
	for (int minor = 2; minor >= 0 && !ctx; minor--) {
		SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, SDL_GL_CONTEXT_PROFILE_ES);
		SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 3);
		SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, minor);
		SDL_GL_SetAttribute(SDL_GL_DEPTH_SIZE, 0);
		win = SDL_CreateWindow("glprobe", 0, 0, 1024, 768, SDL_WINDOW_OPENGL | SDL_WINDOW_FULLSCREEN);
		if (!win) return fprintf(stderr, "SDL_CreateWindow: %s\n", SDL_GetError()), 1;
		ctx = SDL_GL_CreateContext(win);
		if (!ctx) {
			printf("INFO context 3.%d: %s\n", minor, SDL_GetError());
			SDL_DestroyWindow(win);
		}
	}
	if (!ctx) return 1;
#endif
	printf("INFO renderer=%s\nINFO version=%s\nINFO glsl=%s\n", glGetString(GL_RENDERER), glGetString(GL_VERSION),
		   glGetString(GL_SHADING_LANGUAGE_VERSION));
	limit("texture_size", GL_MAX_TEXTURE_SIZE);
	limit("3d_texture_size", GL_MAX_3D_TEXTURE_SIZE);
	limit("array_layers", GL_MAX_ARRAY_TEXTURE_LAYERS);
	limit("color_attachments", GL_MAX_COLOR_ATTACHMENTS);
	limit("draw_buffers", GL_MAX_DRAW_BUFFERS);
	limit("vertex_attribs", GL_MAX_VERTEX_ATTRIBS);
	limit("varying_components", GL_MAX_VARYING_COMPONENTS);
	limit("combined_texture_units", GL_MAX_COMBINED_TEXTURE_IMAGE_UNITS);
	limit("fragment_texture_units", GL_MAX_TEXTURE_IMAGE_UNITS);
	limit("vertex_texture_units", GL_MAX_VERTEX_TEXTURE_IMAGE_UNITS);
	limit("uniform_buffer_bindings", GL_MAX_UNIFORM_BUFFER_BINDINGS);
	limit("vertex_uniform_blocks", GL_MAX_VERTEX_UNIFORM_BLOCKS);
	limit("fragment_uniform_blocks", GL_MAX_FRAGMENT_UNIFORM_BLOCKS);
	limit("uniform_block_size", GL_MAX_UNIFORM_BLOCK_SIZE);
	limit("uniform_offset_alignment", GL_UNIFORM_BUFFER_OFFSET_ALIGNMENT);
	limit("ssbo_bindings", GL_MAX_SHADER_STORAGE_BUFFER_BINDINGS);
	limit("vertex_ssbo", GL_MAX_VERTEX_SHADER_STORAGE_BLOCKS);
	limit("fragment_ssbo", GL_MAX_FRAGMENT_SHADER_STORAGE_BLOCKS);
	limit("compute_ssbo", GL_MAX_COMPUTE_SHADER_STORAGE_BLOCKS);
	limit("ssbo_offset_alignment", GL_SHADER_STORAGE_BUFFER_OFFSET_ALIGNMENT);
	limit("image_units", GL_MAX_IMAGE_UNITS);
	limit("fragment_image_uniforms", GL_MAX_FRAGMENT_IMAGE_UNIFORMS);
	limit("compute_image_uniforms", GL_MAX_COMPUTE_IMAGE_UNIFORMS);
	limit("compute_texture_units", GL_MAX_COMPUTE_TEXTURE_IMAGE_UNITS);
	limit("samples", GL_MAX_SAMPLES);
	limit("elements_vertices", GL_MAX_ELEMENTS_VERTICES);
	GLint n = 0;
	glGetIntegerv(GL_NUM_EXTENSIONS, &n);
	printf("EXT");
	for (GLint i = 0; i < n; i++) printf(" %s", glGetStringi(GL_EXTENSIONS, (GLuint)i));
	printf("\n");
	glGetIntegerv(GL_NUM_COMPRESSED_TEXTURE_FORMATS, &n);
	GLint formats[256];
	if (n > 256) n = 256;
	glGetIntegerv(GL_COMPRESSED_TEXTURE_FORMATS, formats);
	printf("COMPRESSED");
	for (GLint i = 0; i < n; i++) printf(" %x", formats[i]);
	printf("\n");
	compile("dispatch-loop", GL_FRAGMENT_SHADER,
			"#version 320 es\nprecision highp float; precision highp int;\n"
			"layout(std140) uniform cb3 { uvec4 c3[16]; };\n"
			"layout(std430, binding=0) readonly buffer sb0 { uint s0[]; };\n"
			"uniform highp sampler2D t0; uniform highp sampler2DArray t1; uniform highp samplerCubeArray t2;\n"
			"layout(location=0) in vec4 a0; layout(location=1) flat in vec4 a1; layout(location=0) out vec4 o0;\n"
			"void main(){ uint r0=floatBitsToUint(a0.x), r1=c3[1].y, pc=0u; bool p0=false;\n"
			" for(;;){ switch(pc){ case 0u: r0+=r1; p0=r0>5u; if(p0){pc=2u;break;} /*fall*/\n"
			" case 1u: r1=s0[r0&3u]; r0=floatBitsToUint(texture(t0,a0.xy).x+textureLod(t1,a0.xyz,0.0).y+texelFetch(t0,ivec2(1),0).x);\n"
			" case 2u: o0=vec4(uintBitsToFloat(r0),float(bitCount(r1)),fma(a0.x,a0.y,a0.z),float(findMSB(r1))); return; default: discard; } } }\n");
	compile("compute", GL_COMPUTE_SHADER,
			"#version 320 es\nprecision highp float; precision highp int;\n"
			"layout(local_size_x=8,local_size_y=8) in;\n"
			"layout(std430, binding=0) buffer sb0 { uint s0[]; };\n"
			"layout(rgba16f, binding=0) writeonly uniform highp image2D i0;\n"
			"void main(){ s0[gl_GlobalInvocationID.x]=1u; imageStore(i0, ivec2(gl_GlobalInvocationID.xy), vec4(1.0)); }\n");
#ifndef PROBE_PBUFFER
	SDL_GL_DeleteContext(ctx);
	SDL_DestroyWindow(win);
	SDL_Quit();
#else
	return check_pixels();
#endif
	return 0;
}
