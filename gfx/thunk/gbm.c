// libgbm.so.1 for lxk (ARCHITECTURE §6 "GPU compositing"): mesa's GBM ABI over lxk's DRM card. A bo is a DRM dumb
// buffer (a shared file in lxk, drm.c); its dma-buf fd is that file, which libEGL imports zero-copy as a Metal
// texture (egl_extra.c). Linear layout only (modifier DRM_FORMAT_MOD_LINEAR). Pure guest code: no host calls.
// shortcut: no gbm_surface (EGL window surfaces on GBM); wlroots and Xwayland allocate bos themselves. Upgrade when
// a client that renders through gbm_surface (kmscube, weston's gl-renderer) is needed.
#include <errno.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>

#define X __attribute__((visibility("default")))
#define FOURCC(a, b, c, d) ((uint32_t)(a) | (uint32_t)(b) << 8 | (uint32_t)(c) << 16 | (uint32_t)(d) << 24)
#define MOD_LINEAR 0ull
#define MOD_INVALID 0xffffffffffffffull

struct gbm_device { int fd; };
struct gbm_bo {
	struct gbm_device *dev;
	uint32_t w, h, stride, format, handle, offset;
	uint64_t size;
	void *user;
	void (*destroy_user)(struct gbm_bo *, void *);
	void *map;  // whole buffer, while mapped (gbm_bo_map)
};
union gbm_bo_handle { void *ptr; int32_t s32; uint32_t u32; int64_t s64; uint64_t u64; };
struct gbm_import_fd_data { int fd; uint32_t width, height, stride, format; };
struct gbm_import_fd_modifier_data { uint32_t width, height, format, num_fds; int fds[4], strides[4], offsets[4];
                                     uint64_t modifier; };
struct gbm_format_name_desc { char name[5]; };

static uint32_t real_format(uint32_t f) {  // GBM_BO_FORMAT_XRGB8888 = 0, GBM_BO_FORMAT_ARGB8888 = 1; others = fourcc
	f = f == 0 ? FOURCC('X', 'R', '2', '4') : f == 1 ? FOURCC('A', 'R', '2', '4') : f;
	return f == FOURCC('X', 'R', '2', '4') || f == FOURCC('A', 'R', '2', '4') || f == FOURCC('X', 'B', '2', '4') ||
	               f == FOURCC('A', 'B', '2', '4') ? f : 0;
}

X struct gbm_device *gbm_create_device(int fd) {
	struct gbm_device *d = malloc(sizeof *d);
	if (d) d->fd = fd;
	return d;
}
X void gbm_device_destroy(struct gbm_device *d) { free(d); }
X int gbm_device_get_fd(struct gbm_device *d) { return d->fd; }
X const char *gbm_device_get_backend_name(struct gbm_device *d) { return "lxk"; }
X int gbm_device_is_format_supported(struct gbm_device *d, uint32_t format, uint32_t usage) {
	return real_format(format) != 0;
}
X int gbm_device_get_format_modifier_plane_count(struct gbm_device *d, uint32_t format, uint64_t modifier) {
	return real_format(format) && modifier == MOD_LINEAR ? 1 : -1;
}

