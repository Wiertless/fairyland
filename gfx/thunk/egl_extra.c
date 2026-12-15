// Hand-written part of libEGL.so.1 (included at the end of the generated file): displays and surfaces that need a
// window system, dma-buf import, and eglGetProcAddress (it must return our guest entry points, never host addresses).
#include <pthread.h>
#include <stdio.h>
#define EGL_EXTENSIONS 0x3055
#define EGL_WIDTH 0x3057
#define EGL_HEIGHT 0x3056
#define EGL_PLATFORM_GBM_KHR 0x31D7
#define EGL_DEVICE_EXT 0x322C
#define EGL_LINUX_DMA_BUF_EXT 0x3270
#define EGL_LINUX_DRM_FOURCC_EXT 0x3271
#define EGL_DMA_BUF_PLANE0_FD_EXT 0x3272
#define EGL_DMA_BUF_PLANE0_OFFSET_EXT 0x3273
#define EGL_DMA_BUF_PLANE0_PITCH_EXT 0x3274
#define EGL_DMA_BUF_PLANE0_MODIFIER_LO_EXT 0x3443
#define EGL_DMA_BUF_PLANE0_MODIFIER_HI_EXT 0x3444
#define EGL_METAL_DEVICE_ANGLE 0x34A6
#define EGL_METAL_TEXTURE_ANGLE 0x34A7
#define EGL_NONE 0x3038
#define EGL_PLATFORM_SURFACELESS_MESA 0x31DD
#define EGL_PLATFORM_ANGLE_ANGLE 0x3202
#define EGL_PLATFORM_ANGLE_TYPE_ANGLE 0x3203
#define EGL_PLATFORM_ANGLE_TYPE_METAL_ANGLE 0x3489

void *lxgl_proc(const char *name);  // libGLESv2.so.2
void lxgl_implicit_sync(void);       // libGLESv2.so.2

// ANGLE's Metal display: no native display (pbuffers and surfaceless contexts only).
static void *angle_display(void) {
	static const intptr_t metal[] = {EGL_PLATFORM_ANGLE_TYPE_ANGLE, EGL_PLATFORM_ANGLE_TYPE_METAL_ANGLE, EGL_NONE};
	return lxh_eglGetPlatformDisplay(EGL_PLATFORM_ANGLE_ANGLE, 0, (void *)metal);
}

// EGL_DEFAULT_DISPLAY and a wl_display (Wayland window surfaces, egl_wayland.c) -> ANGLE's Metal display.
// shortcut: other native displays (X11, GBM) get EGL_NO_DISPLAY here; GBM works through eglGetPlatformDisplay.
static int is_wl_display(void *native);
static void *wl_dpy;
void *eglGetDisplay(void *native) {
	if (!native) return angle_display();
	if (!is_wl_display(native)) return 0;
	wl_dpy = native;
	return angle_display();
}

