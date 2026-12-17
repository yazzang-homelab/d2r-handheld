// The GL entry point table; see gl.h.
#include "gl.h"
#include <stdio.h>
#include <string.h>

GlApi gl;

bool gl_load(void *(*lookup)(const char *name)) {
	static const char *const names[GL_FUNCTIONS] = {GL_FUNCTION_NAMES};
	_Static_assert(sizeof(GlApi) == GL_FUNCTIONS * sizeof(void *), "the table is one pointer for each function");
	bool complete = true;
	for (int i = 0; i < GL_FUNCTIONS; i++) {
		void *function = lookup(names[i]);
		// Object and function pointers have the same representation on the targets this runs on.
		memcpy((char *)&gl + (size_t)i * sizeof(void *), &function, sizeof function);
		if (function == NULL && i < GL_CORE_FUNCTIONS) {
			fprintf(stderr, "gl: the driver has no %s\n", names[i]);
			complete = false;
		}
	}
	return complete;
}
