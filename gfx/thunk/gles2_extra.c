// Hand-written part of libGLESv2.so.2 (included at the end of the generated file).

// libEGL's eglGetProcAddress asks here for gl* names.
LX_EXPORT void *lxgl_proc(const char *name) { return lx_proc_find(lx_procs, sizeof lx_procs / sizeof *lx_procs, name); }

// Implicit sync (dma-bufs have no fences here): once this process has imported a dma-buf into EGL (libEGL calls
// lxgl_implicit_sync), glFlush waits for the GPU, so a buffer handed to KMS or another process after glFlush (what
// wlroots' gles2 renderer does without sync timelines) holds the finished frame.
// shortcut: stalls the CPU for every flush in such processes; upgrade = fences (EGL_ANDROID_native_fence_sync over
// MTLSharedEvent, EGL_ANGLE_metal_shared_event_sync) and DRM syncobj timelines.
static int implicit_sync;
LX_EXPORT void lxgl_implicit_sync(void) { __atomic_store_n(&implicit_sync, 1, __ATOMIC_RELAXED); }
void glFlush(void) {
	if (__atomic_load_n(&implicit_sync, __ATOMIC_RELAXED)) lxh_glFinish();
	else lxh_glFlush();
}

// GL_EXTENSIONS on ES 3+ contexts also names GL_EXT_unpack_subimage: UNPACK_ROW_LENGTH/SKIP_* are core there, but
// ANGLE lists the extension only for ES2, and wlroots' gles2 renderer requires the name (it gets an ES3 context).
// shortcut: glGetStringi(GL_EXTENSIONS, i) does not list it; add it there if a guest enumerates that way and needs it.
#include <pthread.h>
#include <stdlib.h>
void *glGetString(uint32_t name) {
	const char *s = lxh_glGetString(name);
	if (name != 0x1F03 /* GL_EXTENSIONS */ || !s || strstr(s, "GL_EXT_unpack_subimage")) return (void *)s;
	const char *v = lxh_glGetString(0x1F02 /* GL_VERSION */);
	if (!v || strncmp(v, "OpenGL ES ", 10) || v[10] < '3') return (void *)s;
	static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
	static const char *src;
	static char *out;
	pthread_mutex_lock(&lock);
	if (s != src) {  // one per host string (ANGLE keeps its strings for the context's lifetime)
		char *n = malloc(strlen(s) + 32);
		if (n) { strcpy(n, s); strcat(n, *s ? " GL_EXT_unpack_subimage" : "GL_EXT_unpack_subimage"); src = s; out = n; }
	}
	const char *r = s == src ? out : s;
	pthread_mutex_unlock(&lock);
	return (void *)r;
}
