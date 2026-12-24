// What the Darwin calls cost that lxk is built from: hostcost [DIR [WRAPPER.lxw...]] (files are made in DIR). Lines:
// "cost NAME VALUE UNIT", each the median of 9 rounds. macOS: cc -O2 hostcost.c; the app runs the same file on the
// iPad (no processes there: HOSTCOST_APP leaves those lines out).
// hostcost --exit: does nothing (to time a process start); --spawn PROGRAM ARGS: times starting PROGRAM.
#include <errno.h>
#include <fcntl.h>
#include <ftw.h>
#include <mach/mach.h>
#include <os/os_sync_wait_on_address.h>
#include <pthread.h>
#include <signal.h>
#include <spawn.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/attr.h>
#include <sys/event.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <sys/xattr.h>
#include <time.h>
#include <unistd.h>
#include "../meta.h"

#define PG 16384ull
static uint64_t now(void) { return clock_gettime_nsec_np(CLOCK_UPTIME_RAW); }
static void (*say)(const char *);
static void line(const char *name, double v, const char *unit) {
	char b[160];
	snprintf(b, sizeof b, "cost %-34s %10.2f %s", name, v, unit);
	say(b);
}
static void note(const char *f, ...) {
	char b[300];
	va_list ap;
	va_start(ap, f);
	vsnprintf(b, sizeof b, f, ap);
	va_end(ap);
	say(b);
}
static int cmp(const void *a, const void *b) { double x = *(const double *)a, y = *(const double *)b; return (x > y) - (x < y); }
static double median(double *v, int n) { qsort(v, (size_t)n, sizeof *v, cmp); return v[n / 2]; }
#define ROUNDS 9
#define COST(name, n, ...) do { double v_[ROUNDS]; for (int r_ = 0; r_ < ROUNDS; r_++) { uint64_t t_ = now(); \
	for (int i = 0; i < (n); i++) { __VA_ARGS__; } v_[r_] = (double)(now() - t_) / (n) / 1e3; } \
	line(name, median(v_, ROUNDS), "us"); } while (0)
static volatile uint64_t sink;

// ---- files ----
#ifndef EF_NO_XATTRS
#define EF_NO_XATTRS 2
#endif
struct attrs { uint32_t len; attribute_set_t ret; uint8_t b[400]; } __attribute__((packed));
static int getattrs(int dir, const char *p, struct attrs *a) {  // what stat gives, and whether there are xattrs
	struct attrlist l = {.bitmapcount = ATTR_BIT_MAP_COUNT,
		.commonattr = ATTR_CMN_RETURNED_ATTRS | ATTR_CMN_DEVID | ATTR_CMN_OBJTYPE | ATTR_CMN_CRTIME | ATTR_CMN_MODTIME | ATTR_CMN_CHGTIME |
		              ATTR_CMN_ACCTIME | ATTR_CMN_OWNERID | ATTR_CMN_GRPID | ATTR_CMN_ACCESSMASK | ATTR_CMN_FLAGS | ATTR_CMN_FILEID,
		.fileattr = ATTR_FILE_LINKCOUNT | ATTR_FILE_TOTALSIZE | ATTR_FILE_ALLOCSIZE | ATTR_FILE_DEVTYPE,
		.forkattr = ATTR_CMNEXT_EXT_FLAGS};
	return getattrlistat(dir, p, &l, a, sizeof *a, FSOPT_NOFOLLOW | FSOPT_NOFOLLOW_ANY | FSOPT_ATTR_CMN_EXTENDED | FSOPT_PACK_INVAL_ATTRS);
}

