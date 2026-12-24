// Newer syscalls: pidfd_open/send_signal/getfd, openat2, splice/vmsplice, execveat. The new mount API is absent.
#include "lxk.h"
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/uio.h>
#include <unistd.h>

#define A(i) (r->x[i])

typedef long (*handler)(long, struct lx_regs *, int *);
static long call(handler f, long nr, uint64_t a, uint64_t b, uint64_t c, uint64_t d) {
	struct lx_regs q = {.x = {a, b, c, d}};
	int h;
	return f(nr, &q, &h);
}

// ---- pidfd ----
// A pidfd is one end of a socketpair whose other end the kernel server closes when the process goes, so poll and
// epoll see it readable in whatever process holds it. Its pid travels with it too (fork, SCM_RIGHTS): it is kept
// in SO_SNDTIMEO, which nothing uses as a pidfd is never written. [VERIFY] on iOS.
long lx_pidfd_pair(int pid, int sv[2]) {
	int p[2];
	struct timeval tv = {.tv_sec = pid, .tv_usec = LX_PIDFD_MAGIC};
	if (socketpair(AF_UNIX, SOCK_STREAM, 0, p)) return lx_err(errno);
	fcntl(p[0], F_SETFD, FD_CLOEXEC);
	fcntl(p[1], F_SETFD, FD_CLOEXEC);
	if (setsockopt(p[0], SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv)) { int e = errno; close(p[0]); close(p[1]); return lx_err(e); }
	sv[0] = p[0]; sv[1] = p[1];
	return 0;
}

int lx_pidfd_pid(int g) {
	struct timeval tv = {0};
	socklen_t n = sizeof tv;
	int h = lx_fd_host(g);
	char p[64];
	if (h >= 0 && lx_fd_tty(g) == LX_DEV_PROCDIR && !lx_proc_dirpath(h, p, sizeof p)) {  // an open /proc/PID will do
		int pid = 0, n = 0;
		return sscanf(p, "/proc/%d%n", &pid, &n) == 1 && !p[n] ? pid : -9;
	}
	if (h < 0 || getsockopt(h, SOL_SOCKET, SO_SNDTIMEO, &tv, &n) || tv.tv_usec != LX_PIDFD_MAGIC || tv.tv_sec <= 0) return -9;
	return (int)tv.tv_sec;
}

static long pidfd_open_(int pid, long flags) {
	if ((flags & ~04000L) || pid <= 0) return -22;  // PIDFD_NONBLOCK
	int h = -1;
	long e = lk_pidfd(pid, &h);
	if (e) return e;
	return lx_fd_install(h, 0, -1, 1, flags ? LX_DEV_PIDFD_NB : LX_DEV_PIDFD);
}

// ---- splice ----
static int is_pipe(int g) {
	struct stat st;
	return lx_fd_tty(g) != LX_DEV_EPOLL && !fstat(lx_fd_host(g), &st) && S_ISFIFO(st.st_mode);  // (a kqueue says it is one)
}

// Waits until fd g is ready for ev. nb: do not wait. -> 0, -EAGAIN, -EINTR
static long ready(int g, short ev, int nb) {
	struct pollfd p = {.fd = lx_fd_host(g), .events = ev};
	nb = nb || (fcntl(p.fd, F_GETFL) & O_NONBLOCK);
	for (;;) {
		int v = poll(&p, 1, nb ? 0 : 100);
		if (v > 0) return 0;  // errors too: the read or write reports them
		if (v < 0 && errno != EINTR) return lx_err(errno);
		if (nb) return -11;
		if (atomic_load(&lx_exiting) || lx_signal_deliverable(lx_self())) return -4;
	}
}

// Darwin calls a pipe writable when PIPE_BUF (512) bytes fit: writes of that size after a poll never block, so a
// thread that fills a pipe and drains it itself (the usual splice loop) cannot deadlock on a smaller host pipe.
// shortcut: 3-4 host calls per 512 bytes into a pipe, batch them if splice throughput shows up
#define PIPE_CHUNK 512

