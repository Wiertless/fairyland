// /dev/dri/card0: DRM/KMS emulation for software compositors (wlroots pixman renderer, legacy KMS API).
// One connector -> one encoder -> one CRTC with one primary plane and one mode (the host display's size).
// Dumb buffers are shared files (dma-buf fds = dups of them, mmap = the file); per process, not carried across
// fork (shortcut: GEM handles and framebuffers are this process's; a forked child that uses its parent's card fd
// sees none of them). SETCRTC / PAGE_FLIP hand the framebuffer's file to the kernel server, which presents it
// (cfg->present); a page flip completes one 60 Hz tick later with a DRM_EVENT_FLIP_COMPLETE on the card fd.
#include "lxk.h"
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

// Object ids (any distinct nonzero values).
enum { CONN_ID = 31, ENC_ID = 32, CRTC_ID = 33, PLANE_ID = 34, PROP_TYPE = 40, PROP_DPMS = 41, PROP_CRTC_ID = 42 };
enum { OBJ_CRTC = 0xcccccccc, OBJ_CONNECTOR = 0xc0c0c0c0, OBJ_ENCODER = 0xe0e0e0e0, OBJ_PLANE = 0xeeeeeeee };
#define FOURCC(a, b, c, d) ((uint32_t)(a) | (uint32_t)(b) << 8 | (uint32_t)(c) << 16 | (uint32_t)(d) << 24)
static const uint32_t formats[] = {FOURCC('X', 'R', '2', '4'), FOURCC('A', 'R', '2', '4')};

struct modeinfo {  // struct drm_mode_modeinfo
	uint32_t clock;
	uint16_t hdisplay, hsync_start, hsync_end, htotal, hskew, vdisplay, vsync_start, vsync_end, vtotal, vscan;
	uint32_t vrefresh, flags, type;
	char name[32];
};

static uint32_t disp_w = 1920, disp_h = 1080;  // shortcut: fixed until the host reports its display (lx_drm_set_size)
void lx_drm_set_size(uint32_t w, uint32_t h) { if (w && h) { disp_w = w; disp_h = h; } }
long lx_drm_size_local(void) { return (long)disp_w << 16 | disp_h; }

static struct modeinfo mode(void) {
	struct modeinfo m = {0};
	m.hdisplay = (uint16_t)disp_w; m.hsync_start = (uint16_t)(disp_w + 8); m.hsync_end = (uint16_t)(disp_w + 40);
	m.htotal = (uint16_t)(disp_w + 80);
	m.vdisplay = (uint16_t)disp_h; m.vsync_start = (uint16_t)(disp_h + 3); m.vsync_end = (uint16_t)(disp_h + 8);
	m.vtotal = (uint16_t)(disp_h + 20);
	m.vrefresh = 60;
	m.clock = (uint32_t)((uint64_t)m.htotal * m.vtotal * 60 / 1000);
	m.type = 1 << 3 | 1 << 6;  // DRM_MODE_TYPE_PREFERRED | DRIVER
	m.flags = 0x5;             // PHSYNC | PVSYNC
	snprintf(m.name, sizeof m.name, "%ux%u", disp_w, disp_h);
	return m;
}

// ---- per process state ----
#define NGEM 256
#define NFB 256
// refs: one per create/import (Linux handles are per DRM fd; here all fds share one table, so imports of the
// same buffer share a handle and each GEM_CLOSE/DESTROY_DUMB drops one)
static struct gem { int fd; uint64_t size; uint32_t w, h, pitch, refs; } gems[NGEM];  // handle = index + 1; fd -1 = free
// fd: the fb's own dup of the buffer file (Linux fbs hold a BO reference: wlroots GEM_CLOSEs right after ADDFB2)
static struct fb { uint32_t handle, w, h, pitch, format, offset; int fd; } fbs[NFB];   // fb id = index + 1; handle 0 = free
static struct card { ino_t ino; int evw; } cards[8];                            // event write end per open card
static uint32_t cur_fb;                                                         // scanned out (this process's view)
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t cv = PTHREAD_COND_INITIALIZER;
static struct flip { int evw; uint64_t user, due_ns; } flips[16];
static int nflips;
static uint32_t seq;
static int inited;

