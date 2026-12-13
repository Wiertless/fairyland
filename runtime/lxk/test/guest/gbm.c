// GPU rendering into a dma-buf, zero-copy (ARCHITECTURE §6 "GPU compositing"), the way wlroots' gles2 renderer does
// it: libgbm bo on /dev/dri/card0 (XR24, linear, width 100 so the pitch is not 4*width) -> dma-buf fd ->
// eglCreateImageKHR(EGL_LINUX_DMA_BUF_EXT) on the GBM platform display -> renderbuffer -> FBO; clear + a scissored
// clear, glFlush, then the pixels are checked through a CPU mmap of the dma-buf fd. The other direction too: bytes
// written through the mapping are sampled by the GPU (EGLImage as a texture, read back with glReadPixels).
// Prints "gbm ok". Linked against /usr/lib/fairyland/lib{gbm,EGL,GLESv2} (build.sh); own declarations.
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>

struct gbm_device *gbm_create_device(int fd);
struct gbm_bo *gbm_bo_create_with_modifiers(struct gbm_device *, uint32_t w, uint32_t h, uint32_t format,
                                            const uint64_t *mods, unsigned count);
int gbm_bo_get_fd_for_plane(struct gbm_bo *, int plane);
uint32_t gbm_bo_get_stride_for_plane(struct gbm_bo *, int plane);
uint32_t gbm_bo_get_offset(struct gbm_bo *, int plane);
uint64_t gbm_bo_get_modifier(struct gbm_bo *);
void gbm_bo_destroy(struct gbm_bo *);

typedef void *EGLDisplay, *EGLContext, *EGLImage;
typedef int32_t EGLint;
EGLDisplay eglGetPlatformDisplay(unsigned platform, void *native, const intptr_t *attribs);
unsigned eglInitialize(EGLDisplay, EGLint *, EGLint *);
const char *eglQueryString(EGLDisplay, EGLint);
unsigned eglBindAPI(unsigned);
EGLContext eglCreateContext(EGLDisplay, void *, EGLContext, const EGLint *);
unsigned eglMakeCurrent(EGLDisplay, void *, void *, EGLContext);
EGLint eglGetError(void);
void *eglGetProcAddress(const char *);
EGLImage eglCreateImageKHR(EGLDisplay, EGLContext, unsigned, void *, const EGLint *);
unsigned eglDestroyImageKHR(EGLDisplay, EGLImage);
unsigned eglTerminate(EGLDisplay);

unsigned glGetError(void);
void glClearColor(float, float, float, float);
void glClear(unsigned);
void glEnable(unsigned);
void glDisable(unsigned);
void glScissor(int, int, int, int);
void glFlush(void);
void glGenRenderbuffers(int, unsigned *);
void glBindRenderbuffer(unsigned, unsigned);
void glGenFramebuffers(int, unsigned *);
void glBindFramebuffer(unsigned, unsigned);
void glFramebufferRenderbuffer(unsigned, unsigned, unsigned, unsigned);
void glFramebufferTexture2D(unsigned, unsigned, unsigned, unsigned, int);
unsigned glCheckFramebufferStatus(unsigned);
void glGenTextures(int, unsigned *);
void glBindTexture(unsigned, unsigned);
void glReadPixels(int, int, int, int, unsigned, unsigned, void *);

enum {
	EGL_NONE = 0x3038, EGL_EXTENSIONS = 0x3055, EGL_WIDTH = 0x3057, EGL_HEIGHT = 0x3056, EGL_PLATFORM_GBM_KHR = 0x31D7,
	EGL_CONTEXT_CLIENT_VERSION = 0x3098, EGL_OPENGL_ES_API = 0x30A0, EGL_LINUX_DMA_BUF_EXT = 0x3270,
	EGL_LINUX_DRM_FOURCC_EXT = 0x3271, EGL_DMA_BUF_PLANE0_FD_EXT = 0x3272, EGL_DMA_BUF_PLANE0_OFFSET_EXT = 0x3273,
	EGL_DMA_BUF_PLANE0_PITCH_EXT = 0x3274, EGL_DMA_BUF_PLANE0_MODIFIER_LO_EXT = 0x3443,
	EGL_DMA_BUF_PLANE0_MODIFIER_HI_EXT = 0x3444, EGL_IMAGE_PRESERVED_KHR = 0x30D2,
	GL_COLOR_BUFFER_BIT = 0x4000, GL_SCISSOR_TEST = 0x0C11, GL_RENDERBUFFER = 0x8D41, GL_FRAMEBUFFER = 0x8D40,
	GL_COLOR_ATTACHMENT0 = 0x8CE0, GL_FRAMEBUFFER_COMPLETE = 0x8CD5, GL_TEXTURE_2D = 0x0DE1, GL_RGBA = 0x1908,
	GL_UNSIGNED_BYTE = 0x1401,
};
#define XR24 0x34325258u
#define W 100
#define H 40