// Writes all n bytes (already taken from the source, so EAGAIN must not lose them). -> 0 / -errno
static long put_all(int g, const uint8_t *b, size_t n, uint64_t *off) {
	while (n) {
		long w = off ? call(sys_fs, 68, (uint64_t)g, (uint64_t)b, n, *off) : call(sys_fs, 64, (uint64_t)g, (uint64_t)b, n, 0);
		if (w == -11) {
			struct pollfd p = {.fd = lx_fd_host(g), .events = POLLOUT};
			poll(&p, 1, 100);
		}
		if ((w == -11 || w == -4) && !atomic_load(&lx_exiting)) continue;
		if (w < 0) return w;
		b += w; n -= (size_t)w;
		if (off) *off += (uint64_t)w;
	}
	return 0;
}

static long splice_(int in, uint64_t *oin, int out, uint64_t *oout, size_t len, unsigned flags) {
	if (lx_fd_host(in) < 0 || lx_fd_host(out) < 0) return -9;
	if (flags & ~15u) return -22;
	if ((fcntl(lx_fd_host(in), F_GETFL) & O_ACCMODE) == O_WRONLY || (fcntl(lx_fd_host(out), F_GETFL) & O_ACCMODE) == O_RDONLY) return -9;
	int pin = is_pipe(in), pout = is_pipe(out);
	if (!pin && !pout) return -22;
	if ((pin && oin) || (pout && oout)) return -29;  // ESPIPE
	uint8_t buf[65536];
	size_t total = 0;
	while (total < len) {  // blocks for the first bytes only, as Linux
		int nb = total || (flags & 2);  // SPLICE_F_NONBLOCK
		long e = ready(in, POLLIN, nb);
		if (!e) e = ready(out, POLLOUT, nb);
		size_t c = pout ? PIPE_CHUNK : sizeof buf;
		if (c > len - total) c = len - total;
		long n = e ? e : oin ? call(sys_fs, 67, (uint64_t)in, (uint64_t)buf, c, *oin) : call(sys_fs, 63, (uint64_t)in, (uint64_t)buf, c, 0);
		if (n > 0 && (e = put_all(out, buf, (size_t)n, oout))) n = e;
		if (n < 0) return total ? (long)total : n;
		if (!n) break;
		if (oin) *oin += (uint64_t)n;
		total += (size_t)n;
	}
	return (long)total;
}

static long vmsplice_(int g, const struct iovec *iov, size_t cnt, unsigned flags) {
	if (lx_fd_host(g) < 0 || !is_pipe(g)) return -9;
	if ((flags & ~15u) || cnt > 1024) return -22;
	if ((fcntl(lx_fd_host(g), F_GETFL) & O_ACCMODE) == O_RDONLY) {
		long e = ready(g, POLLIN, flags & 2);
		return e ? e : call(sys_fs, 65, (uint64_t)g, (uint64_t)iov, cnt, 0);
	}
	size_t total = 0;
	for (size_t i = 0; i < cnt; i++)
		for (size_t at = 0, c; at < iov[i].iov_len; at += c, total += c) {
			c = iov[i].iov_len - at < PIPE_CHUNK ? iov[i].iov_len - at : PIPE_CHUNK;
			long e = ready(g, POLLOUT, total || (flags & 2));
			if (!e) e = put_all(g, (const uint8_t *)iov[i].iov_base + at, c, NULL);
			if (e) return total ? (long)total : e;
		}
	return (long)total;
}

// ---- openat2 ----
enum { NO_XDEV = 1, NO_MAGICLINKS = 2, NO_SYMLINKS = 4, BENEATH = 8, IN_ROOT = 16, CACHED = 32 };

// Guest directory a dirfd names.
static long base_dir(int dirfd, char *out, size_t cap) {
	if (dirfd == -100) { snprintf(out, cap, "%s", lx_fs_cwd()); return 0; }
	if (lx_fd_guest_path(dirfd, out, cap)) return -9;
	return out[0] == '/' ? 0 : -20;
}

