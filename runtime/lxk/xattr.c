// Extended attributes: user.* stored on the host file under a private prefix, so that lxk's own com.fairyland.* and
// Apple's names never show; security.* and trusted.* likewise, for root. ACLs (system.*) answer as a filesystem without them.
#include "lxk.h"
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/xattr.h>

#define PRE "com.fairyland.x."
#define SIZE_MAX_ 65536  // Linux's XATTR_SIZE_MAX and XATTR_LIST_MAX

static long xerr(int e) { return e == ENOATTR ? -61 : lx_err(e); }  // ENODATA

struct target { int fd; char path[1200]; int opt; };  // fd >= 0, else path

static long list(const struct target *t, char *out, size_t cap) {
	ssize_t n = t->fd >= 0 ? flistxattr(t->fd, NULL, 0, 0) : listxattr(t->path, NULL, 0, t->opt);
	if (n < 0) return xerr(errno);
	char *all = malloc((size_t)n + 1);
	if (!all) return -12;
	if (n) n = t->fd >= 0 ? flistxattr(t->fd, all, (size_t)n, 0) : listxattr(t->path, all, (size_t)n, t->opt);
	if (n < 0) { long e = xerr(errno); free(all); return e; }
	size_t got = 0, pl = strlen(PRE);
	for (size_t i = 0, l; i < (size_t)n; i += l) {
		l = strnlen(all + i, (size_t)n - i) + 1;
		if (strncmp(all + i, PRE, pl) || (!strncmp(all + i + pl, "trusted.", 8) && !lx_capable(CAP_SYS_ADMIN))) continue;
		if (cap) {
			if (got + l - pl > cap) { free(all); return -34; }  // ERANGE
			if (lx_copy(out + got, all + i + pl, l - pl)) { free(all); return -14; }
		}
		got += l - pl;
	}
	free(all);
	return (long)got;
}

// Syscalls 5-16: {set, get, list, remove} x {path, symlink itself, fd}
long lx_sys_xattr(long nr, struct lx_regs *r) {
	enum { SET, GET, LIST, REMOVE } op = nr <= 7 ? SET : nr <= 10 ? GET : nr <= 13 ? LIST : REMOVE;
	int how = (int)(nr - 5) % 3;  // 0 path, 1 l*, 2 f*
	const char *name = (const char *)r->x[1];
	struct target t = {.fd = -1, .opt = how == 1 ? XATTR_NOFOLLOW : 0};
	int user = 0, priv = 0;  // priv: 1 security.*, 2 trusted.*
	if (op == SET && r->x[4] & ~3ull) return -22;
	if (op != LIST) {
		if (!name) return -14;
		size_t n = strnlen(name, 256);
		if (!n || n > 255) return -34;
		if (op == SET && r->x[3] > SIZE_MAX_) return -7;  // E2BIG
	}
	if (how == 2) {
		if ((t.fd = lx_fd_host((int)r->x[0])) < 0 || lx_fd_is_path(t.fd)) return -9;
	} else {
		if (!r->x[0]) return -14;
		long e = how ? lx_path_nofollow(-100, (const char *)r->x[0], t.path, sizeof t.path)
		             : lx_path_file(-100, (const char *)r->x[0], t.path, sizeof t.path);
		if (e) return e;
	}
	struct stat st;
	if (t.fd >= 0 ? fstat(t.fd, &st) : how ? lstat(t.path, &st) : stat(t.path, &st)) {
		int e = errno;
		const char *g = t.fd >= 0 ? NULL : lx_guest_of_host(t.path);
		if (!g || (strncmp(g, "/proc/", 6) && strncmp(g, "/dev/", 5))) return lx_err(e);
		st.st_mode = S_IFCHR;  // made up by lxk: no attributes (ls -l asks). shortcut: also for names that are not there
	}
	if (op == LIST) {
		if (S_ISFIFO(st.st_mode) || S_ISSOCK(st.st_mode)) return 0;  // Darwin keeps none there
		return list(&t, (char *)r->x[1], r->x[2] > SIZE_MAX_ ? SIZE_MAX_ : r->x[2]);
	}
	if (!strncmp(name, "user.", 5)) {
		if (!name[5]) return -22;
		user = 1;
	}
	if (!user) {
		// kept for root (cp -a, tar, rsync, setcap); shortcut: an exec does not look at security.capability
		priv = !strncmp(name, "security.", 9) ? 1 : !strncmp(name, "trusted.", 8) ? 2 : 0;
		if (!priv) return -95;  // EOPNOTSUPP: system.* (ACLs) and unknown ones
		if (!lx_capable(CAP_SYS_ADMIN) && (op != GET || priv == 2)) return op == GET ? -61 : -1;
	}
	if (user && !S_ISREG(st.st_mode) && !S_ISDIR(st.st_mode)) return op == GET ? -61 : -1;  // as Linux: files and dirs only
	long ro = op == GET ? 0 : lx_may_change(t.fd, t.path);
	if (ro) return ro;
	if (user && !lx_privileged()) {
		lx_meta_apply(&st, t.fd, t.path, how == 1);
		long e = lx_may(&st, op == GET ? 4 : 2);
		if (e) return e;
	}
	char hn[128];
	// shortcut: Darwin's names end at 127 bytes, Linux's at 255
	if (snprintf(hn, sizeof hn, PRE "%s", name) >= (int)sizeof hn) return -34;
	void *val = (void *)r->x[2];
	size_t size = r->x[3];
	if (op == GET) {
		if (size > SIZE_MAX_) size = SIZE_MAX_;
		ssize_t n = t.fd >= 0 ? fgetxattr(t.fd, hn, size ? val : NULL, size, 0, 0)
		                      : getxattr(t.path, hn, size ? val : NULL, size, 0, t.opt);
		return n < 0 ? xerr(errno) : size && (size_t)n > size ? -34 : n;
	}
	if (op == REMOVE)
		return (t.fd >= 0 ? fremovexattr(t.fd, hn, 0) : removexattr(t.path, hn, t.opt)) ? xerr(errno) : 0;
	int o = (r->x[4] & 1 ? XATTR_CREATE : 0) | (r->x[4] & 2 ? XATTR_REPLACE : 0);
	static const char none = 0;
	if (!val) val = (void *)&none;
	return (t.fd >= 0 ? fsetxattr(t.fd, hn, val, size, 0, o) : setxattr(t.path, hn, val, size, 0, o | t.opt)) ? xerr(errno) : 0;
}
