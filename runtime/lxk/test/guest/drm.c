// /dev/dri/card0 (lxk DRM/KMS emulation) with raw ioctls, as libdrm + wlroots' legacy KMS path use them:
// resources, connector/mode, plane type, dumb buffer + mmap, PRIME export/import, ADDFB2, SETCRTC, page flips
// completing with events at ~60 Hz.
#include <dirent.h>
#include <fcntl.h>
#include <stdlib.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define FAIL(...) do { printf("drm FAIL: " __VA_ARGS__); printf("\n"); return 1; } while (0)
#define IO(fd, req, p) (ioctl(fd, (unsigned long)(req), p) ? (perror(#req), 1) : 0)

struct modeinfo { uint32_t clock; uint16_t h[5], v[5]; uint32_t vrefresh, flags, type; char name[32]; };
struct card_res { uint64_t fb, crtc, conn, enc; uint32_t nfb, ncrtc, nconn, nenc, minw, maxw, minh, maxh; };
struct get_conn { uint64_t enc, modes, props, vals; uint32_t nmodes, nprops, nenc, enc_id, conn_id, type, type_id,
                  connection, mmw, mmh, subpixel, pad; };
struct crtc { uint64_t conns; uint32_t nconns, crtc_id, fb_id, x, y, gamma, valid; struct modeinfo mode; };
struct dumb { uint32_t h, w, bpp, flags, handle, pitch; uint64_t size; };
struct fb2 { uint32_t id, w, h, fmt, flags, handles[4], pitches[4], offsets[4]; uint64_t mod[4]; };
struct obj_props { uint64_t props, vals; uint32_t n, obj, type, pad; };
struct ev { uint32_t type, len; uint64_t user; uint32_t sec, usec, seq, crtc; };

static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec / 1e9; }

static int flip(int fd, uint32_t crtc, uint32_t fb, uint64_t user, struct ev *e) {
	struct { uint32_t crtc, fb, flags, res; uint64_t user; } f = {crtc, fb, 1, 0, user};
	if (IO(fd, 0xC01864B0, &f)) return -1;
	struct pollfd p = {fd, POLLIN, 0};
	if (poll(&p, 1, 2000) != 1) return -2;
	return read(fd, e, sizeof *e) == (ssize_t)sizeof *e ? 0 : -3;
}

// as logind does for a compositor: another process opens the device and sends it
static int sent(const char *path) {
	int sv[2], fd = -1;
	if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv)) return -1;
	union { struct cmsghdr h; char b[CMSG_SPACE(sizeof(int))]; } c = {0};
	char x = 0;
	struct iovec io = {&x, 1};
	struct msghdr m = {.msg_iov = &io, .msg_iovlen = 1, .msg_control = &c, .msg_controllen = sizeof c};
	pid_t p = fork();
	if (!p) {
		fd = open(path, O_RDWR | O_NONBLOCK | O_CLOEXEC);
		c.h.cmsg_level = SOL_SOCKET; c.h.cmsg_type = SCM_RIGHTS; c.h.cmsg_len = CMSG_LEN(sizeof fd);
		memcpy(CMSG_DATA(&c.h), &fd, sizeof fd);
		_exit(fd < 0 || sendmsg(sv[0], &m, 0) != 1);
	}
	close(sv[0]);
	if (recvmsg(sv[1], &m, 0) == 1 && m.msg_controllen >= CMSG_LEN(sizeof fd)) memcpy(&fd, CMSG_DATA(&c.h), sizeof fd);
	close(sv[1]);
	waitpid(p, 0, 0);
	return fd;
}

// sysfs as libudev-zero and libdrm walk it: /sys/dev/char/226:0 -> card0 (uevent, subsystem drm, device on the
// platform bus), and /dev/dri lists card0.
static int sysfs(void) {
	char p[4096], buf[512];
	if (!realpath("/sys/dev/char/226:0", p) || strcmp(strrchr(p, '/'), "/card0")) return 1;
	DIR *blk = opendir("/sys/dev/block");  // libudev-zero enumerate scans it (empty is fine)
	if (!blk) return 1;
	closedir(blk);
	FILE *f = fopen("/sys/class/drm/card0/uevent", "r");
	size_t n = f ? fread(buf, 1, sizeof buf - 1, f) : 0;
	if (f) fclose(f);
	buf[n] = 0;
	if (!strstr(buf, "DEVNAME=dri/card0") || !strstr(buf, "MAJOR=226")) return 2;
	ssize_t k = readlink("/sys/class/drm/card0/subsystem", buf, sizeof buf - 1);
	if (k < 0 || (buf[k] = 0, strcmp(strrchr(buf, '/'), "/drm"))) return 3;
	if (!realpath("/sys/class/drm/card0/device/subsystem", p) || strcmp(strrchr(p, '/'), "/platform")) return 4;
	DIR *d = opendir("/dev/dri");
	int seen = 0;
	for (struct dirent *e; d && (e = readdir(d));) seen |= !strcmp(e->d_name, "card0");
	if (d) closedir(d);
	return seen ? 0 : 5;
}

