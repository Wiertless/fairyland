// Wayland EGL client (ARCHITECTURE §6 "Window surfaces for Wayland clients"): an xdg_toplevel asking to be maximized,
// a wl_egl_window, eglGetPlatformDisplay(EGL_PLATFORM_WAYLAND_KHR) + eglCreateWindowSurface on our libEGL, GLES2
// clears, eglSwapBuffers -> linux-dmabuf wl_buffers. First frame 256x256, then wl_egl_window_resize to the
// compositor's configured size (the new size must show in eglQuerySurface at once); frames with swap interval 1
// (frame callbacks) and 0 (buffer releases). Each frame: GL's top half (0.2, 0.4, 0.8) = 0x3366cc, bottom half
// 0xcc6633, so the screen's upper half is 0x3366cc iff the window reaches the screen upright (run.sh checks
// lxkrun's present log). Run inside a compositor (labwc, WLR_RENDERER=gles2). Prints "wlegl ok ...".
// libwayland-client/-egl are dlopen'ed (the test sysroot has no Wayland libraries).
#include <dlfcn.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

typedef void *EGLDisplay, *EGLConfig, *EGLSurface, *EGLContext;
typedef int32_t EGLint;
EGLDisplay eglGetPlatformDisplay(unsigned platform, void *native, const intptr_t *attribs);
unsigned eglInitialize(EGLDisplay, EGLint *, EGLint *);
const char *eglQueryString(EGLDisplay, EGLint);
unsigned eglBindAPI(unsigned);
unsigned eglChooseConfig(EGLDisplay, const EGLint *, EGLConfig *, EGLint, EGLint *);
EGLSurface eglCreateWindowSurface(EGLDisplay, EGLConfig, void *, const EGLint *);
EGLContext eglCreateContext(EGLDisplay, EGLConfig, EGLContext, const EGLint *);
unsigned eglMakeCurrent(EGLDisplay, EGLSurface, EGLSurface, EGLContext);
unsigned eglSwapBuffers(EGLDisplay, EGLSurface);
unsigned eglSwapInterval(EGLDisplay, EGLint);
unsigned eglQuerySurface(EGLDisplay, EGLSurface, EGLint, EGLint *);
EGLSurface eglGetCurrentSurface(EGLint);
unsigned eglDestroySurface(EGLDisplay, EGLSurface);
EGLint eglGetError(void);
unsigned eglTerminate(EGLDisplay);
unsigned glGetError(void);
void glClearColor(float, float, float, float);
void glClear(unsigned);
void glEnable(unsigned);
void glDisable(unsigned);
void glScissor(int, int, int, int);
void glViewport(int, int, int, int);

enum {
	EGL_NONE = 0x3038, EGL_EXTENSIONS = 0x3055, EGL_WIDTH = 0x3057, EGL_HEIGHT = 0x3056, EGL_SURFACE_TYPE = 0x3033,
	EGL_WINDOW_BIT = 4, EGL_RED_SIZE = 0x3024, EGL_GREEN_SIZE = 0x3023, EGL_BLUE_SIZE = 0x3022,
	EGL_RENDERABLE_TYPE = 0x3040, EGL_OPENGL_ES2_BIT = 4, EGL_CONTEXT_CLIENT_VERSION = 0x3098,
	EGL_OPENGL_ES_API = 0x30A0, EGL_DRAW = 0x3059, EGL_PLATFORM_WAYLAND_KHR = 0x31D8,
	GL_COLOR_BUFFER_BIT = 0x4000, GL_SCISSOR_TEST = 0x0C11,
};

// libwayland-client ABI
struct wl_message { const char *name, *signature; const struct wl_interface **types; };
struct wl_interface { const char *name; int version, method_count; const struct wl_message *methods;
                      int event_count; const struct wl_message *events; };
static void *(*connect_)(const char *);
static int (*roundtrip)(void *), (*dispatch)(void *);
static void *(*marshal)(void *, uint32_t, const struct wl_interface *, uint32_t, uint32_t, ...);
static int (*add_listener)(void *, void *, void *);
static const struct wl_interface *registry_if, *compositor_if, *surface_if;
static void *(*egl_window_create)(void *, int, int);
static void (*egl_window_resize)(void *, int, int, int, int);
static void (*egl_window_destroy)(void *);

// xdg-shell (stable, version 1), the messages up to the last one used
static const struct wl_interface xdg_surface_if, toplevel_if;
static const struct wl_interface *t_get_xdg[] = {&xdg_surface_if, NULL}, *t_toplevel[] = {&toplevel_if},
                                 *t_none[4];
