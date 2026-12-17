// Wayland window surfaces in libEGL.so.1 (ARCHITECTURE §6 "Window surfaces for Wayland clients"; included by
// egl_extra.c). The app renders into an ANGLE pbuffer of the window's size (ANGLE has no surface over our
// buffers); eglSwapBuffers blits it, y-flipped, into one of up to 3 DRM dumb buffers bound as dma-buf EGLImage FBOs
// (the compositor's path, egl_extra.c), waits for the GPU and hands that buffer to the compositor as a
// zwp_linux_dmabuf_v1 wl_buffer over the app's own wl_display. The compositor imports the same file pages: no CPU
// copy anywhere. libwayland-client is the app's (dlopen by name: a Wayland app has it loaded; libEGL itself does not
// depend on it). wl_egl_window is libwayland-egl's struct (Alpine's wayland-libs-egl, ABI version 3).
// Each surface has its own event queue (frame callbacks, buffer releases), dispatched only by the thread that swaps.
#include <dlfcn.h>
#include <fcntl.h>
#include <stdlib.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include <stdio.h>
// LXEGL_DEBUG=1: why a window surface was not made or a swap did not present, on stderr
#define DBG(...) do { static int on = -1; if (on < 0) on = getenv("LXEGL_DEBUG") != NULL; \
	if (on) fprintf(stderr, "lxegl: " __VA_ARGS__); } while (0)

#define EGL_PLATFORM_WAYLAND_KHR 0x31D8
#define EGL_ALPHA_SIZE 0x3021
#define EGL_DRAW 0x3059
#define EGL_READ 0x305A

// GLES (libGLESv2.so.2, ours), called through its own table (lxgl_proc): by plain name the dynamic linker may bind
// them to another library's GL symbols loaded first (in GNOME Settings they were no-ops: blank windows)
void *lxgl_proc(const char *name);
#define GL(f) (*({ static __typeof__(&f) p_; if (!p_) p_ = (__typeof__(&f))lxgl_proc(#f); p_; }))
void glGetIntegerv(uint32_t, int32_t *);
uint8_t glIsEnabled(uint32_t);
void glEnable(uint32_t);
void glDisable(uint32_t);
void glGenFramebuffers(int32_t, uint32_t *);
void glDeleteFramebuffers(int32_t, const uint32_t *);
void glBindFramebuffer(uint32_t, uint32_t);
void glGenRenderbuffers(int32_t, uint32_t *);
void glDeleteRenderbuffers(int32_t, const uint32_t *);
void glBindRenderbuffer(uint32_t, uint32_t);
void glFramebufferRenderbuffer(uint32_t, uint32_t, uint32_t, uint32_t);
void glEGLImageTargetRenderbufferStorageOES(uint32_t, void *);
void glBlitFramebuffer(int32_t, int32_t, int32_t, int32_t, int32_t, int32_t, int32_t, int32_t, uint32_t, uint32_t);
void glFinish(void);

// libwayland-client's ABI (wayland-util.h / wayland-client-core.h)
struct wl_message { const char *name, *signature; const struct wl_interface **types; };
struct wl_interface { const char *name; int version, method_count; const struct wl_message *methods;
                      int event_count; const struct wl_message *events; };
struct wl_egl_window {  // wayland-egl-backend.h, WL_EGL_WINDOW_VERSION 3
	const intptr_t version;
	int width, height, dx, dy, attached_width, attached_height;
	void *driver_private;
	void (*resize_callback)(struct wl_egl_window *, void *);
	void (*destroy_window_callback)(void *);
	void *surface;
};
static struct {
	void *(*marshal)(void *, uint32_t, const struct wl_interface *, uint32_t, uint32_t, ...);  // wl_proxy_marshal_flags
	int (*add_listener)(void *, void *, void *);
	void (*destroy)(void *);
	void *(*wrapper)(void *);
	void (*wrapper_destroy)(void *);
	void (*set_queue)(void *, void *);
	uint32_t (*version)(void *);
	void *(*queue)(void *);
	void (*queue_destroy)(void *);
	int (*roundtrip)(void *, void *);
	int (*dispatch)(void *, void *);
	int (*flush)(void *);
	const struct wl_interface *display_if, *registry_if, *callback_if, *buffer_if;
} wl;