int main(void) {
	int sr = sysfs();
	if (sr) FAIL("sysfs step %d", sr);
	int fd = open("/dev/dri/card0", O_RDWR | O_CLOEXEC);
	if (fd < 0) FAIL("open");
	struct stat st;
	if (fstat(fd, &st) || !S_ISCHR(st.st_mode) || major(st.st_rdev) != 226) FAIL("fstat");
	char name[32] = "";
	struct { int maj, min, patch, pad; uint64_t nl; char *n; uint64_t dl; char *d; uint64_t sl; char *s; } ver =
	    {.nl = sizeof name - 1, .n = name};
	if (IO(fd, 0xC0406400, &ver) || strcmp(name, "lxkdrm")) FAIL("version [%s]", name);
	uint64_t cap[2] = {1, 0};
	if (IO(fd, 0xC010640C, cap) || cap[1] != 1) FAIL("cap dumb");
	uint64_t ccap[2] = {2, 1};  // universal planes
	if (IO(fd, 0x4010640D, ccap)) FAIL("client cap");

	struct card_res res = {0};
	if (IO(fd, 0xC04064A0, &res) || res.ncrtc != 1 || res.nconn != 1 || res.nenc != 1) FAIL("resources");
	uint32_t crtc_id, conn_id, enc_id;
	res.crtc = (uintptr_t)&crtc_id; res.conn = (uintptr_t)&conn_id; res.enc = (uintptr_t)&enc_id; res.nfb = 0;
	if (IO(fd, 0xC04064A0, &res)) FAIL("resources 2");

	struct get_conn gc = {.conn_id = conn_id};
	if (IO(fd, 0xC05064A7, &gc) || gc.nmodes != 1 || gc.connection != 1) FAIL("connector");
	struct modeinfo m;
	uint32_t encs[1], pids[4];
	uint64_t pvals[4];
	gc.modes = (uintptr_t)&m; gc.enc = (uintptr_t)encs; gc.props = (uintptr_t)pids; gc.vals = (uintptr_t)pvals;
	if (IO(fd, 0xC05064A7, &gc) || !m.h[0] || !m.v[0] || m.vrefresh != 60) FAIL("mode");
	struct { uint64_t value; uint32_t prop, conn; } dpms = {0, pids[0], conn_id};  // DPMS on (wlroots legacy modeset)
	if (gc.nprops < 1 || IO(fd, 0xC01064AB, &dpms)) FAIL("set DPMS");
	uint32_t enc[5] = {enc_id};
	if (IO(fd, 0xC01464A6, enc) || enc[2] != crtc_id) FAIL("encoder");

	struct { uint64_t ptr; uint32_t n, pad; } pr = {0};
	uint32_t plane;
	if (IO(fd, 0xC01064B5, &pr) || pr.n != 1) FAIL("planes");
	pr.ptr = (uintptr_t)&plane;
	if (IO(fd, 0xC01064B5, &pr)) FAIL("planes 2");
	struct obj_props op = {.obj = plane, .type = 0xeeeeeeee};
	if (IO(fd, 0xC02064B9, &op) || op.n < 1) FAIL("plane props");
	op.props = (uintptr_t)pids; op.vals = (uintptr_t)pvals;
	if (IO(fd, 0xC02064B9, &op)) FAIL("plane props 2");
	struct { uint64_t vals, enums; uint32_t id, flags; char name[32]; uint32_t nv, ne; } prop = {.id = pids[0]};
	if (IO(fd, 0xC04064AA, &prop) || strcmp(prop.name, "type") || pvals[0] != 1) FAIL("plane type");
	uint32_t magic = 0;  // wlroots' allocator reopens the card and authenticates the new fd
	if (IO(fd, 0x80046402, &magic) || !magic || IO(fd, 0x40046411, &magic)) FAIL("magic");
	struct obj_props any = {.obj = plane, .type = 0};  // DRM_MODE_OBJECT_ANY, as wlroots' get_drm_prop
	if (IO(fd, 0xC02064B9, &any) || any.n != op.n) FAIL("plane props by OBJECT_ANY");

	uint32_t w = m.h[0], h = m.v[0];
	struct dumb d = {.h = h, .w = w, .bpp = 32};
	if (IO(fd, 0xC02064B2, &d) || !d.handle || d.pitch < w * 4 || d.size < (uint64_t)d.pitch * h) FAIL("dumb");
	struct { uint32_t handle, pad; uint64_t off; } md = {d.handle};
	if (IO(fd, 0xC01064B3, &md)) FAIL("map dumb");
	uint32_t *px = mmap(0, d.size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, (off_t)md.off);
	if (px == MAP_FAILED) FAIL("mmap");
	for (uint32_t i = 0; i < d.size / 4; i++) px[i] = 0xff336699;

	struct { uint32_t handle, flags; int32_t fd; } pe = {d.handle, O_CLOEXEC | O_RDWR, -1};
	if (IO(fd, 0xC00C642D, &pe) || pe.fd < 0) FAIL("prime export");
	uint32_t *px2 = mmap(0, d.size, PROT_READ, MAP_SHARED, pe.fd, 0);
	if (px2 == MAP_FAILED || px2[d.size / 8] != 0xff336699) FAIL("dma-buf mmap");
	struct { uint32_t handle, flags; int32_t fd; } pi = {0, 0, pe.fd};
	if (IO(fd, 0xC00C642E, &pi) || pi.handle != d.handle) FAIL("prime import %u", pi.handle);
	struct { uint32_t handle, pad; } gc0 = {pi.handle};  // the importer closes its handle: the creator's stays valid
	if (IO(fd, 0x40086409, &gc0) || IO(fd, 0xC01064B3, &md)) FAIL("import close freed the buffer");

	struct fb2 f = {.w = w, .h = h, .fmt = 0x34325258 /* XR24 */, .handles = {d.handle}, .pitches = {d.pitch}};
	if (IO(fd, 0xC06864B8, &f) || !f.id) FAIL("addfb2");
	struct { uint32_t handle, pad; } gc_ = {d.handle};  // wlroots drops the handle at once: the fb keeps the buffer
	if (IO(fd, 0x40086409, &gc_)) FAIL("gem close");
	struct crtc c = {.conns = (uintptr_t)&conn_id, .nconns = 1, .crtc_id = crtc_id, .fb_id = f.id, .valid = 1, .mode = m};
	if (IO(fd, 0xC06864A2, &c)) FAIL("setcrtc");
	uint32_t cur[7] = {1 /* BO */, crtc_id, 0, 0, 0, 0, 0};  // hide the cursor (wlroots legacy commit)
	if (IO(fd, 0xC01C64A3, cur)) FAIL("cursor");
	struct crtc g = {.crtc_id = crtc_id};
	if (IO(fd, 0xC06864A1, &g) || g.fb_id != f.id) FAIL("getcrtc");

	struct ev e1, e2, e3;
	double t0 = now();
	int rc = flip(fd, crtc_id, f.id, 0x1234, &e1);
	if (rc || e1.type != 2 || e1.user != 0x1234 || e1.crtc != crtc_id) FAIL("flip 1 (%d)", rc);
	rc = flip(fd, crtc_id, f.id, 0x5678, &e2);
	if (rc || e2.user != 0x5678 || e2.seq <= e1.seq) FAIL("flip 2 (%d)", rc);
	rc = flip(fd, crtc_id, f.id, 0x9abc, &e3);
	double dt = now() - t0;
	// three completions on three distinct 60 Hz ticks: at least two periods, however late each event is read
	if (rc || e3.seq <= e2.seq) FAIL("flip 3 (%d)", rc);
	if (dt < 0.030 || dt > 0.5) FAIL("flip pacing %.3f s for 3 flips", dt);

	int fd2 = sent("/dev/dri/card0");
	if (fd2 < 0) FAIL("card from another process");
	if (fstat(fd2, &st) || !S_ISCHR(st.st_mode) || major(st.st_rdev) != 226) FAIL("fstat of a received card");
	memset(name, 0, sizeof name);
	ver.nl = sizeof name - 1;
	if (IO(fd2, 0xC0406400, &ver) || strcmp(name, "lxkdrm")) FAIL("version of a received card [%s]", name);
	rc = flip(fd2, crtc_id, f.id, 0xdef0, &e1);
	if (rc || e1.user != 0xdef0) FAIL("flip on a received card (%d)", rc);
	struct pollfd none = {fd, POLLIN, 0};
	if (poll(&none, 1, 30)) FAIL("its event came to another open card");
	for (int i = 0; i < 20; i++) {  // every open is a new one, closing it frees everything
		int o = open("/dev/dri/card0", O_RDWR | O_CLOEXEC);
		if (o < 0) FAIL("open %d", i);
		close(o);
	}

	struct crtc off = {.crtc_id = crtc_id};  // the screen off, as wlroots does when idle, and on again
	if (IO(fd, 0xC06864A2, &off) || IO(fd, 0xC06864A1, &g) || g.fb_id || g.valid) FAIL("crtc off");
	if (IO(fd, 0xC06864A2, &c) || IO(fd, 0xC06864A1, &g) || g.fb_id != f.id) FAIL("crtc on again");

	uint32_t id = f.id;
	if (IO(fd, 0xC00464AF, &id)) FAIL("rmfb");
	printf("drm ok %ux%u\n", w, h);
	return 0;
}