static uint64_t now_ns(void) {
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

// Flip completions, one per 60 Hz tick (the guest's frame pacing comes from these).
static void *ticker(void *arg) {
	(void)arg;
	pthread_mutex_lock(&lock);
	for (;;) {
		while (!nflips) pthread_cond_wait(&cv, &lock);
		uint64_t t = now_ns();
		if (flips[0].due_ns > t) {
			pthread_mutex_unlock(&lock);
			struct timespec d = {0, (long)(flips[0].due_ns - t)};
			nanosleep(&d, NULL);
			pthread_mutex_lock(&lock);
			continue;
		}
		struct flip f = flips[0];
		memmove(flips, flips + 1, sizeof *flips * (size_t)--nflips);
		t = now_ns();
		struct { uint32_t type, length; uint64_t user_data; uint32_t tv_sec, tv_usec, sequence, crtc_id; } ev = {
		    .type = 2 /* DRM_EVENT_FLIP_COMPLETE */, .length = 32, .user_data = f.user,
		    .tv_sec = (uint32_t)(t / 1000000000ull), .tv_usec = (uint32_t)(t % 1000000000ull / 1000),
		    .sequence = ++seq, .crtc_id = CRTC_ID};
		pthread_mutex_unlock(&lock);
		(void)!write(f.evw, &ev, sizeof ev);
		pthread_mutex_lock(&lock);
	}
	return NULL;
}

int lx_drm_used;
static void init_once(void) {  // caller holds lock
	lx_drm_used = 1;
	if (inited) return;
	inited = 1;
	for (int i = 0; i < NGEM; i++) gems[i].fd = -1;
	pthread_t th;
	pthread_attr_t at;
	pthread_attr_init(&at);
	pthread_attr_setdetachstate(&at, PTHREAD_CREATE_DETACHED);
	pthread_create(&th, &at, ticker, NULL);
	pthread_attr_destroy(&at);
}

// open("/dev/dri/card0"): a socket whose other end carries the DRM events. Returns a host fd or -errno.
long lx_drm_open(void) {
	int sv[2];
	if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv)) return lx_err(errno);
	fcntl(sv[1], F_SETFD, FD_CLOEXEC);
	shutdown(sv[0], SHUT_WR);  // the guest's end only reads events
	struct stat st;
	fstat(sv[0], &st);
	long sz = lk_drm_size();  // the display lives in the server process (the app's window)
	pthread_mutex_lock(&lock);
	if (sz > 0) lx_drm_set_size((uint32_t)(sz >> 16), (uint32_t)(sz & 0xffff));
	init_once();
	int i = 0;
	while (i < 8 && cards[i].evw > 0) i++;
	if (i == 8) { pthread_mutex_unlock(&lock); close(sv[0]); close(sv[1]); return -24; }
	cards[i] = (struct card){st.st_ino, sv[1]};
	pthread_mutex_unlock(&lock);
	return sv[0];
}

static int evw_of(int host) {  // caller holds lock
	struct stat st;
	if (fstat(host, &st)) return -1;
	for (int i = 0; i < 8; i++) if (cards[i].evw > 0 && cards[i].ino == st.st_ino) return cards[i].evw;
	return -1;
}

static struct gem *gem(uint32_t h) { return h && h <= NGEM && gems[h - 1].fd >= 0 ? &gems[h - 1] : NULL; }
static struct fb *fb(uint32_t id) { return id && id <= NFB && fbs[id - 1].handle ? &fbs[id - 1] : NULL; }

static uint32_t new_gem(int fd, uint64_t size, uint32_t w, uint32_t h, uint32_t pitch) {  // caller holds lock
	for (uint32_t i = 0; i < NGEM; i++)
		if (gems[i].fd < 0) { gems[i] = (struct gem){fd, size, w, h, pitch, 1}; return i + 1; }
	close(fd);
	return 0;
}

static long show(uint32_t id) {  // caller holds lock
	struct fb *f = fb(id);
	if (!f) return -2;
	cur_fb = id;
	uint32_t geo[5] = {f->w, f->h, f->pitch, f->format, f->offset};
	return lk_drm_present(f->fd, geo);
}

static long put_ids(uint64_t ptr, uint32_t count, const uint32_t *ids, uint32_t n) {
	return ptr && count >= n ? lx_copy((void *)ptr, ids, n * 4) : 0;
}