// zwp_linux_dmabuf_v1 / zwp_linux_buffer_params_v1, version 3 (wayland-protocols linux-dmabuf-v1.xml); the types
// arrays are filled in when wl_buffer_interface is known
static const struct wl_interface params_if;
static const struct wl_interface *t_params[] = {&params_if};
static const struct wl_interface *t_create[6], *t_created[1], *t_none[6];
static const struct wl_message dmabuf_req[] = {{"destroy", "", NULL}, {"create_params", "n", t_params}};
static const struct wl_message dmabuf_ev[] = {{"format", "u", t_none}, {"modifier", "3uuu", t_none}};
static const struct wl_interface dmabuf_if = {"zwp_linux_dmabuf_v1", 3, 2, dmabuf_req, 2, dmabuf_ev};
static const struct wl_message params_req[] = {{"destroy", "", NULL}, {"add", "huuuuu", t_none},
                                               {"create", "iiuu", t_none}, {"create_immed", "2niiuu", t_create}};
static const struct wl_message params_ev[] = {{"created", "n", t_created}, {"failed", "", NULL}};
static const struct wl_interface params_if = {"zwp_linux_buffer_params_v1", 3, 4, params_req, 2, params_ev};

static pthread_mutex_t wl_lock = PTHREAD_MUTEX_INITIALIZER;
// shortcut: one Wayland connection per process (the last one passed to eglGetPlatformDisplay); ANGLE has one Metal
// display per process anyway. Upgrade when an app talks to two compositors.
static void *wl_dmabuf;
static uint32_t dmabuf_ver;
static int drm_fd = -1;

static int wl_load(int noload) {
	if (wl.marshal) return 1;
	void *h = dlopen("libwayland-client.so.0", RTLD_NOW | (noload ? RTLD_NOLOAD : 0));
	if (!h) return 0;
	void *f[] = {dlsym(h, "wl_proxy_marshal_flags"), dlsym(h, "wl_proxy_add_listener"), dlsym(h, "wl_proxy_destroy"),
	             dlsym(h, "wl_proxy_create_wrapper"), dlsym(h, "wl_proxy_wrapper_destroy"),
	             dlsym(h, "wl_proxy_set_queue"), dlsym(h, "wl_proxy_get_version"), dlsym(h, "wl_display_create_queue"),
	             dlsym(h, "wl_event_queue_destroy"), dlsym(h, "wl_display_roundtrip_queue"),
	             dlsym(h, "wl_display_dispatch_queue"), dlsym(h, "wl_display_flush"),
	             dlsym(h, "wl_display_interface"), dlsym(h, "wl_registry_interface"),
	             dlsym(h, "wl_callback_interface"), dlsym(h, "wl_buffer_interface")};
	for (size_t i = 0; i < sizeof f / sizeof *f; i++)
		if (!f[i]) return 0;  // libwayland older than 1.20 (no wl_proxy_marshal_flags)
	pthread_mutex_lock(&wl_lock);
	t_create[0] = t_created[0] = f[15];
	memcpy(&wl.add_listener, f + 1, sizeof f - sizeof *f);  // same order as the struct
	__atomic_store_n(&wl.marshal, f[0], __ATOMIC_RELEASE);
	pthread_mutex_unlock(&wl_lock);
	return 1;
}

// eglGetDisplay(native): a wl_display starts with &wl_display_interface (mesa's platform detection does the same)
static int is_wl_display(void *native) {
	return native && wl_load(1) && *(void **)native == (void *)wl.display_if;
}

static void reg_global(void *data, void *reg, uint32_t name, const char *iface, uint32_t ver) {
	if (strcmp(iface, "zwp_linux_dmabuf_v1") || ver < 2 || wl_dmabuf) return;  // create_immed is version 2
	dmabuf_ver = ver < 3 ? ver : 3;
	wl_dmabuf = wl.marshal(reg, 0, &dmabuf_if, dmabuf_ver, 0, name, dmabuf_if.name, dmabuf_ver, NULL);
}
static void reg_remove(void *data, void *reg, uint32_t name) {}