// Does lx_stat_x (meta.h) say what lstat and listxattr say?
static struct { int files, wrong, none, some, liar, cannot; } xs;
static int same_stat(const char *p, const struct stat *was, int type, struct FTW *w) {
	(void)was, (void)type, (void)w;
	struct stat a, b;
	if (lstat(p, &a)) return 0;
	int fd = S_ISREG(a.st_mode) ? open(p, O_RDONLY) : -1;
	for (int k = 0; k < (fd < 0 ? 1 : 2); k++) {
		int x = lx_stat_x(k ? fd : -1, p, &b);
		xs.files++;
		if (x < 0) { if (xs.cannot++ < 5) note("xstat: %s (%o): %s", p, a.st_mode, strerror(errno)); continue; }
		ssize_t n = listxattr(p, NULL, 0, XATTR_NOFOLLOW);
		if (x) xs.none++; else xs.some++;
		if (x && n > 0 && xs.liar++ < 5) note("xstat: %s has xattrs, but it was not said", p);
#define F(f) (a.f != b.f)
		if (F(st_dev) || F(st_mode) || F(st_nlink) || F(st_ino) || F(st_uid) || F(st_gid) || F(st_size) || F(st_blocks) || F(st_blksize) || F(st_flags) ||
		    F(st_mtimespec.tv_sec) || F(st_mtimespec.tv_nsec) || F(st_ctimespec.tv_sec) || F(st_ctimespec.tv_nsec) || F(st_atimespec.tv_sec) ||
		    F(st_atimespec.tv_nsec) || F(st_birthtimespec.tv_sec))
			if (xs.wrong++ < 12) note("xstat: %s%s: dev %d/%d mode %o/%o nlink %d/%d size %lld/%lld blocks %lld/%lld blksize %d/%d flags %#x/%#x mtime %ld/%ld ctime %ld/%ld", p, k ? " (fd)" : "",
			                          a.st_dev, b.st_dev, a.st_mode, b.st_mode, a.st_nlink, b.st_nlink, a.st_size, b.st_size, a.st_blocks, b.st_blocks, a.st_blksize, b.st_blksize,
			                          a.st_flags, b.st_flags, a.st_mtimespec.tv_sec, b.st_mtimespec.tv_sec, a.st_ctimespec.tv_sec, b.st_ctimespec.tv_sec);
	}
	if (fd >= 0) close(fd);
	return xs.files > 60000;
}
static void check_xstat(const char *dir) {
	char d[1024];
	memset(&xs, 0, sizeof xs);
	if (!realpath(dir, d)) return;
	nftw(d, same_stat, 32, FTW_PHYS);
	note("xstat: %s: %d looked at, %d differ, %d cannot be asked, %d without xattrs, %d may have some, %d wrongly without", d, xs.files, xs.wrong, xs.cannot, xs.none, xs.some, xs.liar);
}

