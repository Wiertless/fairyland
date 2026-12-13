// dma-buf -> Metal texture, zero-copy (ARCHITECTURE §6 "GPU compositing"). A guest dma-buf is a shared file (drm.c
// dumb buffer); mapping it MAP_SHARED and wrapping the pages in a no-copy MTLBuffer gives the GPU the same memory the
// CPU (other mappings, present) sees. The guest's libEGL (gfx/thunk/egl_extra.c) hands the texture to ANGLE as an
// EGLImage (EGL_ANGLE_metal_texture_client_buffer). Called from guest thunks through lx_gl_tab (gl.c), on the
// guest's thread and stack, outside lxk_entry: no lxk locks are taken here (lx_fd_host is a plain table read).
#include "lxk.h"
#include <errno.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#import <Metal/Metal.h>

#define FOURCC(a, b, c, d) ((uint32_t)(a) | (uint32_t)(b) << 8 | (uint32_t)(c) << 16 | (uint32_t)(d) << 24)

void *lx_mtl_dmabuf_texture(void *device, int fd, uint32_t offset, uint32_t w, uint32_t h, uint32_t pitch,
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
		int hfd = lx_fd_host(fd);
		struct stat st;
		if (!dev || hfd < 0 || fstat(hfd, &st)) { LOG("[lxk] dmabuf: bad fd %d", fd); return NULL; }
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

void lx_mtl_release(void *obj) { if (obj) CFRelease(obj); }