static void fail(const char *what) {
	printf("gbm FAIL: %s (egl %#x, gl %#x)\n", what, eglGetError(), glGetError());
	exit(1);
}
#define CHECK(c, what) do { if (!(c)) fail(what); } while (0)

int main(void) {
	int card = open("/dev/dri/card0", O_RDWR | O_CLOEXEC);
	CHECK(card >= 0, "open card0");
	struct gbm_device *gbm = gbm_create_device(card);
	static const uint64_t mods[] = {0 /* LINEAR */};
	struct gbm_bo *bo = gbm_bo_create_with_modifiers(gbm, W, H, XR24, mods, 1);
	CHECK(bo && gbm_bo_get_modifier(bo) == 0, "gbm_bo_create_with_modifiers");
	int fd = gbm_bo_get_fd_for_plane(bo, 0);
	uint32_t pitch = gbm_bo_get_stride_for_plane(bo, 0), off = gbm_bo_get_offset(bo, 0);
	CHECK(fd >= 0 && pitch >= W * 4, "gbm_bo_get_fd/stride");

	EGLDisplay d = eglGetPlatformDisplay(EGL_PLATFORM_GBM_KHR, gbm, NULL);
	CHECK(d && eglInitialize(d, NULL, NULL), "GBM display");
	const char *cx = eglQueryString(NULL, EGL_EXTENSIONS), *dx = eglQueryString(d, EGL_EXTENSIONS);
	if (!strstr(cx, "EGL_KHR_platform_gbm") || strstr(cx, "EGL_EXT_platform_device") ||
	    !strstr(dx, "EGL_EXT_image_dma_buf_import_modifiers") || !strstr(dx, "EGL_KHR_no_config_context") ||
	    !strstr(dx, "EGL_KHR_surfaceless_context")) {
		printf("client: %s\ndisplay: %s\n", cx, dx);
		fail("extensions");
	}
	unsigned (*fmts)(EGLDisplay, EGLint, EGLint *, EGLint *) = eglGetProcAddress("eglQueryDmaBufFormatsEXT");
	EGLint fl[16], nf = 0;
	CHECK(fmts && fmts(d, 16, fl, &nf) && nf >= 2 && fl[0] == (EGLint)XR24, "eglQueryDmaBufFormatsEXT");
	CHECK(eglBindAPI(EGL_OPENGL_ES_API), "eglBindAPI");
	static const EGLint ca[] = {EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE};
	EGLContext c = eglCreateContext(d, NULL /* EGL_NO_CONFIG_KHR */, NULL, ca);
	CHECK(c && eglMakeCurrent(d, NULL, NULL, c), "configless surfaceless context");

	const EGLint ia[] = {EGL_WIDTH, W, EGL_HEIGHT, H, EGL_LINUX_DRM_FOURCC_EXT, (EGLint)XR24,
	                     EGL_DMA_BUF_PLANE0_FD_EXT, fd, EGL_DMA_BUF_PLANE0_OFFSET_EXT, (EGLint)off,
	                     EGL_DMA_BUF_PLANE0_PITCH_EXT, (EGLint)pitch, EGL_DMA_BUF_PLANE0_MODIFIER_LO_EXT, 0,
	                     EGL_DMA_BUF_PLANE0_MODIFIER_HI_EXT, 0, EGL_IMAGE_PRESERVED_KHR, 1, EGL_NONE};
	EGLImage img = eglCreateImageKHR(d, NULL, EGL_LINUX_DMA_BUF_EXT, NULL, ia);
	CHECK(img, "eglCreateImageKHR(EGL_LINUX_DMA_BUF_EXT)");
	void (*rb_storage)(unsigned, void *) = eglGetProcAddress("glEGLImageTargetRenderbufferStorageOES");
	void (*tex_image)(unsigned, void *) = eglGetProcAddress("glEGLImageTargetTexture2DOES");
	CHECK(rb_storage && tex_image, "GL_OES_EGL_image");
	unsigned rb, fb[2], tex;
	glGenRenderbuffers(1, &rb);
	glBindRenderbuffer(GL_RENDERBUFFER, rb);
	rb_storage(GL_RENDERBUFFER, img);
	glGenFramebuffers(2, fb);
	glBindFramebuffer(GL_FRAMEBUFFER, fb[0]);
	glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, rb);
	CHECK(glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE, "dma-buf FBO");

	// GPU -> CPU: (1, .5, .25) everywhere, (0, 1, 0) in x 10..19, y 5..9 (GL row y = memory row y in an FBO)
	glClearColor(1.0f, 0.5f, 0.25f, 1.0f);
	glClear(GL_COLOR_BUFFER_BIT);
	glEnable(GL_SCISSOR_TEST);
	glScissor(10, 5, 10, 5);
	glClearColor(0.0f, 1.0f, 0.0f, 1.0f);
	glClear(GL_COLOR_BUFFER_BIT);
	glDisable(GL_SCISSOR_TEST);
	glFlush();  // implicit sync: waits for the GPU (gles2_extra.c)
	CHECK(!glGetError(), "render");
	uint8_t *m = mmap(NULL, off + (size_t)pitch * H, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	CHECK(m != MAP_FAILED, "mmap dma-buf");
	const uint8_t *a = m + off + (size_t)pitch * 30 + 4 * 50, *b = m + off + (size_t)pitch * 7 + 4 * 15;
	const uint8_t *e = m + off + (size_t)pitch * (H - 1) + 4 * (W - 1);  // last pixel: the pitch is honored
	if (abs(a[0] - 64) > 2 || abs(a[1] - 128) > 2 || a[2] != 255 || b[0] || b[1] != 255 || b[2] ||
	    abs(e[0] - 64) > 2 || e[2] != 255) {
		printf("pixels (BGRX): %d %d %d, %d %d %d, %d %d %d\n", a[0], a[1], a[2], b[0], b[1], b[2], e[0], e[1], e[2]);
		fail("GPU write not visible in the dma-buf");
	}

	// CPU -> GPU: a pattern written through the mapping, sampled as a texture
	for (int y = 0; y < H; y++)
		for (int x = 0; x < W; x++) {
			uint8_t *p = m + off + (size_t)pitch * y + 4 * x;
			p[0] = (uint8_t)x; p[1] = (uint8_t)y; p[2] = 200; p[3] = 255;
		}
	glGenTextures(1, &tex);
	glBindTexture(GL_TEXTURE_2D, tex);
	tex_image(GL_TEXTURE_2D, img);
	glBindFramebuffer(GL_FRAMEBUFFER, fb[1]);
	glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tex, 0);
	CHECK(glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE, "dma-buf texture FBO");
	uint8_t px[4];
	glReadPixels(77, 33, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
	if (glGetError() || px[0] != 200 || px[1] != 33 || px[2] != 77) {
		printf("texel (RGBA): %d %d %d %d\n", px[0], px[1], px[2], px[3]);
		fail("CPU write not visible to the GPU");
	}

	glBindFramebuffer(GL_FRAMEBUFFER, 0);
	CHECK(eglDestroyImageKHR(d, img), "eglDestroyImageKHR");
	eglMakeCurrent(d, NULL, NULL, NULL);
	eglTerminate(d);
	gbm_bo_destroy(bo);
	printf("gbm ok %ux%u pitch %u, GPU write and CPU write seen zero-copy\n", W, H, pitch);
	return 0;
}