// Resolves path under the RESOLVE_* rules to a guest path without symlinks (the last component may be one).
// shortcut: checks, then opens by path, so a concurrent rename can slip between (Linux walks atomically)
static long walk(const char *base, const char *path, int res, int follow, char *cur, size_t cap, int *dir) {
	char rest[2048], next[2048], tgt[1024];
	size_t bl = strlen(base);
	if (bl == 1) bl = 0;  // "/"
	if (snprintf(rest, sizeof rest, "%s", path) >= (int)sizeof rest || bl >= cap) return -36;
	memcpy(cur, base, bl);
	cur[bl] = 0;
	if (*path == '/') {
		if (res & BENEATH) return -18;  // EXDEV
		if (!(res & IN_ROOT)) cur[0] = 0;
	}
	int links = 0;
	for (char *p = rest;;) {
		p += strspn(p, "/");
		if (!*p) { *dir = 1; return 0; }  // ended in a slash
		size_t n = strcspn(p, "/"), cl = strlen(cur);
		int last = !p[n];
		if (n > 255) return -36;
		if ((n == 1 && p[0] == '.') || (n == 2 && p[0] == '.' && p[1] == '.')) {
			if (n == 2) {
				if ((res & (BENEATH | IN_ROOT)) && cl == bl) { if (res & BENEATH) return -18; }
				else if (cl) *strrchr(cur, '/') = 0;
			}
			if (last) { *dir = 1; return 0; }
			p += n;
			continue;
		}
		if (cl + 1 + n >= cap) return -36;
		cur[cl] = '/';
		memcpy(cur + cl + 1, p, n);
		cur[cl + 1 + n] = 0;
		p += n;
		if (last && !follow) return 0;
		long k = call(sys_fs, 78, (uint64_t)-100, (uint64_t)cur, (uint64_t)tgt, sizeof tgt - 1);
		if (k == -2 && !last) return -2;
		if (k < 0) { if (last) return 0; continue; }  // not a symlink (or missing: the open reports it)
		if (res & NO_SYMLINKS) return -40;  // ELOOP
		if (!strncmp(cur, "/proc/", 6) && strchr(cur + 6, '/')) {  // magic link: /proc/PID/fd/N, cwd, exe, ...
			if (res & NO_MAGICLINKS) return -40;
			if (res & (BENEATH | IN_ROOT)) return -18;
			if (last) return 0;
		}
		if (++links > 40) return -40;
		tgt[k] = 0;
		if (tgt[0] == '/' && (res & BENEATH)) return -18;
		cur[tgt[0] != '/' ? cl : res & IN_ROOT ? bl : 0] = 0;
		if (snprintf(next, sizeof next, "%s%s", tgt, p) >= (int)sizeof next) return -36;
		strcpy(rest, next);
		p = rest;
	}
}

static uint64_t dev_of(const char *g) {  // 0: missing
	uint64_t st[16];
	return call(sys_fs, 79, (uint64_t)-100, (uint64_t)g, (uint64_t)st, 0x100) ? 0 : st[0];
}

static long openat2_(int dirfd, const char *path, const uint64_t *how, size_t size) {
	if (size < 24) return -22;
	for (size_t i = 24; i < size; i++) if (((const uint8_t *)how)[i]) return -7;  // E2BIG: fields we do not know
	uint64_t fl = how[0], mode = how[1], res = how[2];
	int creat = (fl & 0100) || (fl & 020000000);  // O_CREAT, __O_TMPFILE
	if ((fl & ~037777703ull) || (mode & ~07777ull) || (mode && !creat) || (res & ~63ull) ||
	    (res & (BENEATH | IN_ROOT)) == (BENEATH | IN_ROOT)) return -22;
	if (res & CACHED) return -11;  // EAGAIN: "not in the cache", callers retry without it
	if (!res) return call(sys_fs, 56, (uint64_t)dirfd, (uint64_t)path, fl, mode);
	if (!*path) return -2;
	char base[1200], cur[1200];
	long e = 0;
	int dir = 0, magic;
	if (*path == '/' && !(res & (IN_ROOT | NO_XDEV))) strcpy(base, "/");  // dirfd is ignored
	else e = base_dir(dirfd, base, sizeof base);
	int follow = !(fl & 0100000) && (fl & 0300) != 0300;  // not with O_NOFOLLOW, O_CREAT|O_EXCL
	if (!e) e = walk(base, path, (int)res, follow, cur, sizeof cur, &dir);
	if (e) return e;
	const char *g = *cur ? cur : "/";
	if (res & NO_XDEV) {  // shortcut: compares only where the walk starts and ends, not mounts crossed and left again
		uint64_t a = dev_of(base), b = dev_of(g);
		if (a && b && a != b) return -18;
	}
	// everything is resolved: a symlink at the end now is one that must not be followed (magic links excepted)
	magic = follow && !strncmp(g, "/proc/", 6) && strchr(g + 6, '/');
	return call(sys_fs, 56, (uint64_t)-100, (uint64_t)g, fl | (magic ? 0 : 0100000) | (dir ? 040000 : 0), mode);
}