static const struct wl_message wm_req[] = {{"destroy", "", NULL}, {"create_positioner", "n", t_none},
                                           {"get_xdg_surface", "no", t_get_xdg}, {"pong", "u", t_none}};
static const struct wl_message wm_ev[] = {{"ping", "u", t_none}};
static const struct wl_interface wm_if = {"xdg_wm_base", 1, 4, wm_req, 1, wm_ev};
static const struct wl_message xs_req[] = {{"destroy", "", NULL}, {"get_toplevel", "n", t_toplevel},
                                           {"get_popup", "n?oo", t_none}, {"set_window_geometry", "iiii", t_none},
                                           {"ack_configure", "u", t_none}};
static const struct wl_message xs_ev[] = {{"configure", "u", t_none}};
static const struct wl_interface xdg_surface_if = {"xdg_surface", 1, 5, xs_req, 1, xs_ev};
static const struct wl_message tl_req[] = {
	{"destroy", "", NULL}, {"set_parent", "?o", t_none}, {"set_title", "s", t_none}, {"set_app_id", "s", t_none},
	{"show_window_menu", "ouii", t_none}, {"move", "ou", t_none}, {"resize", "ouu", t_none},
	{"set_max_size", "ii", t_none}, {"set_min_size", "ii", t_none}, {"set_maximized", "", NULL}};
static const struct wl_message tl_ev[] = {{"configure", "iia", t_none}, {"close", "", NULL}};
static const struct wl_interface toplevel_if = {"xdg_toplevel", 1, 10, tl_req, 2, tl_ev};

static void *compositor, *wm;
static uint32_t serial;
static int cfg_w, cfg_h, configured;

static void fail(const char *what) {
	printf("wlegl FAIL: %s (egl %#x, gl %#x)\n", what, eglGetError(), glGetError());
	exit(1);
}
#define CHECK(c, what) do { if (!(c)) fail(what); } while (0)

static void global(void *d, void *reg, uint32_t name, const char *iface, uint32_t ver) {
	if (!strcmp(iface, "wl_compositor")) compositor = marshal(reg, 0, compositor_if, 4, 0, name, iface, 4, NULL);
	if (!strcmp(iface, "xdg_wm_base")) wm = marshal(reg, 0, &wm_if, 1, 0, name, iface, 1, NULL);
}
static void global_remove(void *d, void *reg, uint32_t name) {}
static void ping(void *d, void *w, uint32_t s) { marshal(w, 3, NULL, 1, 0, s); }
static void xs_configure(void *d, void *xs, uint32_t s) { serial = s; configured = 1; }
static void tl_configure(void *d, void *tl, int32_t w, int32_t h, void *states) { cfg_w = w; cfg_h = h; }
static void tl_close(void *d, void *tl) {}
#define L(...) (void *)(void (*const[])(void)){__VA_ARGS__}

static double now(void) {
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return (double)t.tv_sec + t.tv_nsec / 1e9;
}

static void frame(EGLDisplay d, EGLSurface s, int w, int h) {
	glViewport(0, 0, w, h);
	glDisable(GL_SCISSOR_TEST);
	glClearColor(0.8f, 0.4f, 0.2f, 1.0f);
	glClear(GL_COLOR_BUFFER_BIT);
	glEnable(GL_SCISSOR_TEST);  // left enabled: the swap's blit must not be clipped by it
	glScissor(0, h / 2, w, h - h / 2);
	glClearColor(0.2f, 0.4f, 0.8f, 1.0f);
	glClear(GL_COLOR_BUFFER_BIT);
	glScissor(0, 0, 1, 1);
	CHECK(eglSwapBuffers(d, s), "eglSwapBuffers");
}

