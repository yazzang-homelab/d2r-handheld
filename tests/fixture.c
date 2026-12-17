// Synthetic module used to test tools/nsotool.py and loader/nsoload. It exercises: a host-bound libc import,
// an unresolved function import, an unresolved data import, a weak import, a self-resolved symbol,
// a RELATIVE-relocated pointer in .data, and .bss.
#include <stddef.h>

extern void *memcpy(void *, const void *, size_t);
extern size_t strlen(const char *);
extern long _ZN2nn2os21FixtureUnresolvedCallEv(void);
extern int _ZN2nn2oe17g_FixtureDataFlagE;
extern void fixture_optional_hook(void) __attribute__((weak));

static const char fixture_msg[] = "brick";
const char *fixture_ptr = fixture_msg;
static char fixture_buf[16];

int fixture_main(int mode) {
	if (fixture_optional_hook) fixture_optional_hook();
	memcpy(fixture_buf, fixture_ptr, sizeof fixture_msg);
	int n = (int)strlen(fixture_buf);
	if (mode == 1) return (int)_ZN2nn2os21FixtureUnresolvedCallEv();
	if (mode == 2) return _ZN2nn2oe17g_FixtureDataFlagE;
	return n * 10 + (fixture_buf[0] == 'b');
}