// Property ids/values of an object (for drmModeObjectGetProperties): planes have "type" (primary),
// connectors "DPMS" (on) and planes "CRTC_ID".
static uint32_t props_of(uint32_t obj, uint32_t type, uint32_t *ids, uint64_t *vals) {
	// type 0 = DRM_MODE_OBJECT_ANY (wlroots reads property values that way): object ids are unique
	if ((type == OBJ_PLANE || !type) && obj == PLANE_ID) {
		ids[0] = PROP_TYPE; vals[0] = 1;  // DRM_PLANE_TYPE_PRIMARY
		ids[1] = PROP_CRTC_ID; vals[1] = CRTC_ID;
		return 2;
	}
	if ((type == OBJ_CONNECTOR || !type) && obj == CONN_ID) { ids[0] = PROP_DPMS; vals[0] = 0; return 1; }
	return 0;
}

static long card_ioctl(int host, unsigned long req, void *arg);
long lx_drm_ioctl(int host, unsigned long req, void *garg) {  // on a copy of the argument, as Linux
	uint64_t arg[32];
	size_t n = req >> 16 & 0x3fff;
	if (n > sizeof arg) return -22;
	if (n && lx_copy(arg, garg, n)) return -14;
	long r = card_ioctl(host, req, arg);
	return n && lx_copy(garg, arg, n) ? -14 : r;
}