static void files(const char *dir) {
	char d[900], p[1024], deep[1024], q[1024], x[1024], mark[1024], path[1024];
	if (!realpath(dir, d)) { note("cost: no %s", dir); return; }
	snprintf(deep, sizeof deep, "%s", d);
	for (int i = 0; i < 6; i++) { strcat(deep, "/hostcost.d"); mkdir(deep, 0755); }
	snprintf(p, sizeof p, "%s/hostcost.f", d);
	snprintf(q, sizeof q, "%s/f", deep);
	snprintf(x, sizeof x, "%s/x", deep);
	snprintf(mark, sizeof mark, "%s/hostcost.tmp", d);
	for (int k = 0; k < 3; k++) {
		int fd = open(k == 0 ? p : k == 1 ? q : x, O_RDWR | O_CREAT | O_TRUNC, 0644);
		char b[4096] = "x";
		if (fd < 0 || write(fd, b, sizeof b) != sizeof b) { note("cost: cannot write in %s", d); return; }
		if (k == 2) fsetxattr(fd, "com.fairyland.other", "v", 1, 0, 0);
		close(fd);
	}
	int comps = 0;
	for (const char *c = q; *c; c++) comps += *c == '/';
	note("cost: deep path has %d components", comps);
	struct stat st;
	struct attrs a;
	char b[256];
	const int n = 20000;
	COST("getppid", n, sink += (uint64_t)getppid());
	COST("stat", n, stat(p, &st));
	COST("stat deep", n, stat(q, &st));
	COST("fstatat NOFOLLOW_ANY deep", n, fstatat(AT_FDCWD, q, &st, AT_SYMLINK_NOFOLLOW | AT_SYMLINK_NOFOLLOW_ANY));
	int root = open(d, O_RDONLY | O_DIRECTORY), last = open(deep, O_RDONLY | O_DIRECTORY);
	COST("fstatat deep, from the 7th dir", n, fstatat(root, q + strlen(d) + 1, &st, AT_SYMLINK_NOFOLLOW | AT_SYMLINK_NOFOLLOW_ANY));
	COST("fstatat deep, from the last dir", n, fstatat(last, "f", &st, AT_SYMLINK_NOFOLLOW | AT_SYMLINK_NOFOLLOW_ANY));
	COST("stat missing", n, fstatat(last, "nothing", &st, 0));
	COST("getxattr missing, file has none", n, getxattr(q, "com.fairyland.meta", b, 12, 0, 0));
	COST("getxattr missing, file has another", n, getxattr(x, "com.fairyland.meta", b, 12, 0, 0));
	COST("getxattr there", n, getxattr(x, "com.fairyland.other", b, 12, 0, 0));
	memset(&a, 0, sizeof a);
	int e = getattrs(AT_FDCWD, q, &a);
	note("cost: getattrlistat = %d (%s), length %u, common %#x file %#x ext %#x", e, e ? strerror(errno) : "ok", a.len, a.ret.commonattr, a.ret.fileattr, a.ret.forkattr);
	COST("getattrlistat deep (stat+EF)", n, getattrs(AT_FDCWD, q, &a));
	COST("getattrlistat from the last dir", n, getattrs(last, "f", &a));
	COST("lx_stat_x deep", n, lx_stat_x(-1, q, &st));
	int fd = open(q, O_RDWR), xfd = open(x, O_RDWR);
	COST("fstat", n, fstat(fd, &st));
	COST("lx_stat_x of an fd", n, lx_stat_x(fd, NULL, &st));
	COST("fgetxattr missing, none", n, fgetxattr(fd, "com.fairyland.meta", b, 12, 0, 0));
	COST("fgetxattr missing, another", n, fgetxattr(xfd, "com.fairyland.meta", b, 12, 0, 0));
	COST("F_GETPATH", n, fcntl(fd, F_GETPATH, path));
	COST("F_GETFD", n, fcntl(fd, F_GETFD));
	COST("F_SETFD", n, fcntl(fd, F_SETFD, FD_CLOEXEC));
	COST("pread 4", n, sink += (uint64_t)pread(fd, b, 4, 0));
	COST("dup+close", n, close(fcntl(fd, F_DUPFD_CLOEXEC, 3)));
	COST("open+close", n, close(open(p, O_RDONLY | O_CLOEXEC)));
	COST("open+close deep", n, close(open(q, O_RDONLY | O_CLOEXEC)));
	COST("open+close deep NOFOLLOW_ANY", n, close(open(q, O_RDONLY | O_CLOEXEC | O_NOFOLLOW_ANY)));
	COST("openat+close from the last dir", n, close(openat(last, "f", O_RDONLY | O_CLOEXEC | O_NOFOLLOW_ANY)));
	COST("readlink of no link, deep", n, readlink(q, b, sizeof b));
	COST("create+unlink+close", 500, int f = open(mark, O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC, 0600); unlink(mark); close(f));
	static char big[1 << 20];
	COST("create+unlink+write 16K+close", 500, int f = open(mark, O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC, 0600); unlink(mark); if (write(f, big, 16384) < 0) break; close(f));
	COST("create+unlink+write 1M+close", 100, int f = open(mark, O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC, 0600); unlink(mark); if (write(f, big, sizeof big) < 0) break; close(f));
	COST("pipe+close", 5000, int s[2]; if (pipe(s)) break; close(s[0]); close(s[1]));
	COST("pipe+write 20K+read+close", 2000, int s[2]; if (pipe(s)) break; if (write(s[1], big, 20480) != 20480) { note("cost: short pipe write"); break; }
		sink += (uint64_t)read(s[0], big, 20480); close(s[0]); close(s[1]));
	COST("socketpair dgram+close", 5000, int s[2]; if (socketpair(AF_UNIX, SOCK_DGRAM, 0, s)) break; close(s[0]); close(s[1]));
	int s[2];
	if (!socketpair(AF_UNIX, SOCK_DGRAM, 0, s)) {
		for (int k = 1; k <= 16; k *= 4) {
			char nm[60];
			snprintf(nm, sizeof nm, "sendmsg+recvmsg %d fds", k);
			union { struct cmsghdr h; char c[CMSG_SPACE(sizeof(int) * 16)]; } u;
			COST(nm, 2000, {
				struct iovec v = {b, 8};
				struct msghdr m = {.msg_iov = &v, .msg_iovlen = 1, .msg_control = u.c, .msg_controllen = (socklen_t)CMSG_SPACE(sizeof(int) * (size_t)k)};
				struct cmsghdr *c = CMSG_FIRSTHDR(&m);
				c->cmsg_level = SOL_SOCKET; c->cmsg_type = SCM_RIGHTS; c->cmsg_len = (socklen_t)CMSG_LEN(sizeof(int) * (size_t)k);
				for (int j = 0; j < k; j++) ((int *)(void *)CMSG_DATA(c))[j] = fd;
				if (sendmsg(s[0], &m, 0) < 0) { note("cost: sendmsg: %s", strerror(errno)); break; }
				m.msg_controllen = sizeof u.c;
				if (recvmsg(s[1], &m, 0) < 0) break;
				for (int j = 0; j < k; j++) close(((int *)(void *)CMSG_DATA(c))[j]);
			});
		}
		close(s[0]); close(s[1]);
	}
	close(fd); close(xfd); close(root); close(last);
}