int main(void) {
	void *wc = dlopen("libwayland-client.so.0", RTLD_NOW), *we = dlopen("libwayland-egl.so.1", RTLD_NOW);
	CHECK(wc && we, "dlopen libwayland-client.so.0 / libwayland-egl.so.1");
	connect_ = dlsym(wc, "wl_display_connect");
	roundtrip = dlsym(wc, "wl_display_roundtrip");
	dispatch = dlsym(wc, "wl_display_dispatch");
	marshal = dlsym(wc, "wl_proxy_marshal_flags");
	add_listener = dlsym(wc, "wl_proxy_add_listener");
	registry_if = dlsym(wc, "wl_registry_interface");
	compositor_if = dlsym(wc, "wl_compositor_interface");
	surface_if = dlsym(wc, "wl_surface_interface");
	egl_window_create = dlsym(we, "wl_egl_window_create");
	egl_window_resize = dlsym(we, "wl_egl_window_resize");
	egl_window_destroy = dlsym(we, "wl_egl_window_destroy");
	void *dpy = connect_(NULL);
	CHECK(dpy, "wl_display_connect");
	void *reg = marshal(dpy, 1, registry_if, 1, 0, NULL);
	add_listener(reg, L((void (*)(void))global, (void (*)(void))global_remove), NULL);
	roundtrip(dpy);
	CHECK(compositor && wm, "wl_compositor / xdg_wm_base");
	add_listener(wm, L((void (*)(void))ping), NULL);
	void *surf = marshal(compositor, 0, surface_if, 4, 0, NULL);  // create_surface
	void *xs = marshal(wm, 2, &xdg_surface_if, 1, 0, NULL, surf);
	add_listener(xs, L((void (*)(void))xs_configure), NULL);
	void *tl = marshal(xs, 1, &toplevel_if, 1, 0, NULL);
	add_listener(tl, L((void (*)(void))tl_configure, (void (*)(void))tl_close), NULL);
	marshal(tl, 9, NULL, 1, 0);  // set_maximized
	marshal(surf, 6, NULL, 4, 0);  // commit (no buffer): asks for the first configure
	while (!configured) CHECK(dispatch(dpy) >= 0, "configure");
	marshal(xs, 4, NULL, 1, 0, serial);  // ack_configure

	EGLDisplay d = eglGetPlatformDisplay(EGL_PLATFORM_WAYLAND_KHR, dpy, NULL);
	CHECK(strstr(eglQueryString(NULL, EGL_EXTENSIONS), "EGL_KHR_platform_wayland"), "EGL_KHR_platform_wayland");
	CHECK(d && eglInitialize(d, NULL, NULL), "Wayland display");
	CHECK(eglBindAPI(EGL_OPENGL_ES_API), "eglBindAPI");
	static const EGLint ca[] = {EGL_SURFACE_TYPE, EGL_WINDOW_BIT, EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8,
	                            EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT, EGL_NONE};
	EGLConfig cfg;
	EGLint n = 0;
	CHECK(eglChooseConfig(d, ca, &cfg, 1, &n) && n == 1, "eglChooseConfig");
	static const EGLint xa[] = {EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE};
	EGLContext c = eglCreateContext(d, cfg, NULL, xa);
	CHECK(c, "eglCreateContext");
	void *win = egl_window_create(surf, 256, 256);
	EGLSurface s = eglCreateWindowSurface(d, cfg, win, NULL);
	CHECK(s, "eglCreateWindowSurface");
	CHECK(eglMakeCurrent(d, s, s, c) && eglGetCurrentSurface(EGL_DRAW) == s, "eglMakeCurrent");
	EGLint w = 0, h = 0;
	CHECK(eglQuerySurface(d, s, EGL_WIDTH, &w) && eglQuerySurface(d, s, EGL_HEIGHT, &h) && w == 256 && h == 256,
	      "eglQuerySurface 256x256");
	frame(d, s, w, h);

	if (cfg_w > 0 && cfg_h > 0) w = cfg_w, h = cfg_h;
	else w = 640, h = 480;  // the compositor lets us choose
	egl_window_resize(win, w, h, 0, 0);
	EGLint qw = 0, qh = 0;
	eglQuerySurface(d, s, EGL_WIDTH, &qw);
	eglQuerySurface(d, s, EGL_HEIGHT, &qh);
	if (qw != w || qh != h) { printf("size %dx%d, want %dx%d\n", qw, qh, w, h); fail("resize"); }
	double t0 = now();
	for (int i = 0; i < 30; i++) frame(d, s, w, h);  // interval 1: frame callbacks
	double t1 = now();
	CHECK(eglSwapInterval(d, 0), "eglSwapInterval 0");
	for (int i = 0; i < 60; i++) frame(d, s, w, h);  // interval 0: buffer releases only
	double t2 = now();
	CHECK(eglSwapInterval(d, 1), "eglSwapInterval 1");
	for (int i = 0; i < 30; i++) frame(d, s, w, h);  // stay on screen a moment (present log)
	CHECK(!glGetError(), "GL error");
	eglMakeCurrent(d, NULL, NULL, NULL);
	CHECK(eglDestroySurface(d, s), "eglDestroySurface");
	egl_window_destroy(win);
	eglTerminate(d);
	printf("wlegl ok %dx%d, 30 frames vsync %.0f fps, 60 frames interval 0 %.0f fps\n", w, h, 30 / (t1 - t0),
	       60 / (t2 - t1));
	return 0;
}
