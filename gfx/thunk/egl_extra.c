// Hand-written part of libEGL.so.1 (included at the end of the generated file): displays and surfaces that need a
// window system, and eglGetProcAddress (it must return our guest entry points, never host addresses).
#define EGL_EXTENSIONS 0x3055
#define EGL_NONE 0x3038
#define EGL_PLATFORM_SURFACELESS_MESA 0x31DD
#define EGL_PLATFORM_ANGLE_ANGLE 0x3202
#define EGL_PLATFORM_ANGLE_TYPE_ANGLE 0x3203
#define EGL_PLATFORM_ANGLE_TYPE_METAL_ANGLE 0x3489

void *lxgl_proc(const char *name);  // libGLESv2.so.2

// ANGLE's Metal display: no native display (pbuffers and surfaceless contexts only).
static void *angle_display(void) {
	static const intptr_t metal[] = {EGL_PLATFORM_ANGLE_TYPE_ANGLE, EGL_PLATFORM_ANGLE_TYPE_METAL_ANGLE, EGL_NONE};
	return lxh_eglGetPlatformDisplay(EGL_PLATFORM_ANGLE_ANGLE, 0, (void *)metal);
}

// shortcut: only EGL_DEFAULT_DISPLAY and the surfaceless platform; Wayland/GBM displays (a guest wl_display* or
// gbm_device*) get EGL_NO_DISPLAY until window surfaces exist (M6 phase 2, ARCHITECTURE §6).
void *eglGetDisplay(void *native) { return native ? 0 : angle_display(); }

static void *platform_display(uint32_t platform, void *native, void *attribs, int ext) {
	if (platform == EGL_PLATFORM_SURFACELESS_MESA) return angle_display();
	if (platform == EGL_PLATFORM_ANGLE_ANGLE)
		return ext ? lxh_eglGetPlatformDisplayEXT(platform, native, attribs)
		           : lxh_eglGetPlatformDisplay(platform, native, attribs);
	return 0;
}
void *eglGetPlatformDisplay(uint32_t platform, void *native, void *attribs) {
	return platform_display(platform, native, attribs, 0);
}
void *eglGetPlatformDisplayEXT(uint32_t platform, void *native, void *attribs) {
	return platform_display(platform, native, attribs, 1);
}

// Client extensions: ANGLE's plus the surfaceless platform that eglGetPlatformDisplay maps onto ANGLE.
void *eglQueryString(void *dpy, int32_t name) {
	const char *s = lxh_eglQueryString(dpy, name);
	if (dpy || name != EGL_EXTENSIONS || !s) return (void *)s;
	static char buf[4096];
	static const char add[] = " EGL_MESA_platform_surfaceless";
	if (!buf[0] && strlen(s) + sizeof add <= sizeof buf) { strcpy(buf, s); strcat(buf, add); }
	return buf[0] ? buf : (void *)s;
}

// Native windows/pixmaps are guest objects (wl_egl_window, ...) that ANGLE cannot use: EGL_NO_SURFACE.
// shortcut: no EGL error is set (the host's eglGetError stays EGL_SUCCESS); phase 2 implements Wayland windows.
void *eglCreateWindowSurface(void *d, void *c, void *w, void *a) { return 0; }
void *eglCreatePlatformWindowSurface(void *d, void *c, void *w, void *a) { return 0; }
void *eglCreatePlatformWindowSurfaceEXT(void *d, void *c, void *w, void *a) { return 0; }
void *eglCreatePixmapSurface(void *d, void *c, void *p, void *a) { return 0; }
void *eglCreatePlatformPixmapSurface(void *d, void *c, void *p, void *a) { return 0; }
void *eglCreatePlatformPixmapSurfaceEXT(void *d, void *c, void *p, void *a) { return 0; }

void *eglGetProcAddress(void *name) {
	void *p = lx_proc_find(lx_procs, sizeof lx_procs / sizeof *lx_procs, name);
	return p ? p : lxgl_proc(name);
}