// The compositor's linux-dmabuf global, bound once on a private queue (its format events are ignored: our four
// formats are what wlroots imports through this libEGL).
static int wl_setup(void) {
	pthread_mutex_lock(&wl_lock);
	if (!wl_dmabuf && wl_dpy) {
		void *q = wl.queue(wl_dpy), *d = wl.wrapper(wl_dpy);
		wl.set_queue(d, q);
		void *reg = wl.marshal(d, 1, wl.registry_if, 1, 0, NULL);  // wl_display.get_registry
		static void (*const listener[])(void) = {(void (*)(void))reg_global, (void (*)(void))reg_remove};
		wl.add_listener(reg, (void *)listener, NULL);
		wl.roundtrip(wl_dpy, q);
		wl.destroy(reg);
		wl.wrapper_destroy(d);
		if (wl_dmabuf) wl.set_queue(wl_dmabuf, NULL);  // the default queue: never dispatched by us, events dropped
		wl.queue_destroy(q);
	}
	if (drm_fd < 0) drm_fd = open("/dev/dri/card0", O_RDWR | O_CLOEXEC);
	int ok = wl_dmabuf && drm_fd >= 0;
	pthread_mutex_unlock(&wl_lock);
	return ok;
}

#define NBUF 3
struct wlbuf {
	void *wlb, *img, *ctx;  // wl_buffer, EGLImage, the GL context owning rb/fbo
	uint32_t w, h, rb, fbo;
	int busy;               // attached, not released by the compositor yet
};
struct wlsurf {
	struct wl_egl_window *win;  // NULL once the app destroyed it
	void *dpy, *config, *pb;    // ANGLE display, config, the pbuffer the app renders into
	void *queue, *surf, *dmabuf, *frame;  // surf/dmabuf: wrappers on queue; frame: pending frame callback
	uint32_t fourcc;
	int interval, resized;
	struct wlbuf b[NBUF];
};
#define NSURF 64
static struct wlsurf *surfs[NSURF];

static struct wlsurf *find(void *h, int by_pb) {  // ours: the handle the app holds, or its current pbuffer
	struct wlsurf *r = NULL;
	if (!h) return NULL;
	pthread_mutex_lock(&wl_lock);
	for (int i = 0; i < NSURF && !r; i++)
		if (surfs[i] && (by_pb ? surfs[i]->pb == h : surfs[i] == h)) r = surfs[i];
	pthread_mutex_unlock(&wl_lock);
	return r;
}

static void *new_pbuffer(struct wlsurf *s) {
	int32_t w = s->win && s->win->width > 0 ? s->win->width : 1, h = s->win && s->win->height > 0 ? s->win->height : 1;
	const int32_t a[] = {EGL_WIDTH, w, EGL_HEIGHT, h, EGL_NONE};
	return lxh_eglCreatePbufferSurface(s->dpy, s->config, (void *)a);
}

// wl_egl_window_resize: the new size takes effect at once if the surface is current on this thread (apps resize
// before drawing the frame), else at the next eglMakeCurrent or after the next swap.
static void apply_resize(struct wlsurf *s) {
	if (!s->resized || !s->win) return;
	int32_t w = 0, h = 0;
	lxh_eglQuerySurface(s->dpy, s->pb, EGL_WIDTH, &w);
	lxh_eglQuerySurface(s->dpy, s->pb, EGL_HEIGHT, &h);
	s->resized = 0;
	if (w == s->win->width && h == s->win->height) return;  // same size: keep the contents
	void *cur_d = lxh_eglGetCurrentSurface(EGL_DRAW), *cur_r = lxh_eglGetCurrentSurface(EGL_READ);
	void *old = s->pb, *pb = new_pbuffer(s);
	if (!pb) return;  // keep the old size
	s->pb = pb;
	if (cur_d == old || cur_r == old)
		lxh_eglMakeCurrent(s->dpy, cur_d == old ? pb : cur_d, cur_r == old ? pb : cur_r, lxh_eglGetCurrentContext());
	lxh_eglDestroySurface(s->dpy, old);
}
static void win_resized(struct wl_egl_window *win, void *data) {
	struct wlsurf *s = data;
	s->resized = 1;
	if (lxh_eglGetCurrentSurface(EGL_DRAW) == s->pb) apply_resize(s);
}
static void win_destroyed(void *data) { ((struct wlsurf *)data)->win = NULL; }