X struct gbm_bo *gbm_bo_create(struct gbm_device *dev, uint32_t w, uint32_t h, uint32_t format, uint32_t flags) {
	struct { uint32_t h, w, bpp, flags, handle, pitch; uint64_t size; } c = {h, w, 32, 0, 0, 0, 0};
	if (!(format = real_format(format))) { errno = EINVAL; return NULL; }
	struct gbm_bo *bo = calloc(1, sizeof *bo);
	if (!bo) return NULL;
	if (ioctl(dev->fd, 0xC02064B2 /* DRM_IOCTL_MODE_CREATE_DUMB */, &c)) { free(bo); return NULL; }
	*bo = (struct gbm_bo){.dev = dev, .w = w, .h = h, .stride = c.pitch, .format = format, .handle = c.handle,
	                      .size = c.size};
	return bo;
}
X struct gbm_bo *gbm_bo_create_with_modifiers2(struct gbm_device *dev, uint32_t w, uint32_t h, uint32_t format,
                                               const uint64_t *mods, unsigned count, uint32_t flags) {
	for (unsigned i = 0; i < count; i++)
		if (mods[i] == MOD_LINEAR || mods[i] == MOD_INVALID) return gbm_bo_create(dev, w, h, format, flags);
	if (count) { errno = EINVAL; return NULL; }
	return gbm_bo_create(dev, w, h, format, flags);
}
X struct gbm_bo *gbm_bo_create_with_modifiers(struct gbm_device *dev, uint32_t w, uint32_t h, uint32_t format,
                                              const uint64_t *mods, unsigned count) {
	return gbm_bo_create_with_modifiers2(dev, w, h, format, mods, count, 0);
}

// GBM_BO_IMPORT_FD (0x5503) / _FD_MODIFIER (0x5504): a dma-buf (one plane, linear) -> a handle on this device.
X struct gbm_bo *gbm_bo_import(struct gbm_device *dev, uint32_t type, void *buffer, uint32_t usage) {
	struct gbm_import_fd_modifier_data m = {0};
	if (type == 0x5503) {
		struct gbm_import_fd_data *f = buffer;
		m = (struct gbm_import_fd_modifier_data){f->width, f->height, f->format, 1, {f->fd}, {(int)f->stride}, {0},
		                                         MOD_LINEAR};
	} else if (type == 0x5504) m = *(struct gbm_import_fd_modifier_data *)buffer;
	else { errno = ENOSYS; return NULL; }  // wl_buffer / EGLImage imports
	uint32_t format = real_format(m.format);
	if (!format || m.num_fds != 1 || (m.modifier != MOD_LINEAR && m.modifier != MOD_INVALID)) { errno = EINVAL; return NULL; }
	struct { uint32_t handle, flags; int32_t fd; } p = {0, 0, m.fds[0]};
	if (ioctl(dev->fd, 0xC00C642E /* DRM_IOCTL_PRIME_FD_TO_HANDLE */, &p)) return NULL;
	off_t end = lseek(m.fds[0], 0, SEEK_END);
	struct gbm_bo *bo = calloc(1, sizeof *bo);
	if (!bo) return NULL;
	*bo = (struct gbm_bo){.dev = dev, .w = m.width, .h = m.height, .stride = (uint32_t)m.strides[0], .format = format,
	                      .handle = p.handle, .offset = (uint32_t)m.offsets[0], .size = end > 0 ? (uint64_t)end : 0};
	return bo;
}

X void gbm_bo_destroy(struct gbm_bo *bo) {
	if (bo->destroy_user) bo->destroy_user(bo, bo->user);
	if (bo->map) munmap(bo->map, bo->size);
	uint32_t c[2] = {bo->handle, 0};
	ioctl(bo->dev->fd, 0x40086409 /* DRM_IOCTL_GEM_CLOSE */, c);
	free(bo);
}