// ---- an eventfd as a datagram socket connected to itself ----
static void selfsock(const char *dir) {
	struct sockaddr_un u = {.sun_family = AF_UNIX};
	snprintf(u.sun_path, sizeof u.sun_path, "/tmp/hostcost.%d", getpid());
#ifdef HOSTCOST_APP
	snprintf(u.sun_path, sizeof u.sun_path, "%s/hc", getenv("TMPDIR") ? getenv("TMPDIR") : dir);
#endif
	unlink(u.sun_path);
	int f = socket(AF_UNIX, SOCK_DGRAM, 0), big = 256 << 10, n = 0;
	if (bind(f, (void *)&u, sizeof u) || connect(f, (void *)&u, sizeof u)) { note("cost: self-connected socket: %s", strerror(errno)); close(f); return; }
	unlink(u.sun_path);
	setsockopt(f, SOL_SOCKET, SO_RCVBUF, &big, sizeof big);
	setsockopt(f, SOL_SOCKET, SO_SNDBUF, &big, sizeof big);
	uint64_t v = 1, got[8];
	COST("self dgram: write+read+read empty", 20000, if (send(f, &v, 8, MSG_DONTWAIT) != 8 || recv(f, &v, 8, 0) != 8) break; sink += (uint64_t)recv(f, got, 8, MSG_DONTWAIT));
	while (send(f, &v, 8, MSG_DONTWAIT) == 8) n++;
	note("cost: a self-connected socket holds %d messages of 8 bytes (then %s)", n, strerror(errno));
	close(f);
}