static void buf_release(void *data, void *wlb) { ((struct wlbuf *)data)->busy = 0; }
static void frame_done(void *data, void *cb, uint32_t t) {
	struct wlsurf *s = data;
	wl.destroy(cb);
	s->frame = NULL;
}

// GL objects belong to b->ctx: deleted with it current (made current surfaceless for a moment if it is not; if it is
// current on another thread that fails and they leak until the context goes).
static void buf_free(struct wlsurf *s, struct wlbuf *b) {
	if (b->wlb) wl.marshal(b->wlb, 0, NULL, 1, 1 /* WL_MARSHAL_FLAG_DESTROY */);  // wl_buffer.destroy
	if (b->ctx) {
		void *c = lxh_eglGetCurrentContext(), *dd = lxh_eglGetCurrentSurface(EGL_DRAW), *dr = lxh_eglGetCurrentSurface(EGL_READ);
		void *cd = lxh_eglGetCurrentDisplay();
		if (c == b->ctx || lxh_eglMakeCurrent(s->dpy, NULL, NULL, b->ctx)) {
			GL(glDeleteFramebuffers)(1, &b->fbo);
			GL(glDeleteRenderbuffers)(1, &b->rb);
			if (c != b->ctx) lxh_eglMakeCurrent(cd ? cd : s->dpy, dd, dr, c);
		}
	}
	if (b->img) eglDestroyImageKHR(s->dpy, b->img);
	*b = (struct wlbuf){0};
}

// A dumb buffer on card0 -> dma-buf fd -> EGLImage (zero-copy Metal texture) + wl_buffer (create_immed).
static int buf_alloc(struct wlsurf *s, struct wlbuf *b, uint32_t w, uint32_t h) {
	struct { uint32_t h, w, bpp, flags, handle, pitch; uint64_t size; } c = {h, w, 32, 0, 0, 0, 0};
	if (ioctl(drm_fd, 0xC02064B2 /* DRM_IOCTL_MODE_CREATE_DUMB */, &c)) return 0;
	struct { uint32_t handle, flags; int32_t fd; } p = {c.handle, 02000000 | 02 /* DRM_CLOEXEC | DRM_RDWR */, -1};
	int r = ioctl(drm_fd, 0xC00C642D /* DRM_IOCTL_PRIME_HANDLE_TO_FD */, &p);
	ioctl(drm_fd, 0xC00464B4 /* DRM_IOCTL_MODE_DESTROY_DUMB */, &c.handle);  // the dma-buf keeps the file
	if (r) return 0;
	const int32_t ia[] = {EGL_WIDTH, (int32_t)w, EGL_HEIGHT, (int32_t)h, EGL_LINUX_DRM_FOURCC_EXT, (int32_t)s->fourcc,
	                      EGL_DMA_BUF_PLANE0_FD_EXT, p.fd, EGL_DMA_BUF_PLANE0_OFFSET_EXT, 0,
	                      EGL_DMA_BUF_PLANE0_PITCH_EXT, (int32_t)c.pitch, EGL_NONE};
	*b = (struct wlbuf){.w = w, .h = h, .img = dmabuf_image(s->dpy, ia, 0)};
	if (b->img) {
		void *par = wl.marshal(s->dmabuf, 1, &params_if, dmabuf_ver, 0, NULL);  // create_params
		wl.marshal(par, 1, NULL, dmabuf_ver, 0, p.fd, 0, 0, c.pitch, 0, 0);    // add(fd, plane 0, offset 0, LINEAR)
		b->wlb = wl.marshal(par, 3, wl.buffer_if, dmabuf_ver, 0, NULL, (int32_t)w, (int32_t)h, s->fourcc, 0);
		wl.marshal(par, 0, NULL, dmabuf_ver, 1);  // destroy
		static void (*const listener[])(void) = {(void (*)(void))buf_release};
		wl.add_listener(b->wlb, (void *)listener, b);
	}
	close(p.fd);  // the EGLImage maps the file, the wl_buffer request carried a dup
	return b->img != NULL;
}

