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
// It also always names GL_OES_EGL_image_external: wlroots loads glEGLImageTargetTexture2DOES only with it, and without
// that it cannot texture from client dma-bufs (Wayland EGL windows, M6 phase 2b). ANGLE's own is enabled when it is
// requestable (GL_ANGLE_request_extension); otherwise the name is ours: our dma-bufs are never external-only, so
// GL_TEXTURE_2D works for them, and glShaderSource turns samplerExternalOES into sampler2D (wlroots compiles an
// external-texture shader when it sees the name).
// shortcut: with the fake name, GL_TEXTURE_EXTERNAL_OES binds fail in ANGLE; glGetStringi(GL_EXTENSIONS, i) lists
// neither addition. Upgrade if a guest needs real external textures or enumerates that way.
#include <pthread.h>
#include <stdlib.h>
static int has_ext(const char *s, const char *e) {  // e as a whole name in the space-separated list s
	size_t n = strlen(e);
	for (const char *p = s; (p = strstr(p, e)); p += n)
		if ((p == s || p[-1] == ' ') && (!p[n] || p[n] == ' ')) return 1;
	return 0;
}
static int fake_external;
void *glGetString(uint32_t name) {
	const char *s = lxh_glGetString(name);
	if (name != 0x1F03 /* GL_EXTENSIONS */ || !s) return (void *)s;
	const char *rq;  // GL_REQUESTABLE_EXTENSIONS_ANGLE: requesting anything else would leave a GL error behind
	if (!has_ext(s, "GL_OES_EGL_image_external") && has_ext(s, "GL_ANGLE_request_extension") &&
	    (rq = lxh_glGetString(0x93A8)) && has_ext(rq, "GL_OES_EGL_image_external")) {
		((void (*)(const char *))lx_fn(LX_GL_LXK_REQUEST_EXT, "glRequestExtensionANGLE"))("GL_OES_EGL_image_external");
		s = lxh_glGetString(name);
	}
	const char *v = lxh_glGetString(0x1F02 /* GL_VERSION */);
	int unpack = !has_ext(s, "GL_EXT_unpack_subimage") && v && !strncmp(v, "OpenGL ES ", 10) && v[10] >= '3';
	int ext = !has_ext(s, "GL_OES_EGL_image_external");
	if (ext) __atomic_store_n(&fake_external, 1, __ATOMIC_RELAXED);
	if (!unpack && !ext) return (void *)s;
	static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
	static const char *src;
	static char *out;
	pthread_mutex_lock(&lock);
	if (s != src) {  // one per host string (ANGLE keeps its strings for the context's lifetime)
		char *n = malloc(strlen(s) + 64);
		if (n) {
			strcpy(n, s);
			if (unpack) strcat(n, " GL_EXT_unpack_subimage");
			if (ext) strcat(n, " GL_OES_EGL_image_external");
			src = s; out = n + (*s ? 0 : 1);
		}
	}
	const char *r = s == src ? out : s;
	pthread_mutex_unlock(&lock);
	return (void *)r;
}

// With the fake GL_OES_EGL_image_external: "#extension GL_OES_EGL_image_external..." lines become blank and
// samplerExternalOES becomes sampler2D (same length, padded), in a copy passed as one string.
void glShaderSource(uint32_t shader, int32_t count, void *string, void *length) {
	const char *const *str = string;
	const int32_t *len = length;
	if (!__atomic_load_n(&fake_external, __ATOMIC_RELAXED) || count <= 0 || !str) {
		lxh_glShaderSource(shader, count, string, length);
		return;
	}
	size_t total = 0;
	for (int32_t i = 0; i < count; i++) total += len && len[i] >= 0 ? (size_t)len[i] : strlen(str[i]);
	char *src = malloc(total + 1), *p;
	if (!src) { lxh_glShaderSource(shader, count, string, length); return; }
	total = 0;
	for (int32_t i = 0; i < count; i++) {
		size_t k = len && len[i] >= 0 ? (size_t)len[i] : strlen(str[i]);
		memcpy(src + total, str[i], k);
		total += k;
	}
	src[total] = 0;
	for (p = src; (p = strstr(p, "samplerExternalOES")); p += 18) memcpy(p, "sampler2D         ", 18);
	for (p = src; (p = strstr(p, "GL_OES_EGL_image_external"));) {
		char *b = p;
		while (b > src && b[-1] != '\n') b--;
		char *e = strchr(p, '\n');
		if (!e) e = src + total;
		if (!strncmp(b + strspn(b, " \t"), "#extension", 10)) memset(b, ' ', (size_t)(e - b));
		p = e;
	}
	const char *one = src;
	lxh_glShaderSource(shader, 1, &one, NULL);
	free(src);
}