// ---- execveat ----
static long execveat_(struct lx_regs *r) {
	int dirfd = (int)A(0), inaccessible = 0;
	const char *path = (const char *)A(1);
	uint64_t fl = A(4);
	char g[2400], name[2400];
	if (fl & ~0x1100ull) return -22;  // AT_EMPTY_PATH, AT_SYMLINK_NOFOLLOW
	const char *execfn = path;  // relative to a dirfd: /dev/fd/N[/path], as Linux names it to the new image
	if (!*path && !(fl & 0x1000)) return -2;
	if (*path != '/' && (dirfd != -100 || !*path)) {
		long e = base_dir(dirfd, g, 1200);
		if (e) return e == -20 && !*path ? -13 : e;  // shortcut: EACCES for a memfd or another file without a path
		if (dirfd != -100) {
			snprintf(name, sizeof name, *path ? "/dev/fd/%d/%s" : "/dev/fd/%d", dirfd, path);
			execfn = name;
			inaccessible = lx_files[dirfd].cloexec;
		}
		if (*path) {
			size_t n = strlen(g);
			if (snprintf(g + n, sizeof g - n, "/%s", path) >= (int)(sizeof g - n)) return -36;
		}
		path = g;
	}
	if (fl & 0x100) {
		uint32_t st[32];
		long e = call(sys_fs, 79, (uint64_t)-100, (uint64_t)path, (uint64_t)st, 0x100);
		if (e) return e;
		if (S_ISLNK(st[4])) return -40;
	}
	return lx_execve(path, execfn, (char *const *)A(2), (char *const *)A(3), inaccessible);
}

long sys_extra2(long nr, struct lx_regs *r, int *handled) {
	*handled = 1;
	switch (nr) {
	case 434: return pidfd_open_((int)A(0), (long)(uint32_t)A(1));
	case 424: {  // pidfd_send_signal(pidfd, sig, siginfo, flags)
		int pid = lx_pidfd_pid((int)A(0));
		if ((uint32_t)A(3)) return -22;
		if (pid < 0) return pid;
		if (A(2) && *(const int32_t *)A(2) != (int)A(1)) return -22;
		if (A(2)) return call(sys_signal, 138, (uint64_t)pid, A(1), A(2), 0);
		return call(sys_signal, 129, (uint64_t)pid, A(1), 0, 0);
	}
	case 438: {  // pidfd_getfd: EPERM, as without ptrace rights
		int pid = lx_pidfd_pid((int)A(0));
		return pid < 0 ? pid : -1;
	}
	case 437: return openat2_((int)A(0), (const char *)A(1), (const uint64_t *)A(2), A(3));
	case 76: return splice_((int)A(0), (uint64_t *)A(1), (int)A(2), (uint64_t *)A(3), A(4), (unsigned)A(5));
	case 75: return vmsplice_((int)A(0), (const struct iovec *)A(1), A(2), (unsigned)A(3));
	// shortcut: Darwin cannot read a pipe without consuming it, so no tee(2): EINVAL, callers copy instead
	case 77: return lx_fd_host((int)A(0)) < 0 || lx_fd_host((int)A(1)) < 0 ? -9 : -22;
	case 281: return execveat_(r);
	// open_tree, move_mount, fsopen, fsconfig, fsmount, fspick, mount_setattr, statmount, listmount: callers use mount(2)
	case 428: case 429: case 430: case 431: case 432: case 433: case 442: case 457: case 458: return -38;
	}
	*handled = 0;
	return 0;
}
