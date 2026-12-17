// glslcheck [-q] FILE...: compiles GLSL ES shaders with the host driver and links them together when a
// vertex and a fragment shader are both given. The stage comes from a "//! stage NAME" line, or from the
// file name (.vert/.frag/.comp). Exit status 0 only when everything compiled (and linked).
#include "eglctx.h"
#include <GLES3/gl32.h>
#include <stdlib.h>
#include <string.h>

static char *slurp(const char *path) {
	FILE *f = fopen(path, "rb");
	if (!f) return NULL;
	fseek(f, 0, SEEK_END);
	long n = ftell(f);
	rewind(f);
	char *s = malloc((size_t)n + 1);
	if (fread(s, 1, (size_t)n, f) != (size_t)n) return NULL;
	s[n] = 0;
	fclose(f);
	return s;
}

static GLenum stage_of(const char *path, const char *text) {
	const char *m = strstr(text, "//! stage ");
	const char *name = m ? m + 10 : "";
	if (!strncmp(name, "vertex", 6) || strstr(path, ".vert")) return GL_VERTEX_SHADER;
	if (!strncmp(name, "fragment", 8) || strstr(path, ".frag")) return GL_FRAGMENT_SHADER;
	if (!strncmp(name, "compute", 7) || strstr(path, ".comp")) return GL_COMPUTE_SHADER;
	if (!strncmp(name, "geometry", 8) || strstr(path, ".geom")) return GL_GEOMETRY_SHADER;
	return 0;
}

int main(int argc, char **argv) {
	bool quiet = argc > 1 && !strcmp(argv[1], "-q");
	if (!eglctx_open()) return 2;
	if (!quiet) fprintf(stderr, "glslcheck: %s / %s\n", glGetString(GL_RENDERER), glGetString(GL_VERSION));
	int failures = 0;
	GLuint vs = 0, fs = 0;
	for (int i = 1 + quiet; i < argc; i++) {
		char *text = slurp(argv[i]);
		if (!text) { fprintf(stderr, "%s: cannot read\n", argv[i]); failures++; continue; }
		GLenum stage = stage_of(argv[i], text);
		if (!stage) { fprintf(stderr, "%s: unknown stage\n", argv[i]); failures++; continue; }
		GLuint s = glCreateShader(stage);
		const char *source = text;
		while (!strncmp(source, "//! ", 4) && strchr(source, '\n')) source = strchr(source, '\n') + 1;
		glShaderSource(s, 1, &source, NULL);
		glCompileShader(s);
		GLint ok = 0;
		glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
		if (!ok) {
			char log[8192];
			glGetShaderInfoLog(s, sizeof log, NULL, log);
			printf("%s: COMPILE FAILED\n%s\n", argv[i], log);
			failures++;
		} else {
			if (!quiet) printf("%s: ok\n", argv[i]);
			if (stage == GL_VERTEX_SHADER) vs = s;
			if (stage == GL_FRAGMENT_SHADER) fs = s;
		}
		free(text);
	}
	if (vs && fs && !failures) {
		GLuint p = glCreateProgram();
		glAttachShader(p, vs);
		glAttachShader(p, fs);
		glLinkProgram(p);
		GLint ok = 0;
		glGetProgramiv(p, GL_LINK_STATUS, &ok);
		if (!ok) {
			char log[8192];
			glGetProgramInfoLog(p, sizeof log, NULL, log);
			printf("LINK FAILED\n%s\n", log);
			failures++;
		} else if (!quiet) printf("link ok\n");
	}
	return failures ? 1 : 0;
}