// ---- memory ----
static void memory(const char *dir) {
	COST("mmap+munmap 16K", 20000, void *p = mmap(NULL, PG, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0); munmap(p, PG));
	COST("reserve+release 16 GiB", 2000, void *p = mmap(NULL, 16ull << 30, PROT_NONE, MAP_PRIVATE | MAP_ANON, -1, 0); munmap(p, 16ull << 30));
	char *p = mmap(NULL, 1024 * PG, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
	COST("mprotect 16K, twice", 20000, mprotect(p, PG, PROT_READ); mprotect(p, PG, PROT_READ | PROT_WRITE));
	COST("mmap FIXED 16K over it", 20000, mmap(p, PG, PROT_READ | PROT_WRITE, MAP_FIXED | MAP_PRIVATE | MAP_ANON, -1, 0));
	COST("first touch of anonymous pages", 5, char *m = mmap(NULL, 1024 * PG, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
		for (int k = 0; k < 1024; k++) m[(uint64_t)k * PG] = 1; munmap(m, 1024 * PG));
	note("cost: (that line: per 1024 pages)");
	char f[1024];
	snprintf(f, sizeof f, "%s/hostcost.mem", dir);
	int fd = open(f, O_RDWR | O_CREAT | O_TRUNC, 0600);
	unlink(f);
	memset(p, 1, 1024 * PG);
	if (fd < 0 || write(fd, p, 1024 * PG) != (ssize_t)(1024 * PG)) { note("cost: write: %s", strerror(errno)); return; }
	COST("read 1024 private file pages", 5, char *m = mmap(NULL, 1024 * PG, PROT_READ | PROT_WRITE, MAP_PRIVATE, fd, 0);
		for (int k = 0; k < 1024; k++) sink += (uint64_t)m[(uint64_t)k * PG]; munmap(m, 1024 * PG));
	COST("write 1024 private file pages", 5, char *m = mmap(NULL, 1024 * PG, PROT_READ | PROT_WRITE, MAP_PRIVATE, fd, 0);
		for (int k = 0; k < 1024; k++) m[(uint64_t)k * PG] = 1; munmap(m, 1024 * PG));
	close(fd);
	// a private copy of memory another process could map: the copy (as an entry), and pages written on either side after
	for (uint64_t mb = 1; mb <= 512; mb *= 8) {
		uint64_t len = mb << 20;
		char *m = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0), nm[60];
		memset(m, 1, len);
		double mk[ROUNDS], mp[ROUNDS], wr[ROUNDS];
		int bad = 0;
		for (int r = 0; r < ROUNDS && !bad; r++) {
			memory_object_size_t sz = len;
			mach_port_t h = MACH_PORT_NULL;
			vm_address_t at = 0;
			uint64_t t0 = now();
			kern_return_t k = mach_make_memory_entry_64(mach_task_self(), &sz, (memory_object_offset_t)(uintptr_t)m, MAP_MEM_VM_COPY | VM_PROT_READ | VM_PROT_WRITE, &h, MACH_PORT_NULL);
			uint64_t t1 = now();
			if (k || sz != len) { note("cost: memory entry: %s, %llu of %llu", mach_error_string(k), sz, len); bad = 1; break; }
			k = vm_map(mach_task_self(), &at, len, 0, VM_FLAGS_ANYWHERE, h, 0, TRUE, VM_PROT_READ | VM_PROT_WRITE, VM_PROT_ALL, VM_INHERIT_COPY);
			uint64_t t2 = now();
			if (k) { note("cost: mapping a memory entry: %s", mach_error_string(k)); bad = 1; }
			else {
				for (uint64_t o = 0; o < len; o += PG) m[o] = 2;
				wr[r] = (double)(now() - t2) / 1e3;
				if (((char *)at)[len - PG] != 1) { note("cost: the copy sees a later write"); bad = 1; }
				vm_deallocate(mach_task_self(), at, len);
			}
			mach_port_deallocate(mach_task_self(), h);
			mk[r] = (double)(t1 - t0) / 1e3, mp[r] = (double)(t2 - t1) / 1e3;
		}
		if (!bad) {
			snprintf(nm, sizeof nm, "copy entry of %llu MiB: make", mb), line(nm, median(mk, ROUNDS), "us");
			snprintf(nm, sizeof nm, "copy entry of %llu MiB: map", mb), line(nm, median(mp, ROUNDS), "us");
			snprintf(nm, sizeof nm, "copy entry of %llu MiB: write all", mb), line(nm, median(wr, ROUNDS), "us");
		}
		munmap(m, len);
	}
	munmap(p, 1024 * PG);
}

// ---- threads and wake-ups ----
static void *nothing(void *a) { return a; }
static int tp[2][2];
static void *echo_thread(void *a) { char c; while (read(tp[0][0], &c, 1) == 1 && write(tp[1][1], &c, 1) == 1) {} return a; }
static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t cv = PTHREAD_COND_INITIALIZER;
static int turn, stop;
static void *cond_thread(void *a) {
	pthread_mutex_lock(&mu);
	for (;;) {
		while (turn != 1 && !stop) pthread_cond_wait(&cv, &mu);
		if (stop) break;
		turn = 0;
		pthread_cond_signal(&cv);
	}
	pthread_mutex_unlock(&mu);
	return a;
}
static void threads(void) {
	pthread_t t;
	COST("pthread_create+join", 1000, pthread_create(&t, NULL, nothing, NULL); pthread_join(t, NULL));
	pthread_create(&t, NULL, cond_thread, NULL);
	COST("condvar ping-pong, 2 threads", 5000, pthread_mutex_lock(&mu); turn = 1; pthread_cond_signal(&cv); while (turn) pthread_cond_wait(&cv, &mu); pthread_mutex_unlock(&mu));
	pthread_mutex_lock(&mu); stop = 1; pthread_cond_signal(&cv); pthread_mutex_unlock(&mu);
	pthread_join(t, NULL);
	if (pipe(tp[0]) || pipe(tp[1])) return;
	pthread_create(&t, NULL, echo_thread, NULL);
	char c = 0;
	COST("pipe ping-pong, 2 threads", 5000, if (write(tp[0][1], &c, 1) != 1 || read(tp[1][0], &c, 1) != 1) break);
	close(tp[0][1]);
	pthread_join(t, NULL);
	close(tp[0][0]); close(tp[1][0]); close(tp[1][1]);
}

// ---- signed code ----
#ifndef F_GETSIGSINFO
#define F_GETSIGSINFO 105
#endif
struct sigs { off_t start; void *blob; size_t size; size_t all; char *cdhash; int type; };
struct sinfo { off_t start; int request, platform; };
static void wrapper(const char *p) {
	int fd = open(p, O_RDONLY | O_CLOEXEC);
	struct stat st;
	uint8_t h[4096];
	if (fd < 0 || fstat(fd, &st) || pread(fd, h, sizeof h, 0) != sizeof h) { note("cost: %s: %s", p, strerror(errno)); return; }
	uint32_t ncmds, at = 32, off = 0, size = 0;
	memcpy(&ncmds, h + 16, 4);
	for (uint32_t i = 0; i < ncmds && at + 16 < sizeof h; i++) {
		uint32_t c[4];
		memcpy(c, h + at, 16);
		if (c[0] == 0x1d) off = c[2], size = c[3];  // LC_CODE_SIGNATURE
		at += c[1];
	}
	const char *b = strrchr(p, '/');
	note("cost: wrapper %.12s: %lld KiB, signature %u KiB", b ? b + 1 : p, (long long)st.st_size >> 10, size >> 10);
	struct sigs s = {0, (void *)(uintptr_t)off, size, 0, 0, 0};
	struct sinfo in = {0, 1, 0};
	uint64_t t0 = now();
	int e0 = fcntl(fd, F_GETSIGSINFO, &in), er = errno;
	int e1 = fcntl(fd, F_ADDFILESIGS_RETURN, &s);
	uint64_t t1 = now();
	int e2 = fcntl(fd, F_GETSIGSINFO, &in);
	note("cost: signature info before %d (%s), register %d in %.1f us, info after %d", e0, e0 ? strerror(er) : "there", e1, (double)(t1 - t0) / 1e3, e2);
	COST("register a signature again", 50, s = ((struct sigs){0, (void *)(uintptr_t)off, size, 0, 0, 0}); fcntl(fd, F_ADDFILESIGS_RETURN, &s));
	COST("F_GETSIGSINFO", 1000, fcntl(fd, F_GETSIGSINFO, &in));
	uint64_t len = ((uint64_t)off + PG - 1) & ~(PG - 1);
	if (len > (uint64_t)st.st_size) len = (uint64_t)st.st_size & ~(PG - 1);
	double v[ROUNDS];
	for (int r = 0; r < ROUNDS; r++) {
		char *m = mmap(NULL, len, PROT_READ | PROT_EXEC, MAP_PRIVATE, fd, 0);
		if (m == MAP_FAILED) { note("cost: map code: %s", strerror(errno)); close(fd); return; }
		uint64_t t = now();
		for (uint64_t o = 0; o < len; o += PG) sink += (uint64_t)m[o];
		v[r] = (double)(now() - t) / 1e3 / (double)(len / PG);
		if (!r) line("touch a code page, first map", v[0], "us/page");
		if (r == 1) line("touch a code page, second map", v[1], "us/page");
		if (r == 2) {
			t = now();
			mprotect(m, len, PROT_NONE), mprotect(m, len, PROT_READ | PROT_EXEC);
			for (uint64_t o = 0; o < len; o += PG) sink += (uint64_t)m[o];
			line("touch again after PROT_NONE", (double)(now() - t) / 1e3 / (double)(len / PG), "us/page");
			t = now();
			mprotect(m, len, PROT_READ), mprotect(m, len, PROT_READ | PROT_EXEC);
			for (uint64_t o = 0; o < len; o += PG) sink += (uint64_t)m[o];
			line("touch again after PROT_READ", (double)(now() - t) / 1e3 / (double)(len / PG), "us/page");
		}
		munmap(m, len);
	}
	close(fd);
}

#ifndef HOSTCOST_APP
extern char **environ;
static double spawn_ms(char *const av[]) {  // median of one start to its reaped end
	double v[41];
	for (int i = 0; i < 41; i++) {
		pid_t p;
		int ws;
		uint64_t t = now();
		if (posix_spawn(&p, av[0], NULL, NULL, av, environ)) return -1;
		waitpid(p, &ws, 0);
		v[i] = (double)(now() - t) / 1e6;
	}
	return median(v, 41);
}

// Request and answer between two processes, several ways
struct pmsg { mach_msg_header_t h; mach_msg_body_t b; mach_msg_port_descriptor_t p; uint8_t room[64]; };
struct rmsg { mach_msg_header_t h; uint8_t d[256]; uint8_t room[64]; };
static void await(_Atomic uint32_t *w, uint32_t old, int flags) {
	while (atomic_load(w) == old) os_sync_wait_on_address((void *)w, old, 4, (os_sync_wait_on_address_flags_t)flags);
}
static int rs, rgot;
static void *reply_reader(void *a) {
	char in[320];
	while (recv(rs, in, sizeof in, 0) > 0) { pthread_mutex_lock(&mu); rgot = 1; pthread_cond_broadcast(&cv); pthread_mutex_unlock(&mu); }
	return a;
}
static void processes(void) {
	COST("fork+exit+wait", 100, pid_t p = fork(); if (!p) _exit(0); waitpid(p, NULL, 0));
	char big[320] = {0};
	for (int kind = 0; kind < 3; kind++) {  // 0 datagrams, 1 stream, 2 datagrams with a reader thread on the asking side
		int s[2];
		if (socketpair(AF_UNIX, kind == 1 ? SOCK_STREAM : SOCK_DGRAM, 0, s)) return;
		pid_t p = fork();
		if (!p) {
			close(s[0]);
			for (ssize_t k; (k = recv(s[1], big, sizeof big, 0)) > 0;) if (*big == 'q' || send(s[1], big, (size_t)k, 0) < 0) break;
			_exit(0);
		}
		if (kind < 2) COST(kind ? "request, stream socket" : "request, datagram socket", 5000, if (send(s[0], big, sizeof big, 0) < 0 || recv(s[0], big, sizeof big, 0) < 0) break);
		else {
			pthread_t t;
			rs = s[0];
			pthread_create(&t, NULL, reply_reader, NULL);
			pthread_detach(t);
			COST("request, datagram + reader thread", 5000, if (send(s[0], big, sizeof big, 0) < 0) break; pthread_mutex_lock(&mu); while (!rgot) pthread_cond_wait(&cv, &mu); rgot = 0; pthread_mutex_unlock(&mu));
		}
		*big = 'q';
		send(s[0], big, sizeof big, 0);
		*big = 0;
		if (kind == 2) kill(p, SIGKILL);
		else close(s[0]);
		close(s[1]);
		waitpid(p, NULL, 0);
	}
	// shared words and address waits
	uint32_t *w = mmap(NULL, PG, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANON, -1, 0);
	_Atomic uint32_t *sw = (_Atomic uint32_t *)w;
	pid_t p = fork();
	if (!p) for (uint32_t k = 0;; k++) { await(&sw[0], k, OS_SYNC_WAIT_ON_ADDRESS_SHARED); atomic_fetch_add(&sw[32], 1); os_sync_wake_by_address_any((void *)&sw[32], 4, OS_SYNC_WAKE_BY_ADDRESS_SHARED); }
	COST("request, shared memory + address wait", 5000, uint32_t k = atomic_load(&sw[32]); atomic_fetch_add(&sw[0], 1); os_sync_wake_by_address_any((void *)&sw[0], 4, OS_SYNC_WAKE_BY_ADDRESS_SHARED); await(&sw[32], k, OS_SYNC_WAIT_ON_ADDRESS_SHARED));
	kill(p, SIGKILL);
	waitpid(p, NULL, 0);
	// Mach messages; the child finds our port among its registered ones
	mach_port_t in, *reg = NULL;
	mach_msg_type_number_t nreg = 0;
	mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &in);
	mach_port_insert_right(mach_task_self(), in, in, MACH_MSG_TYPE_MAKE_SEND);
	kern_return_t e = mach_ports_register(mach_task_self(), &in, 1);
	if (e) { note("cost: mach_ports_register: %s", mach_error_string(e)); return; }
	p = fork();
	if (!p) {
		mach_port_t mine;
		if (mach_ports_lookup(mach_task_self(), &reg, &nreg) || !nreg) _exit(1);
		mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &mine);
		struct pmsg m = {.h = {MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, 0) | MACH_MSGH_BITS_COMPLEX, offsetof(struct pmsg, room), reg[0], 0, 0, 1}, .b = {1},
		                 .p = {.name = mine, .disposition = MACH_MSG_TYPE_MAKE_SEND, .type = MACH_MSG_PORT_DESCRIPTOR}};
		if (mach_msg(&m.h, MACH_SEND_MSG, m.h.msgh_size, 0, 0, 0, 0)) _exit(1);
		struct rmsg r;
		mach_msg_option_t opt = MACH_RCV_MSG;
		for (;;) {
			if (mach_msg(&r.h, opt, opt & MACH_SEND_MSG ? r.h.msgh_size : 0, sizeof r, mine, 0, 0)) _exit(1);
			r.h.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_MOVE_SEND_ONCE, 0);
			r.h.msgh_size = sizeof r.h + 256;
			opt = MACH_SEND_MSG | MACH_RCV_MSG;
		}
	}
	struct pmsg first;
	e = mach_msg(&first.h, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0, sizeof first, in, 2000, 0);
	if (e) note("cost: no Mach message from the child: %s", mach_error_string(e));
	else {
		mach_port_t to = first.p.name, back;
		mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &back);
		COST("request, Mach message", 5000, {
			struct rmsg r = {.h = {MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, MACH_MSG_TYPE_MAKE_SEND_ONCE), sizeof r.h + 256, to, back, 0, 2}};
			e = mach_msg(&r.h, MACH_SEND_MSG | MACH_RCV_MSG, r.h.msgh_size, sizeof r, back, 0, 0);
			if (e) { note("cost: mach_msg: %s", mach_error_string(e)); break; }
		});
	}
	kill(p, SIGKILL);
	waitpid(p, NULL, 0);
}
#endif

