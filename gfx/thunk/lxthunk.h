// Guest side of the GL/EGL thunks (included by the generated libEGL.c / libGLESv2.c; see gfx/thunkgen/thunkgen.py).
// Runs only under lxk on Darwin (iOS app/extension, macOS CI): it reads lxk's lx_thread through the TSD slot.
#ifndef LXTHUNK_H
#define LXTHUNK_H
#include <stdint.h>
#include <string.h>
#include "lx_abi.h"

#define LX_EXPORT __attribute__((visibility("default")))

// lxk's per-process host function table (lx_abi.h LX_THREAD_GL). Read on every call, never cached: a forked child
// is a new host process (ANGLE at another address) that inherits this library's memory.
static inline void **lx_gl_tab(void) {
	uint64_t *tsd;
	__asm__("mrs %0, tpidrro_el0" : "=r"(tsd));
	return (void **)((uint64_t *)tsd[LX_IOS_TSD_SLOT])[LX_THREAD_GL / 8];
}

static inline void *lx_fn(unsigned idx, const char *name) {
	void **t = lx_gl_tab();
	void *f = __atomic_load_n(&t[idx], __ATOMIC_RELAXED);
	return f ? f : ((void *(*)(unsigned, const char *))t[LX_GL_RESOLVE])(idx, name);
}

struct lx_proc { const char *name; void *fn; unsigned idx; };

// eglGetProcAddress: our (guest) entry point for `name`, NULL if unknown here or missing in the host.
static void *lx_proc_find(const struct lx_proc *p, size_t n, const char *name) {
	size_t lo = 0, hi = n;
	while (lo < hi) {
		size_t m = (lo + hi) / 2;
		int c = strcmp(name, p[m].name);
		if (!c) return lx_fn(p[m].idx, name) == lx_gl_tab()[LX_GL_MISSING] ? NULL : p[m].fn;
		if (c < 0) hi = m; else lo = m + 1;
	}
	return NULL;
}
#endif