X uint32_t gbm_bo_get_width(struct gbm_bo *bo) { return bo->w; }
X uint32_t gbm_bo_get_height(struct gbm_bo *bo) { return bo->h; }
X uint32_t gbm_bo_get_stride(struct gbm_bo *bo) { return bo->stride; }
X uint32_t gbm_bo_get_stride_for_plane(struct gbm_bo *bo, int plane) { return plane ? 0 : bo->stride; }
X uint32_t gbm_bo_get_format(struct gbm_bo *bo) { return bo->format; }
X uint32_t gbm_bo_get_bpp(struct gbm_bo *bo) { return 32; }
X uint32_t gbm_bo_get_offset(struct gbm_bo *bo, int plane) { return plane ? 0 : bo->offset; }
X uint64_t gbm_bo_get_modifier(struct gbm_bo *bo) { return MOD_LINEAR; }
X int gbm_bo_get_plane_count(struct gbm_bo *bo) { return 1; }
X struct gbm_device *gbm_bo_get_device(struct gbm_bo *bo) { return bo->dev; }
X union gbm_bo_handle gbm_bo_get_handle(struct gbm_bo *bo) { return (union gbm_bo_handle){.u32 = bo->handle}; }
X union gbm_bo_handle gbm_bo_get_handle_for_plane(struct gbm_bo *bo, int plane) {
	return (union gbm_bo_handle){.s64 = plane ? -1 : bo->handle};
}
X int gbm_bo_get_fd(struct gbm_bo *bo) {  // a new dma-buf fd per call (the caller closes it), as in mesa
	struct { uint32_t handle, flags; int32_t fd; } p = {bo->handle, 02000000 | 02 /* DRM_CLOEXEC | DRM_RDWR */, -1};
	return ioctl(bo->dev->fd, 0xC00C642D /* DRM_IOCTL_PRIME_HANDLE_TO_FD */, &p) ? -1 : p.fd;
}
X int gbm_bo_get_fd_for_plane(struct gbm_bo *bo, int plane) { return plane ? -1 : gbm_bo_get_fd(bo); }
X void gbm_bo_set_user_data(struct gbm_bo *bo, void *data, void (*destroy)(struct gbm_bo *, void *)) {
	bo->user = data;
	bo->destroy_user = destroy;
}
X void *gbm_bo_get_user_data(struct gbm_bo *bo) { return bo->user; }

// CPU access: the dma-buf file itself, mapped shared (the GPU sees the same pages; no staging copy).
X void *gbm_bo_map(struct gbm_bo *bo, uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint32_t flags,
                   uint32_t *stride, void **map_data) {
	if (!bo->map) {
		int fd = gbm_bo_get_fd(bo);
		void *p = fd < 0 ? MAP_FAILED : mmap(NULL, bo->size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
		if (fd >= 0) close(fd);
		if (p == MAP_FAILED) return NULL;
		bo->map = p;
	}
	*stride = bo->stride;
	*map_data = bo->map;
	return (char *)bo->map + bo->offset + (size_t)y * bo->stride + (size_t)x * 4;
}
X void gbm_bo_unmap(struct gbm_bo *bo, void *map_data) {}  // kept until gbm_bo_destroy
X int gbm_bo_write(struct gbm_bo *bo, const void *buf, size_t count) {
	uint32_t stride;
	void *md, *p = gbm_bo_map(bo, 0, 0, bo->w, bo->h, 2, &stride, &md);
	if (!p) return -1;
	memcpy(p, buf, count);
	return 0;
}

X char *gbm_format_get_name(uint32_t format, struct gbm_format_name_desc *desc) {
	for (int i = 0; i < 4; i++) desc->name[i] = (char)(format >> 8 * i);
	desc->name[4] = 0;
	return desc->name;
}

X void *gbm_surface_create(struct gbm_device *d, uint32_t w, uint32_t h, uint32_t f, uint32_t fl) { errno = ENOSYS; return NULL; }
X void *gbm_surface_create_with_modifiers(struct gbm_device *d, uint32_t w, uint32_t h, uint32_t f, const uint64_t *m,
                                          unsigned c) { errno = ENOSYS; return NULL; }
X void *gbm_surface_create_with_modifiers2(struct gbm_device *d, uint32_t w, uint32_t h, uint32_t f,
                                           const uint64_t *m, unsigned c, uint32_t fl) { errno = ENOSYS; return NULL; }
X void gbm_surface_destroy(void *s) {}
X struct gbm_bo *gbm_surface_lock_front_buffer(void *s) { return NULL; }
X void gbm_surface_release_buffer(void *s, struct gbm_bo *bo) {}
X int gbm_surface_has_free_buffers(void *s) { return 0; }