// The renderbuffer + FBO over the buffer's EGLImage, in the current context.
static int buf_fbo(struct wlsurf *s, struct wlbuf *b, void *ctx) {
	if (b->ctx == ctx) return 1;
	if (b->ctx) {  // another context drew the last frame: start over with a new buffer
		uint32_t w = b->w, h = b->h;
		buf_free(s, b);
		if (!buf_alloc(s, b, w, h)) return 0;
	}
	int32_t rb_old;
	GL(glGetIntegerv)(0x8CA7 /* GL_RENDERBUFFER_BINDING */, &rb_old);
	GL(glGenRenderbuffers)(1, &b->rb);
	GL(glBindRenderbuffer)(0x8D41 /* GL_RENDERBUFFER */, b->rb);
	GL(glEGLImageTargetRenderbufferStorageOES)(0x8D41, b->img);
	GL(glBindRenderbuffer)(0x8D41, (uint32_t)rb_old);
	GL(glGenFramebuffers)(1, &b->fbo);
	b->ctx = ctx;  // the draw binding is restored by the caller
	GL(glBindFramebuffer)(0x8CA9 /* GL_DRAW_FRAMEBUFFER */, b->fbo);
	GL(glFramebufferRenderbuffer)(0x8CA9, 0x8CE0 /* GL_COLOR_ATTACHMENT0 */, 0x8D41, b->rb);
	return 1;
}

static void destroy_window(struct wlsurf *s);
static void *create_window(void *dpy, void *config, void *native) {
	struct wl_egl_window *win = native;
	if (!win || win->version < 3 || win->driver_private || !win->surface || !wl_load(0) || !wl_setup()) {
		DBG("no window surface (win %p version %ld private %p)\n", (void *)win, win ? (long)win->version : 0L,
		    win ? win->driver_private : NULL);
		return NULL;
	}
	DBG("window surface for wl_egl_window %p (%dx%d)\n", (void *)win, win->width, win->height);
	struct wlsurf *s = calloc(1, sizeof *s);
	if (!s) return NULL;
	int32_t alpha = 0;
	lxh_eglGetConfigAttrib(dpy, config, EGL_ALPHA_SIZE, &alpha);
	*s = (struct wlsurf){.win = win, .dpy = dpy, .config = config, .interval = 1,
	                     .fourcc = alpha ? FOURCC('A', 'R', '2', '4') : FOURCC('X', 'R', '2', '4')};
	if (!(s->pb = new_pbuffer(s))) { free(s); return NULL; }
	s->queue = wl.queue(wl_dpy);
	s->surf = wl.wrapper(win->surface);
	s->dmabuf = wl.wrapper(wl_dmabuf);
	wl.set_queue(s->surf, s->queue);
	wl.set_queue(s->dmabuf, s->queue);
	pthread_mutex_lock(&wl_lock);
	int i = 0;
	while (i < NSURF && surfs[i]) i++;
	if (i < NSURF) surfs[i] = s;
	pthread_mutex_unlock(&wl_lock);
	if (i == NSURF) { destroy_window(s); return NULL; }  // shortcut: 64 window surfaces per process
	win->driver_private = s;
	win->resize_callback = win_resized;
	win->destroy_window_callback = win_destroyed;
	return s;
}

static void destroy_window(struct wlsurf *s) {
	pthread_mutex_lock(&wl_lock);
	for (int i = 0; i < NSURF; i++)
		if (surfs[i] == s) surfs[i] = NULL;
	pthread_mutex_unlock(&wl_lock);
	if (s->win) s->win->driver_private = NULL, s->win->resize_callback = NULL, s->win->destroy_window_callback = NULL;
	for (int i = 0; i < NBUF; i++) buf_free(s, &s->b[i]);
	if (s->frame) wl.destroy(s->frame);
	if (s->surf) wl.wrapper_destroy(s->surf);
	if (s->dmabuf) wl.wrapper_destroy(s->dmabuf);
	if (s->queue) wl.queue_destroy(s->queue);
	lxh_eglDestroySurface(s->dpy, s->pb);
	free(s);
}

