// dma-buf -> Metal texture, zero-copy (ARCHITECTURE §6 "GPU compositing"). A guest dma-buf is a shared file (drm.c
// dumb buffer); mapping it MAP_SHARED and wrapping the pages in a no-copy MTLBuffer gives the GPU the same memory the
// CPU (other mappings, present) sees. The guest's libEGL (gfx/thunk/egl_extra.c) hands the texture to ANGLE as an
// EGLImage (EGL_ANGLE_metal_texture_client_buffer). Called from guest thunks through lx_gl_tab (gl.c), on the
// guest's thread and stack, outside lxk_entry: no lxk locks are taken here (lx_fd_host is a plain table read).
#include "lxk.h"
#include <errno.h>
#include <pthread.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#import <Metal/Metal.h>

#define FOURCC(a, b, c, d) ((uint32_t)(a) | (uint32_t)(b) << 8 | (uint32_t)(c) << 16 | (uint32_t)(d) << 24)

// A shared file (host fd) -> retained texture over its pages, or NULL.
static void *file_texture(void *device, int hfd, uint32_t offset, uint32_t w, uint32_t h, uint32_t pitch,
                          uint32_t fourcc) {
	MTLPixelFormat pf;
	switch (fourcc) {  // little-endian DRM fourccs: XR24/AR24 = B,G,R,X/A bytes, XB24/AB24 = R,G,B,X/A
	case FOURCC('X', 'R', '2', '4'): case FOURCC('A', 'R', '2', '4'): pf = MTLPixelFormatBGRA8Unorm; break;
	case FOURCC('X', 'B', '2', '4'): case FOURCC('A', 'B', '2', '4'): pf = MTLPixelFormatRGBA8Unorm; break;
	default: LOG("[lxk] dmabuf: format %08x unsupported", fourcc); return NULL;
	}
	@autoreleasepool {
		static id<MTLDevice> sys;
		id<MTLDevice> dev = device ? (__bridge id<MTLDevice>)device : sys ? sys : (sys = MTLCreateSystemDefaultDevice());
		struct stat st;
		if (!dev || hfd < 0 || fstat(hfd, &st)) { LOG("[lxk] dmabuf: bad fd %d", hfd); return NULL; }
		NSUInteger align = [dev minimumLinearTextureAlignmentForPixelFormat:pf];
		if (!w || !h || pitch < w * 4 || pitch % align || offset % align || (uint64_t)offset + (uint64_t)pitch * h >
		    (uint64_t)st.st_size) {
			LOG("[lxk] dmabuf: %ux%u pitch %u offset %u size %lld (alignment %lu) unusable", w, h, pitch, offset,
			    (long long)st.st_size, (unsigned long)align);
			return NULL;
		}
		// The whole file, rounded to pages (newBufferWithBytesNoCopy wants page-aligned memory); drm.c sizes its
		// buffers to whole 16 KiB pages, so no page reaches past EOF. [VERIFY on iOS: no-copy buffers over a
		// MAP_SHARED file mapping in an app extension, and render targets on buffer-backed linear textures]
		size_t pg = (size_t)getpagesize(), len = ((size_t)st.st_size + pg - 1) / pg * pg;
		void *p = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_SHARED, hfd, 0);
		if (p == MAP_FAILED) { LOG("[lxk] dmabuf: mmap: %d", errno); return NULL; }
		// The buffer owns the mapping: it goes away when the last texture/command buffer using it does.
		id<MTLBuffer> buf = [dev newBufferWithBytesNoCopy:p length:len options:MTLResourceStorageModeShared
		                                      deallocator:^(void *q, NSUInteger n) { munmap(q, n); }];
		if (!buf) { munmap(p, len); LOG("[lxk] dmabuf: newBufferWithBytesNoCopy failed"); return NULL; }
		MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:pf width:w height:h
		                                                                          mipmapped:NO];
		d.storageMode = MTLStorageModeShared;
		d.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget;
		id<MTLTexture> t = [buf newTextureWithDescriptor:d offset:offset bytesPerRow:pitch];
		if (!t) { LOG("[lxk] dmabuf: newTextureWithDescriptor failed"); return NULL; }
		return (void *)CFBridgingRetain(t);
	}
}

void *lx_mtl_dmabuf_texture(void *device, int fd, uint32_t offset, uint32_t w, uint32_t h, uint32_t pitch,
                            uint32_t fourcc) {
	return file_texture(device, lx_fd_host(fd), offset, w, h, pitch, fourcc);
}

void lx_mtl_release(void *obj) { if (obj) CFRelease(obj); }

// Scanout (cfg->present, kernel server): the flipped buffer's own pages as a texture, so presenting is a texture swap
// (no CPU copy). Textures are kept per buffer (file + geometry); a swapchain's buffers are wrapped once. A cached
// texture holds the file mapping, so the file (and its inode number, the key) stays alive while it is cached.
// shortcut: 4 entries, LRU (wlroots swapchains have up to 4 buffers); more buffers in rotation re-map each flip.
static struct scan { dev_t dev; ino_t ino; uint32_t geo[5]; uint64_t used; void *tex; } scans[4];
static pthread_mutex_t scan_lock = PTHREAD_MUTEX_INITIALIZER;

void *lx_mtl_scanout_texture(void *device, int fd, uint32_t w, uint32_t h, uint32_t pitch, uint32_t format,
                             uint32_t offset) {
	static uint64_t clock;
	struct stat st;
	if (fstat(fd, &st)) return NULL;
	uint32_t geo[5] = {w, h, pitch, format, offset};
	pthread_mutex_lock(&scan_lock);
	struct scan *e = &scans[0];
	for (int i = 0; i < 4; i++) {
		struct scan *c = &scans[i];
		if (c->tex && c->dev == st.st_dev && c->ino == st.st_ino && !memcmp(c->geo, geo, sizeof geo)) { e = c; goto hit; }
		if (c->used < e->used) e = c;  // least recently used (empty slots: 0)
	}
	void *t = file_texture(device, fd, offset, w, h, pitch, format);
	if (!t) { pthread_mutex_unlock(&scan_lock); return NULL; }
	lx_mtl_release(e->tex);
	*e = (struct scan){st.st_dev, st.st_ino, {w, h, pitch, format, offset}, 0, t};
hit:
	e->used = ++clock;
	void *r = (void *)CFRetain(e->tex);
	pthread_mutex_unlock(&scan_lock);
	return r;
}

// One pixel's 4 bytes as the texture reads them (tests: the texture sees the buffer's bytes).
uint32_t lx_mtl_pixel(void *tex, uint32_t x, uint32_t y) {
	uint32_t px = 0;
	[(__bridge id<MTLTexture>)tex getBytes:&px bytesPerRow:4 fromRegion:MTLRegionMake2D(x, y, 1, 1) mipmapLevel:0];
	return px;
}