static void *platform_display(uint32_t platform, void *native, void *attribs, int ext) {
	if (platform == EGL_PLATFORM_SURFACELESS_MESA || platform == EGL_PLATFORM_GBM_KHR) return angle_display();
	if (platform == 0x31D8 /* EGL_PLATFORM_WAYLAND_KHR */) {
		if (!native) return 0;  // shortcut: no connection of our own to $WAYLAND_DISPLAY (mesa makes one)
		wl_dpy = native;
		return angle_display();
	}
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

// ext: `s` without the names in `drop`, plus `add`, in `buf` (s itself if it does not fit).
static const char *ext_edit(char *buf, size_t n, const char *s, const char *const *drop, const char *add) {
	size_t o = 0;
	for (const char *p = s; *p;) {
		size_t k = strcspn(p, " ");
		int keep = k > 0;
		for (const char *const *d = drop; *d && keep; d++) keep = !(strlen(*d) == k && !strncmp(p, *d, k));
		if (keep && o + k + 2 < n) { memcpy(buf + o, p, k); o += k; buf[o++] = ' '; }
		p += k + (p[k] == ' ');
	}
	if (o + strlen(add) + 1 > n) return s;
	strcpy(buf + o, add);
	return buf;
}

// Client extensions: ANGLE's plus the surfaceless, GBM and Wayland platforms that eglGetPlatformDisplay maps onto ANGLE,
// without EGL_EXT_platform_device (wlroots would look for a DRM EGLDevice and not use GBM). Display extensions:
// ANGLE's plus dma-buf import (eglCreateImageKHR below), when ANGLE takes Metal textures as client buffers.
// shortcut: one cached string per kind (ANGLE has one Metal display per process).
void *eglQueryString(void *dpy, int32_t name) {
	const char *s = lxh_eglQueryString(dpy, name);
	if (name != EGL_EXTENSIONS || !s) return (void *)s;
	static char cbuf[4096], dbuf[4096];
	static const char *cs, *ds;
	static const char *const drop[] = {"EGL_EXT_platform_device", NULL}, *const none[] = {NULL};
	if (!dpy) return (void *)(cs ? cs : (cs = ext_edit(cbuf, sizeof cbuf, s, drop,
	                                                  "EGL_MESA_platform_surfaceless EGL_KHR_platform_gbm EGL_MESA_platform_gbm "
	                                                  "EGL_KHR_platform_wayland EGL_EXT_platform_wayland")));
	if (!strstr(s, "EGL_ANGLE_metal_texture_client_buffer")) return (void *)s;
	return (void *)(ds ? ds : (ds = ext_edit(dbuf, sizeof dbuf, s, none,
	                                         "EGL_EXT_image_dma_buf_import EGL_EXT_image_dma_buf_import_modifiers")));
}

// ---- dma-buf import (EGL_EXT_image_dma_buf_import): fd -> lxk maps the file under a no-copy MTLBuffer and makes a
// linear MTLTexture of it (runtime/lxk/metal.m) -> ANGLE EGLImage (EGL_ANGLE_metal_texture_client_buffer). GPU
// writes land in the file itself: KMS (lxk DRM) and other processes see them without a copy.
#define FOURCC(a, b, c, d) ((uint32_t)(a) | (uint32_t)(b) << 8 | (uint32_t)(c) << 16 | (uint32_t)(d) << 24)
static const int32_t dmabuf_formats[] = {FOURCC('X', 'R', '2', '4'), FOURCC('A', 'R', '2', '4'),
                                         FOURCC('X', 'B', '2', '4'), FOURCC('A', 'B', '2', '4')};
#define NIMG 512
static struct { void *img, *tex; } imgs[NIMG];  // our textures, released after ANGLE's image
static pthread_mutex_t img_lock = PTHREAD_MUTEX_INITIALIZER;

uint32_t eglQueryDmaBufFormatsEXT(void *dpy, int32_t max, void *formats, void *num) {
	int32_t n = sizeof dmabuf_formats / sizeof *dmabuf_formats;
	if (max > 0 && formats) memcpy(formats, dmabuf_formats, sizeof *dmabuf_formats * (size_t)(max < n ? max : n));
	*(int32_t *)num = n;
	return 1;
}
// Linear only, renderable (external_only false).
uint32_t eglQueryDmaBufModifiersEXT(void *dpy, int32_t format, int32_t max, void *mods, void *external, void *num) {
	int ok = 0;
	for (size_t i = 0; i < sizeof dmabuf_formats / sizeof *dmabuf_formats; i++) ok |= dmabuf_formats[i] == format;
	if (!ok) return 0;
	if (max > 0 && mods) *(uint64_t *)mods = 0;  // DRM_FORMAT_MOD_LINEAR
	if (max > 0 && external) *(uint32_t *)external = 0;
	*(int32_t *)num = 1;
	return 1;
}

static void *dmabuf_image(void *dpy, const void *attrs, int wide) {
	uint32_t w = 0, h = 0, fourcc = 0, off = 0, pitch = 0, mod[2] = {0, 0};
	int fd = -1, has_mod = 0;
	for (size_t i = 0; attrs; i += 2) {
		intptr_t k = wide ? ((const intptr_t *)attrs)[i] : ((const int32_t *)attrs)[i];
		intptr_t v = wide ? ((const intptr_t *)attrs)[i + 1] : ((const int32_t *)attrs)[i + 1];
		if (k == EGL_NONE) break;
		switch (k) {
		case EGL_WIDTH: w = (uint32_t)v; break;
		case EGL_HEIGHT: h = (uint32_t)v; break;
		case EGL_LINUX_DRM_FOURCC_EXT: fourcc = (uint32_t)v; break;
		case EGL_DMA_BUF_PLANE0_FD_EXT: fd = (int)v; break;
		case EGL_DMA_BUF_PLANE0_OFFSET_EXT: off = (uint32_t)v; break;
		case EGL_DMA_BUF_PLANE0_PITCH_EXT: pitch = (uint32_t)v; break;
		case EGL_DMA_BUF_PLANE0_MODIFIER_LO_EXT: mod[0] = (uint32_t)v; has_mod = 1; break;
		case EGL_DMA_BUF_PLANE0_MODIFIER_HI_EXT: mod[1] = (uint32_t)v; has_mod = 1; break;
		case 0x3275: case 0x3278: case 0x3440: return 0;  // PLANE1/2/3_FD: multi-planar formats are not supported
		default: break;                                    // EGL_IMAGE_PRESERVED_KHR, YUV hints
		}
	}
	if (fd < 0 || (has_mod && (mod[0] || mod[1]))) {  // modifier other than LINEAR
		dprintf(2, "libEGL (fairyland): dma-buf import: fd %d modifier %#x%08x unsupported\n", fd, mod[1], mod[0]);
		return 0;
	}
	intptr_t dev = 0, mtl = 0;  // ANGLE's MTLDevice (ANGLE rejects textures of another device)
	if (!(lxh_eglQueryDisplayAttribEXT(dpy, EGL_DEVICE_EXT, &dev) && dev &&
	      lxh_eglQueryDeviceAttribEXT((void *)dev, EGL_METAL_DEVICE_ANGLE, &mtl)))
		mtl = 0;
	typedef void *(*F)(void *, int, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t);
	void *tex = ((F)lx_fn(LX_GL_LXK_DMABUF_TEXTURE, "lxDmabufTexture"))((void *)mtl, fd, off, w, h, pitch, fourcc);
	if (!tex) return 0;
	static const int32_t none[] = {EGL_NONE};
	void *img = lxh_eglCreateImageKHR(dpy, 0, EGL_METAL_TEXTURE_ANGLE, tex, (void *)none);
	if (!img)  // the app's EGL debug callback is not wired up (thunkgen CALLBACKS): say why here
		dprintf(2, "libEGL (fairyland): dma-buf import: ANGLE eglCreateImage(METAL_TEXTURE) failed: %#x (%ux%u %.4s)\n",
		        lxh_eglGetError(), w, h, (const char *)&fourcc);
	pthread_mutex_lock(&img_lock);
	int i = 0;
	while (img && i < NIMG && imgs[i].img) i++;
	if (img && i < NIMG) imgs[i].img = img, imgs[i].tex = tex, tex = 0;
	pthread_mutex_unlock(&img_lock);
	if (tex) ((void (*)(void *))lx_fn(LX_GL_LXK_RELEASE, "lxRelease"))(tex);  // failed, or table full: ANGLE holds it
	if (img) lxgl_implicit_sync();
	return img;
}

static void image_gone(void *img) {
	void *tex = 0;
	pthread_mutex_lock(&img_lock);
	for (int i = 0; i < NIMG; i++)
		if (imgs[i].img == img) { tex = imgs[i].tex; imgs[i].img = imgs[i].tex = 0; break; }
	pthread_mutex_unlock(&img_lock);
	if (tex) ((void (*)(void *))lx_fn(LX_GL_LXK_RELEASE, "lxRelease"))(tex);
}

void *eglCreateImageKHR(void *dpy, void *ctx, uint32_t target, void *buf, void *attrs) {
	return target == EGL_LINUX_DMA_BUF_EXT ? dmabuf_image(dpy, attrs, 0)
	                                       : lxh_eglCreateImageKHR(dpy, ctx, target, buf, attrs);
}
void *eglCreateImage(void *dpy, void *ctx, uint32_t target, void *buf, void *attrs) {
	return target == EGL_LINUX_DMA_BUF_EXT ? dmabuf_image(dpy, attrs, 1)
	                                       : lxh_eglCreateImage(dpy, ctx, target, buf, attrs);
}
uint32_t eglDestroyImageKHR(void *dpy, void *img) {
	uint32_t r = lxh_eglDestroyImageKHR(dpy, img);
	image_gone(img);
	return r;
}
uint32_t eglDestroyImage(void *dpy, void *img) {
	uint32_t r = lxh_eglDestroyImage(dpy, img);
	image_gone(img);
	return r;
}

#include "egl_wayland.c"

// Window surfaces: Wayland only (a wl_egl_window on the display from a wl_display). Pixmaps: EGL_NO_SURFACE.
// shortcut: no EGL error is set on failure (the host's eglGetError stays EGL_SUCCESS).
void *eglCreateWindowSurface(void *d, void *c, void *w, void *a) { return wl_dpy ? create_window(d, c, w) : 0; }
void *eglCreatePlatformWindowSurface(void *d, void *c, void *w, void *a) { return eglCreateWindowSurface(d, c, w, a); }
void *eglCreatePlatformWindowSurfaceEXT(void *d, void *c, void *w, void *a) { return eglCreateWindowSurface(d, c, w, a); }
void *eglCreatePixmapSurface(void *d, void *c, void *p, void *a) { return 0; }
void *eglCreatePlatformPixmapSurface(void *d, void *c, void *p, void *a) { return 0; }
void *eglCreatePlatformPixmapSurfaceEXT(void *d, void *c, void *p, void *a) { return 0; }

void *eglGetProcAddress(void *name) {
	if (!strcmp(name, "eglQueryDmaBufFormatsEXT")) return (void *)eglQueryDmaBufFormatsEXT;  // ours, not ANGLE's
	if (!strcmp(name, "eglQueryDmaBufModifiersEXT")) return (void *)eglQueryDmaBufModifiersEXT;
	void *p = lx_proc_find(lx_procs, sizeof lx_procs / sizeof *lx_procs, name);
	return p ? p : lxgl_proc(name);
}