// eglSwapBuffers(WithDamage): rects are x, y, w, h in GL coordinates (origin bottom left).
static uint32_t swap_window(struct wlsurf *s, const int32_t *rects, int32_t n) {
	void *ctx = lxh_eglGetCurrentContext();
	if (!s->win || !ctx || lxh_eglGetCurrentSurface(EGL_DRAW) != s->pb) {
		DBG("swap skipped: win %p ctx %p current %p pb %p\n", (void *)s->win, ctx, lxh_eglGetCurrentSurface(EGL_DRAW), s->pb);
		return 0;
	}
	int32_t w = 0, h = 0;
	lxh_eglQuerySurface(s->dpy, s->pb, EGL_WIDTH, &w);
	lxh_eglQuerySurface(s->dpy, s->pb, EGL_HEIGHT, &h);
	// throttle: the frame callback of the last swap (vsync), then a buffer the compositor released
	while (s->interval > 0 && s->frame)
		if (wl.dispatch(wl_dpy, s->queue) < 0) return 0;
	struct wlbuf *b = NULL;
	for (;;) {
		for (int i = 0; i < NBUF; i++)
			if (s->b[i].img && !s->b[i].busy && (s->b[i].w != (uint32_t)w || s->b[i].h != (uint32_t)h))
				buf_free(s, &s->b[i]);  // the old size
		for (int i = 0; i < NBUF && !b; i++)
			if (s->b[i].img && !s->b[i].busy) b = &s->b[i];
		for (int i = 0; i < NBUF && !b; i++)
			if (!s->b[i].img) {
				if (!buf_alloc(s, &s->b[i], (uint32_t)w, (uint32_t)h)) { buf_free(s, &s->b[i]); return 0; }
				b = &s->b[i];
			}
		if (b) break;
		if (wl.dispatch(wl_dpy, s->queue) < 0) return 0;
	}
	int32_t rd, dr;
	GL(glGetIntegerv)(0x8CAA /* GL_READ_FRAMEBUFFER_BINDING */, &rd);
	GL(glGetIntegerv)(0x8CA6 /* GL_DRAW_FRAMEBUFFER_BINDING */, &dr);
	if (!buf_fbo(s, b, ctx)) return 0;
	uint8_t sc = GL(glIsEnabled)(0x0C11 /* GL_SCISSOR_TEST */);
	if (sc) GL(glDisable)(0x0C11);
	GL(glBindFramebuffer)(0x8CA8 /* GL_READ_FRAMEBUFFER */, 0);
	GL(glBindFramebuffer)(0x8CA9 /* GL_DRAW_FRAMEBUFFER */, b->fbo);
	// Wayland buffers are top row first, GL's default framebuffer bottom row first: flip.
	// shortcut: needs an ES3 context (ANGLE gives one for ES2 requests by default: backwards-compatible contexts) and
	// a single-sampled config (a flipping blit from a multisampled one is invalid). Upgrade: a resolve step / a quad.
	GL(glBlitFramebuffer)(0, 0, w, h, 0, h, w, 0, 0x4000 /* GL_COLOR_BUFFER_BIT */, 0x2600 /* GL_NEAREST */);
	GL(glBindFramebuffer)(0x8CA8, (uint32_t)rd);
	GL(glBindFramebuffer)(0x8CA9, (uint32_t)dr);
	if (sc) GL(glEnable)(0x0C11);
	GL(glFinish)();  // implicit sync: the compositor reads the buffer once it has it

	struct wl_egl_window *win = s->win;
	uint32_t sv = wl.version(s->surf);
	if (s->interval > 0) {
		s->frame = wl.marshal(s->surf, 3, wl.callback_if, sv, 0, NULL);  // wl_surface.frame
		static void (*const listener[])(void) = {(void (*)(void))frame_done};
		wl.add_listener(s->frame, (void *)listener, s);
	}
	if (sv >= 5) {  // attach with an offset is a protocol error from version 5 on: wl_surface.offset
		wl.marshal(s->surf, 1, NULL, sv, 0, b->wlb, 0, 0);
		if (win->dx || win->dy) wl.marshal(s->surf, 10, NULL, sv, 0, win->dx, win->dy);
	} else wl.marshal(s->surf, 1, NULL, sv, 0, b->wlb, win->dx, win->dy);
	win->dx = win->dy = 0;
	win->attached_width = w;
	win->attached_height = h;
	const int32_t all[] = {0, 0, w, h};
	if (n <= 0 || !rects) rects = all, n = 1;
	for (int32_t i = 0; i < n; i++, rects += 4)  // damage_buffer (version 4+) is in buffer coordinates, top row first
		wl.marshal(s->surf, sv >= 4 ? 9 : 2, NULL, sv, 0, rects[0], h - rects[1] - rects[3], rects[2], rects[3]);
	wl.marshal(s->surf, 6, NULL, sv, 0);  // commit
	DBG("swap %dx%d, %d rects, interval %d\n", w, h, n, s->interval);
	b->busy = 1;
	wl.flush(wl_dpy);
	apply_resize(s);
	return 1;
}