int hostcost_main(void (*out)(const char *), int n, char *const *av) {
	say = out;
	const char *dir = n > 0 ? av[0] : "/tmp";
	files(dir);
	selfsock(dir);
	memory(dir);
	threads();
	for (int i = 1; i < n; i++) wrapper(av[i]);
#ifndef HOSTCOST_APP
	processes();
#endif
	return 0;
}

#ifndef HOSTCOST_APP
static void put(const char *s) { puts(s); fflush(stdout); }
int main(int argc, char **argv) {
	say = put;
	if (argc > 1 && !strcmp(argv[1], "--exit")) return 0;
	if (argc > 2 && !strcmp(argv[1], "--xstat")) {
		say = put;
		for (int i = 2; i < argc; i++) check_xstat(argv[i]);
		return 0;
	}
	if (argc > 2 && !strcmp(argv[1], "--spawn")) {
		char nm[200] = "start";
		for (int i = 2; i < argc; i++) { const char *b = strrchr(argv[i], '/'); snprintf(nm + strlen(nm), sizeof nm - strlen(nm), " %s", b && b[1] ? b + 1 : argv[i]); }
		line(nm, spawn_ms(argv + 2), "ms");
		return 0;
	}
	return hostcost_main(put, argc - 1, argv + 1);
}
#endif
