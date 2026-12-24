// Host side of the guest GL/EGL thunks (gfx/thunk, lx_abi.h LX_THREAD_GL): a per-process table of host function
// pointers, filled by name on first use. The guest calls the host function itself, on its own thread and stack,
// with its own argument registers (the thunk did the Linux -> Apple ABI marshalling); nothing here runs per call.
// Like the vDSO (load.c), this is host code reached outside lxk_entry: guest x18 is virtual, so ANGLE may use the
// real one, and a host signal while ANGLE runs is delivered as in guest code (signal.c in_guest_code).
// shortcut: ANGLE runs on the guest's stack (musl threads: 128 KiB by default); switch to a host stack (lx_thread
// pad[0], as lxk_entry does) if deep ANGLE paths (shader translation) overflow it.
#include "lxk.h"
#include <string.h>

static uint64_t missing(void) { return 0; }

static void *resolve(unsigned idx, const char *name);
void *lx_gl_tab[LX_GL_SLOTS] = {[LX_GL_RESOLVE] = (void *)resolve, [LX_GL_MISSING] = (void *)missing};

int lx_gl_used;
static void *resolve(unsigned idx, const char *name) {
	lx_gl_used = 1;
	if (idx < LX_GL_EGL_BASE || idx >= LX_GL_SLOTS) return (void *)missing;
	void *f = NULL;
	if (!strcmp(name, "lxDmabufTexture")) f = (void *)lx_mtl_dmabuf_texture;  // lxk's own (metal.m), LX_GL_LXK_*
	else if (!strcmp(name, "lxRelease")) f = (void *)lx_mtl_release;
	else if (lxk_cfg && lxk_cfg->gl_proc) f = lxk_cfg->gl_proc(name);
	if (!f) {
		LOG("[lxk] gl: no host function %s", name);
		f = (void *)missing;
	}
	__atomic_store_n(&lx_gl_tab[idx], f, __ATOMIC_RELAXED);
	return f;
}