// ---- EGL entry points that take or return surfaces: ours stand for their current pbuffer.
// shortcut: eglBindTexImage, eglCopyBuffers, eglPostSubBufferNV, eglQuerySurface64KHR, eglSetDamageRegionKHR and
// eglLockSurfaceKHR see our handle unmapped (they fail on window surfaces). Map them here if an app needs one.
static void *pb_of(void *surf) {
	struct wlsurf *s = find(surf, 0);
	if (!s) return surf;
	apply_resize(s);
	return s->pb;
}
uint32_t eglMakeCurrent(void *dpy, void *draw, void *read, void *ctx) {
	return lxh_eglMakeCurrent(dpy, pb_of(draw), pb_of(read), ctx);
}
void *eglGetCurrentSurface(int32_t rd) {
	void *pb = lxh_eglGetCurrentSurface(rd);
	struct wlsurf *s = find(pb, 1);
	return s ? s : pb;
}
uint32_t eglQuerySurface(void *dpy, void *surf, int32_t attr, void *val) {
	struct wlsurf *s = find(surf, 0);
	return lxh_eglQuerySurface(dpy, s ? s->pb : surf, attr, val);
}
uint32_t eglSurfaceAttrib(void *dpy, void *surf, int32_t attr, int32_t val) {
	struct wlsurf *s = find(surf, 0);
	return lxh_eglSurfaceAttrib(dpy, s ? s->pb : surf, attr, val);
}
uint32_t eglDestroySurface(void *dpy, void *surf) {
	struct wlsurf *s = find(surf, 0);
	if (!s) return lxh_eglDestroySurface(dpy, surf);
	destroy_window(s);
	return 1;
}
uint32_t eglSwapInterval(void *dpy, int32_t n) {
	struct wlsurf *s = find(lxh_eglGetCurrentSurface(EGL_DRAW), 1);
	if (!s) return lxh_eglSwapInterval(dpy, n);
	s->interval = n > 0;  // shortcut: intervals above 1 wait for one frame callback, like mesa
	return 1;
}
uint32_t eglSwapBuffers(void *dpy, void *surf) {
	struct wlsurf *s = find(surf, 0);
	return s ? swap_window(s, NULL, 0) : lxh_eglSwapBuffers(dpy, surf);
}
uint32_t eglSwapBuffersWithDamageKHR(void *dpy, void *surf, void *rects, int32_t n) {
	struct wlsurf *s = find(surf, 0);
	return s ? swap_window(s, rects, n) : lxh_eglSwapBuffersWithDamageKHR(dpy, surf, rects, n);
}
uint32_t eglSwapBuffersWithDamageEXT(void *dpy, void *surf, void *rects, int32_t n) {
	struct wlsurf *s = find(surf, 0);
	return s ? swap_window(s, rects, n) : lxh_eglSwapBuffersWithDamageEXT(dpy, surf, rects, n);
}