static long card_ioctl(int host, unsigned long req, void *arg) {
	uint32_t *u = arg;
	long r = 0;
	pthread_mutex_lock(&lock);
	init_once();
	switch (req) {
	case 0xC0406400: {  // VERSION
		struct { int32_t maj, min, patch, pad; uint64_t name_len; char *name; uint64_t date_len; char *date;
		         uint64_t desc_len; char *desc; } *v = arg;
		const char *s[3] = {"lxkdrm", "20261212", "lxk DRM/KMS for software rendering"};
		v->maj = 1; v->min = 0; v->patch = 0;
		uint64_t *lens[3] = {&v->name_len, &v->date_len, &v->desc_len};
		char *bufs[3] = {v->name, v->date, v->desc};
		for (int i = 0; i < 3; i++) {
			size_t n = strlen(s[i]);
			if (bufs[i] && *lens[i] && lx_copy(bufs[i], s[i], n < *lens[i] ? n : *lens[i])) r = -14;
			*lens[i] = n;
		}
		break;
	}
	case 0xC010640C: {  // GET_CAP
		uint64_t *c = arg;
		switch (c[0]) {
		case 0x1: c[1] = 1; break;           // DUMB_BUFFER
		case 0x2: c[1] = 0; break;           // VBLANK_HIGH_CRTC
		case 0x3: c[1] = 24; break;          // DUMB_PREFERRED_DEPTH
		case 0x4: c[1] = 0; break;           // DUMB_PREFER_SHADOW
		case 0x5: c[1] = 1 | 2; break;       // PRIME: import | export
		case 0x6: c[1] = 1; break;           // TIMESTAMP_MONOTONIC
		case 0x7: c[1] = 0; break;           // ASYNC_PAGE_FLIP
		case 0x8: case 0x9: c[1] = 64; break; // CURSOR_WIDTH/HEIGHT
		case 0x10: c[1] = 0; break;          // ADDFB2_MODIFIERS
		case 0x11: c[1] = 1; break;          // PAGE_FLIP_TARGET
		case 0x12: c[1] = 1; break;          // CRTC_IN_VBLANK_EVENT
		case 0x13: c[1] = 0; break;          // SYNCOBJ
		default: r = -22;
		}
		break;
	}
	case 0x4010640D: {  // SET_CLIENT_CAP: universal planes yes, atomic no (legacy KMS only)
		uint64_t *c = arg;
		if (c[0] == 3) r = -95;  // DRM_CLIENT_CAP_ATOMIC: EOPNOTSUPP
		break;
	}
	case 0x641E: case 0x641F: break;  // SET_MASTER, DROP_MASTER
	case 0x80046402: {                // GET_MAGIC: any token; every fd is authenticated (one client per card)
		static uint32_t magic;
		u[0] = ++magic;
		break;
	}
	case 0x40046411: break;           // AUTH_MAGIC
	case 0x40086409: {                // GEM_CLOSE
		struct gem *g = gem(u[0]);
		if (!g) { r = -22; break; }
		if (!--g->refs) { close(g->fd); g->fd = -1; }
		break;
	}
	case 0xC04064A0: {  // MODE_GETRESOURCES
		uint64_t *p = arg;  // fb, crtc, connector, encoder id arrays
		uint32_t *n = u + 8;
		uint32_t ids_fb[NFB], nf = 0;
		for (uint32_t i = 0; i < NFB; i++) if (fbs[i].handle) ids_fb[nf++] = i + 1;
		uint32_t crtc = CRTC_ID, conn = CONN_ID, enc = ENC_ID;
		r = put_ids(p[0], n[0], ids_fb, nf) | put_ids(p[1], n[1], &crtc, 1) | put_ids(p[2], n[2], &conn, 1) | put_ids(p[3], n[3], &enc, 1);
		n[0] = nf; n[1] = n[2] = n[3] = 1;
		n[4] = 1; n[5] = 8192; n[6] = 1; n[7] = 8192;  // min/max width, min/max height
		break;
	}
	case 0xC06864A1: {  // MODE_GETCRTC
		if (u[3] != CRTC_ID) { r = -2; break; }
		u[4] = cur_fb; u[5] = u[6] = 0; u[7] = 0;  // fb_id, x, y, gamma_size
		u[8] = cur_fb != 0;                         // mode_valid
		struct modeinfo m = mode();
		memcpy(u + 9, &m, sizeof m);
		break;
	}
	case 0xC06864A2: {  // MODE_SETCRTC
		if (u[3] != CRTC_ID) { r = -2; break; }
		if (u[4] == 0 || u[4] == (uint32_t)-1) { if (!u[4]) cur_fb = 0; break; }  // disable / keep fb
		r = show(u[4]);
		break;
	}
	case 0xC01464A6:  // MODE_GETENCODER
		if (u[0] != ENC_ID) { r = -2; break; }
		u[1] = 2; u[2] = CRTC_ID; u[3] = 1; u[4] = 0;  // TMDS; possible_crtcs bit 0
		break;
	case 0xC05064A7: {  // MODE_GETCONNECTOR
		uint64_t *p = arg;  // encoders, modes, props, prop_values
		uint32_t *n = u + 8;  // count_modes, count_props, count_encoders, encoder_id, connector_id, type, type_id,
		                      // connection, mm_width, mm_height, subpixel
		if (n[4] != CONN_ID) { r = -2; break; }
		struct modeinfo m = mode();
		if (p[1] && n[0] >= 1) r = lx_copy((void *)p[1], &m, sizeof m);
		uint32_t enc = ENC_ID;
		r |= put_ids(p[0], n[2], &enc, 1);
		uint32_t pid[4];
		uint64_t pv[4];
		uint32_t np = props_of(CONN_ID, OBJ_CONNECTOR, pid, pv);
		if (n[1] >= np) r |= put_ids(p[2], n[1], pid, np) | (p[3] ? lx_copy((void *)p[3], pv, np * 8) : 0);
		n[0] = 1; n[1] = np; n[2] = 1; n[3] = ENC_ID;
		n[5] = 14; n[6] = 1;  // DRM_MODE_CONNECTOR_eDP
		n[7] = 1;             // connected
		n[8] = disp_w * 254 / 2640; n[9] = disp_h * 254 / 2640;  // ~264 dpi (iPad)
		n[10] = 1;            // SubPixelUnknown
		break;
	}
	case 0xC04064AA: {  // MODE_GETPROPERTY
		struct { uint64_t values_ptr, enum_ptr; uint32_t prop_id, flags; char name[32]; uint32_t count_values,
		         count_enum; } *pr = arg;
		const char *nm = pr->prop_id == PROP_TYPE ? "type" : pr->prop_id == PROP_DPMS ? "DPMS"
		                 : pr->prop_id == PROP_CRTC_ID ? "CRTC_ID" : NULL;
		if (!nm) { r = -2; break; }
		memset(pr->name, 0, sizeof pr->name);
		strcpy(pr->name, nm);
		pr->flags = pr->prop_id == PROP_CRTC_ID ? 1u << 6 /* OBJECT */ : 1u << 3 /* ENUM */;
		pr->count_values = 0;
		pr->count_enum = 0;  // shortcut: no enum names (wlroots reads plane type by value)
		break;
	}
	case 0xC01C64A3:    // MODE_CURSOR {u32 flags, crtc_id; i32 x, y; u32 w, h, handle}
	case 0xC02464BB:    // MODE_CURSOR2 (+ hot_x, hot_y): wlroots legacy fails the whole commit if these fail
		// shortcut: no hardware cursor plane; the cursor is not drawn unless the compositor draws it (WLR_NO_HARDWARE_CURSORS)
		r = u[1] == CRTC_ID ? 0 : -2;
		break;
	case 0xC01064AB: {  // MODE_CONNECTOR_SETPROPERTY {u64 value; u32 prop_id, connector_id}: wlroots legacy DPMS
		struct { uint64_t value; uint32_t prop, conn; } *sp = arg;
		r = sp->conn == CONN_ID && sp->prop == PROP_DPMS && sp->value <= 3 ? 0 : -22;  // shortcut: display never sleeps
		break;
	}
	case 0xC01864BA: {  // MODE_OBJ_SETPROPERTY {u64 value; u32 prop_id, obj_id, obj_type}
		struct { uint64_t value; uint32_t prop, obj, type; } *sp = arg;
		r = sp->obj == CONN_ID && sp->prop == PROP_DPMS && sp->value <= 3 ? 0 : -22;
		break;
	}
	case 0xC02064B9: {  // MODE_OBJ_GETPROPERTIES
		uint64_t *p = arg;
		uint32_t pid[4];
		uint64_t pv[4];
		uint32_t np = props_of(u[5], u[6], pid, pv);
		if (u[4] >= np && np) r = put_ids(p[0], u[4], pid, np) | (p[1] ? lx_copy((void *)p[1], pv, np * 8) : 0);
		u[4] = np;
		break;
	}
	case 0xC01064B5: {  // MODE_GETPLANERESOURCES
		uint64_t *p = arg;
		uint32_t pl = PLANE_ID;
		r = put_ids(p[0], u[2], &pl, 1);
		u[2] = 1;
		break;
	}
	case 0xC02064B6: {  // MODE_GETPLANE
		if (u[0] != PLANE_ID) { r = -2; break; }
		uint64_t *fmt_ptr = (uint64_t *)(u + 6);
		uint32_t nfmt = sizeof formats / 4;
		if (*fmt_ptr && u[5] >= nfmt) r = lx_copy((void *)*fmt_ptr, formats, sizeof formats);
		u[1] = cur_fb ? CRTC_ID : 0; u[2] = cur_fb; u[3] = 1; u[4] = 0; u[5] = nfmt;
		break;
	}
	case 0xC01C64AE: {  // MODE_ADDFB (bpp 32 / depth 24 -> XRGB8888, depth 32 -> ARGB8888)
		struct gem *g = gem(u[6]);
		if (!g || u[4] != 32) { r = -22; break; }
		uint32_t i = 0;
		while (i < NFB && fbs[i].handle) i++;
		if (i == NFB) { r = -28; break; }
		int d = fcntl(g->fd, F_DUPFD_CLOEXEC, 3);
		if (d < 0) { r = lx_err(errno); break; }
		fbs[i] = (struct fb){u[6], u[1], u[2], u[3], u[5] == 32 ? formats[1] : formats[0], 0, d};
		u[0] = i + 1;
		break;
	}
	case 0xC06864B8: {  // MODE_ADDFB2: one plane, 32-bit RGB
		struct gem *g = gem(u[5]);
		if (!g || (u[3] != formats[0] && u[3] != formats[1])) { r = -22; break; }
		uint32_t i = 0;
		while (i < NFB && fbs[i].handle) i++;
		if (i == NFB) { r = -28; break; }
		int d = fcntl(g->fd, F_DUPFD_CLOEXEC, 3);
		if (d < 0) { r = lx_err(errno); break; }
		fbs[i] = (struct fb){u[5], u[1], u[2], u[9], u[3], u[13], d};
		u[0] = i + 1;
		break;
	}
	case 0xC00464AF: {  // MODE_RMFB
		struct fb *f = fb(u[0]);
		if (!f) { r = -2; break; }
		if (cur_fb == u[0]) cur_fb = 0;
		close(f->fd);
		f->handle = 0;
		break;
	}
	case 0xC01864B0: {  // MODE_PAGE_FLIP
		if (u[0] != CRTC_ID) { r = -2; break; }
		if (nflips == 16) { r = -16; break; }  // EBUSY
		r = show(u[1]);
		if (r || !(u[2] & 1)) break;  // DRM_MODE_PAGE_FLIP_EVENT
		int evw = evw_of(host);
		if (evw < 0) break;
		uint64_t t = now_ns(), tick = 1000000000ull / 60;
		uint64_t due = (t / tick + 1) * tick;
		if (nflips && flips[nflips - 1].due_ns >= due) due = flips[nflips - 1].due_ns + tick;
		flips[nflips++] = (struct flip){evw, *(uint64_t *)(u + 4), due};
		pthread_cond_signal(&cv);
		break;
	}
	case 0xC01864B1:  // MODE_DIRTYFB: show it again if it is the scanout
		if (u[0] == cur_fb) r = show(cur_fb);
		break;
	case 0xC02064B2: {  // MODE_CREATE_DUMB
		uint32_t h = u[0], w = u[1], bpp = u[2];
		if (!w || !h || w > 16384 || h > 16384 || !bpp || bpp > 32) { r = -22; break; }
		// pitch: Metal's linear-texture row alignment (metal.m: GPU rendering into the buffer through a dma-buf);
		// size: whole 16 KiB pages, so a no-copy MTLBuffer over the file mapping ends at EOF
		uint32_t pitch = (w * ((bpp + 7) / 8) + 255) & ~255u;
		uint64_t size = ((uint64_t)pitch * h + 16383) & ~16383ull;
		char path[1200];
		static _Atomic int n;
		snprintf(path, sizeof path, "%s/dumb.%d.%d", lxk_cfg->cache, getpid(), n++);
		int fd = open(path, O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
		if (fd < 0) { r = lx_err(errno); break; }
		unlink(path);
		if (ftruncate(fd, (off_t)size)) { r = lx_err(errno); close(fd); break; }
		uint32_t handle = new_gem(fd, size, w, h, pitch);
		if (!handle) { r = -28; break; }
		u[4] = handle; u[5] = pitch;
		*(uint64_t *)(u + 6) = size;
		break;
	}
	case 0xC01064B3: {  // MODE_MAP_DUMB: mmap offset = handle << 32 (lx_drm_mmap_fd)
		if (!gem(u[0])) { r = -2; break; }
		*(uint64_t *)(u + 2) = (uint64_t)u[0] << 32;
		break;
	}
	case 0xC00464B4: {  // MODE_DESTROY_DUMB
		struct gem *g = gem(u[0]);
		if (!g) { r = -22; break; }
		if (!--g->refs) { close(g->fd); g->fd = -1; }
		break;
	}
	case 0xC00C642D: {  // PRIME_HANDLE_TO_FD: the dma-buf is a dup of the buffer's file (mmap-able like one)
		struct gem *g = gem(u[0]);
		if (!g) { r = -2; break; }
		int d = fcntl(g->fd, F_DUPFD_CLOEXEC, 3);
		if (d < 0) { r = lx_err(errno); break; }
		pthread_mutex_unlock(&lock);
		long gfd = lx_fd_install(d, 0, -1, (u[1] & 02000000) != 0, 0);
		pthread_mutex_lock(&lock);
		if (gfd < 0) { r = gfd; break; }
		u[2] = (uint32_t)gfd;
		break;
	}
	case 0xC00C642E: {  // PRIME_FD_TO_HANDLE: the same file again -> its handle, else a new one
		int h = lx_fd_host((int)u[2]);
		struct stat a, b;
		if (h < 0 || fstat(h, &a)) { r = -9; break; }
		uint32_t found = 0;
		for (uint32_t i = 0; i < NGEM && !found; i++)
			if (gems[i].fd >= 0 && !fstat(gems[i].fd, &b) && a.st_ino == b.st_ino && a.st_dev == b.st_dev) found = i + 1;
		if (found) gems[found - 1].refs++;
		else found = new_gem(fcntl(h, F_DUPFD_CLOEXEC, 3), (uint64_t)a.st_size, 0, 0, 0);
		if (!found) { r = -28; break; }
		u[0] = found;
		break;
	}
	default:
		r = -22;  // shortcut: unknown DRM ioctls fail with EINVAL (atomic, vblank, cursor, gamma)
	}
	pthread_mutex_unlock(&lock);
	return r;
}

// mmap(card fd, MAP_DUMB offset): a dup of the buffer's file and the offset in it, or -errno.
long lx_drm_mmap_fd(uint64_t off, uint64_t *file_off) {
	pthread_mutex_lock(&lock);
	struct gem *g = gem((uint32_t)(off >> 32));
	int d = g ? fcntl(g->fd, F_DUPFD_CLOEXEC, 3) : -1;
	pthread_mutex_unlock(&lock);
	if (!g) return -22;
	*file_off = off & 0xffffffffull;
	return d < 0 ? lx_err(errno) : d;
}
