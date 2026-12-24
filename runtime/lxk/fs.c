// Files, directories, paths. Guest paths live under cfg->root; lxk resolves every component itself because
// absolute symlinks in the rootfs (/bin/ls -> /bin/busybox) must resolve against the guest root, not the host's.
#include "lxk.h"
#include "meta.h"
#include <sys/mount.h>
#include <sys/file.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <sys/un.h>
#include <termios.h>
#include <unistd.h>

static char root[1024];  // realpath of cfg->root, no trailing slash
static size_t rootlen;
static char gcwd_[1024] = "/";  // guest cwd (the process's; a vfork child has its own, lxk.h struct lx_vview)
static char *cwdp(void) { struct lx_vview *v = lx_vview(); return v ? v->cwd : gcwd_; }
// chroot: a guest directory that absolute paths and symlinks start at and ".." does not climb above ("" = none).
// shortcut: /proc and /dev names lxk serves itself stay visible, and paths reported back (/proc/PID/cwd, fd links,
// unix socket names) keep the prefix; only getcwd strips it
static char gjail_[1024];
static char *jailp(void) { struct lx_vview *v = lx_vview(); return v ? v->jail : gjail_; }
// XNU can refuse a path with any symlink in it (AT_SYMLINK_NOFOLLOW_ANY): one call then tells resolve that it has no
// links to splice in, instead of a readlink per component. Tried once per host process; 0 if the host ignores the flag
// (resolve would let the host follow guest symlinks against its own root). [VERIFY] iOS honours it
static int nofollow_any = -1;
static void nofollow_probe(void) {
	char c[PATH_MAX], l[PATH_MAX + 32];
	struct stat st;
	nofollow_any = 0;
	if (!lxk_cfg->cache || !realpath(lxk_cfg->cache, c)) return;
	snprintf(l, sizeof l, "%s/.nofollow", c);
	if (lstat(l, &st) && symlink(".", l) && errno != EEXIST) return;  // (making one may wait for the file system)
	snprintf(l, sizeof l, "%s/.nofollow/.nofollow", c);  // through a link
	nofollow_any = fstatat(AT_FDCWD, l, &st, AT_SYMLINK_NOFOLLOW) == 0 &&
	               fstatat(AT_FDCWD, l, &st, AT_SYMLINK_NOFOLLOW | AT_SYMLINK_NOFOLLOW_ANY) && errno == ELOOP;
}

// Is guest path `work` (absolute, lexical "." and "//" allowed) free of symlinks to follow? host: root + work then.
// A component that is missing or no directory ends the lookup: nothing after it can be a link. ".." is left to the
// walk, which resolves what is before it first.
static int plain_path(const char *work, int follow, char *host, size_t cap) {
	if (nofollow_any <= 0) return 0;
	size_t n = rootlen;
	if (rootlen >= cap) return 0;
	memcpy(host, root, rootlen);
	for (const char *p = work; *p;) {
		while (*p == '/') p++;
		size_t k = strcspn(p, "/");
		if (!k) break;
		if (k == 2 && p[0] == '.' && p[1] == '.') return 0;
		if (k != 1 || p[0] != '.') {
			if (k >= 256 || n + 1 + k >= cap || n - rootlen + 1 + k >= 1024) return 0;  // the walk reports it
			host[n++] = '/';
			memcpy(host + n, p, k);
			n += k;
		}
		p += k;
	}
	if (n == rootlen) { if (n + 1 >= cap) return 0; host[n++] = '/'; }
	host[n] = 0;
	struct stat st;
	if (!fstatat(AT_FDCWD, host, &st, AT_SYMLINK_NOFOLLOW | AT_SYMLINK_NOFOLLOW_ANY)) return !follow || !S_ISLNK(st.st_mode);
	return errno == ENOENT || errno == ENOTDIR;
}

static int ctty;  // lx_file.tty value of the pty this process made its controlling tty (TIOCSCTTY), 0: none

void lx_fs_init(void) {
	if (!realpath(lxk_cfg->root, root)) strncpy(root, lxk_cfg->root, sizeof root - 1);
	rootlen = strlen(root);
	while (rootlen > 1 && root[rootlen - 1] == '/') root[--rootlen] = 0;
	if (nofollow_any < 0) nofollow_probe();
	lx_mnt_forget();
	lx_fs_reset();
}
void lx_fs_reset(void) {  // a new guest process
	strcpy(gcwd_, "/");
	gjail_[0] = 0;
	ctty = 0;
}

// Host passthrough for a few device paths.
static int host_dev(const char *g) {
	return !strcmp(g, "/dev/null") || !strcmp(g, "/dev/zero") || !strcmp(g, "/dev/urandom") ||
	       !strcmp(g, "/dev/random");
}

// "/dev/ptmx" -> -2, "/dev/pts/N" -> N, else -1.
static int pty_path(const char *g) {
	if (!strcmp(g, "/dev/ptmx") || !strcmp(g, "/dev/pts/ptmx")) return -2;
	if (strncmp(g, "/dev/pts/", 9) || !g[9]) return -1;
	char *end;
	long n = strtol(g + 9, &end, 10);
	return *end || n < 0 || n > 1000 ? -1 : (int)n;
}

// stat of a device: char device, Linux numbering (ptmx 5:2, pts 136:N, console tty 4:1, card0 226:0,
// eventN 13:64+N, tty 5:0). pts: -2 ptmx, -1 console, -3 card0, -4 /dev/tty, -10-N eventN, else /dev/pts/pts.
static void tty_stat(struct stat *st, int pts) {
	st->st_mode = S_IFCHR | (pts == -2 || pts == -4 ? 0666 : pts <= -10 ? 0660 : 0620);
	st->st_rdev = pts <= -10 ? makedev(13, 64 + (-10 - pts)) : pts == -3 ? makedev(226, 0) : pts == -4 ? makedev(5, 0) : pts == -2 ? makedev(5, 2)
	              : pts == -1 ? makedev(4, 1) : makedev(136, pts);
	st->st_ino = 0x7700 + (ino_t)(pts + 100);
	st->st_dev = makedev(0, 5);  // one "devtmpfs" for path stat and fd fstat alike (ttyname compares dev + ino)
	st->st_nlink = 1;
	st->st_uid = st->st_gid = 0;
	if (pts >= 0) lx_pty_stat(pts, st);
}
static int dev_of(int ty) {
	return ty >= LX_DEV_INPUT ? -10 - (ty - LX_DEV_INPUT) : ty == LX_DEV_DRM ? -3 : ty < 0 ? -2 : ty - 2;
}

// Guest directory of a host fd (for *at() with a real dirfd).
static int fd_guest_dir(int fd, char *out, size_t cap) {
	char hp[1024];
	if (fcntl(fd, F_GETPATH, hp) < 0) return -1;
	if (strncmp(hp, root, rootlen) || (hp[rootlen] && hp[rootlen] != '/')) return -1;
	snprintf(out, cap, "%s", hp[rootlen] ? hp + rootlen : "/");
	return 0;
}

#define PATH_L 4096  // Linux's PATH_MAX, with the NUL
// Resolves guest path `g` (relative to guest dir `base`) to a host path. follow: resolve a final symlink too.
static int resolve(const char *base, const char *g, int follow, char *host, size_t cap) {
	char work[1024 + PATH_L], comp[256];
	char out[1024] = "";  // canonical guest path being built, "" = "/"
	const char *jail = jailp();
	if (snprintf(work, sizeof work, "%s%s%s", g[0] == '/' ? jail : base, g[0] == '/' && !*jail ? "" : "/", g) >= (int)sizeof work) return -36;
	const char *walked = work + strlen(g[0] == '/' ? jail : base);  // the jail and cwd before this are not walked again
	int checked = !lx_privileged();
	if (host_dev(work)) { snprintf(host, cap, "%s", work); return 0; }
	int plain = plain_path(work, follow, host, cap);
	if (plain && !checked) {
		const char *g = host + rootlen;
		if (host_dev(g)) memmove(host, g, strlen(g) + 1);  // an unclean path
		return 0;
	}
	int links = 0, gone = 0;
	const char *p = work;
	while (*p) {
		while (*p == '/') p++;
		if (!*p) break;
		size_t n = strcspn(p, "/");
		if (n >= sizeof comp) return -36;
		if (checked && p >= walked) {  // search permission on the directory the name is looked up in
			char dp[1200];
			snprintf(dp, sizeof dp, "%s%s", root, out);
			long e = lx_may_search(dp);
			if (e) return (int)e;
		}
		memcpy(comp, p, n); comp[n] = 0;
		p += n;
		int last = !*p || !p[strspn(p, "/")];
		if (!strcmp(comp, ".")) continue;
		if (!strcmp(comp, "..")) { if (gone && strncmp(out, "/proc", 5)) return -2; if (*jail && !strcmp(out, jail)) continue; char *s = strrchr(out, '/'); if (s) *s = 0; continue; }
		size_t ol = strlen(out);
		if (ol + 1 + n >= sizeof out) return -36;
		out[ol] = '/'; memcpy(out + ol + 1, comp, n + 1);
		if ((last && !follow) || plain) continue;  // plain: only the search permissions were left to check
		char hp[1200], tgt[1024];
		snprintf(hp, sizeof hp, "%s%s", root, out);
		ssize_t k = readlink(hp, tgt, sizeof tgt - 1);
		if (k < 0) { gone |= errno == ENOENT; continue; }  // not a symlink (or missing: the host call reports it)
		if (++links > 40) return -40;
		tgt[k] = 0;
		out[ol] = 0;  // drop the link itself; splice its target in front of the rest
		char rest[1024 + PATH_L];
		snprintf(rest, sizeof rest, "%s%s%s", tgt, *p ? "/" : "", p);
		if (tgt[0] == '/') snprintf(out, sizeof out, "%s", jail);
		snprintf(work, sizeof work, "%s", rest);
		p = work;
		walked = work;
	}
	if (host_dev(out)) { snprintf(host, cap, "%s", out); return 0; }  // through a symlink or an unclean path
	if (snprintf(host, cap, "%s%s", root, out[0] ? out : "/") >= (int)cap) return -36;
	return 0;
}

static int path_at(long dirfd, const char *g, int follow, char *host, size_t cap) {
	char base[1024];
	size_t n = strlen(g);
	if (!n) return -2;
	if (n >= PATH_L) return -36;
	int slash = g[n - 1] == '/';  // then it names a directory, through a symlink too
	if (g[0] == '/' || (int)dirfd == -100) snprintf(base, sizeof base, "%s", cwdp());
	else if (lx_fd_tty((int)dirfd) == LX_DEV_PROCDIR) { if (lx_proc_dirpath(lx_fd_host((int)dirfd), base, sizeof base)) return -9; }
	else if (fd_guest_dir(lx_fd_host((int)dirfd), base, sizeof base)) {
		struct stat st;  // a pipe, /dev/null; a directory that is gone
		return fstat(lx_fd_host((int)dirfd), &st) ? -9 : S_ISDIR(st.st_mode) ? -2 : -20;
	}
	int rc = resolve(base, g, follow || slash, host, cap);
	struct stat st;
	return !rc && slash && !stat(host, &st) && !S_ISDIR(st.st_mode) ? -20 : rc;  // (one that is not there: the caller's)
}

// path_at for calls on the file itself: a /proc link (/proc/self/fd/N: how libcs and systemd change what an O_PATH fd
// names) leads to what it stands for. shortcut: by its path, so not to a file that has none any more
static int file_at(long dirfd, const char *g, int follow, char *host, size_t cap) {
	int rc = path_at(dirfd, g, follow, host, cap);
	const char *p = rc || !follow ? NULL : lx_guest_of_host(host);
	if (!p || strncmp(p, "/proc/", 6)) return rc;
	char t[1200] = "";
	long n = lx_proc_readlink(p, t, sizeof t - 1);
	if (n < 1 || *t != '/') return rc;  // no link
	t[n] = 0;
	lx_perm_off(1);  // no walk along that path
	rc = path_at(-100, t, 1, host, cap);
	lx_perm_off(0);
	return rc;
}

// The last component of a path: 1 ".", 2 "..", else 0
static int dots(const char *g) {
	size_t n = strlen(g), e;
	while (n && g[n - 1] == '/') n--;
	for (e = n; n && g[n - 1] != '/'; n--) {}
	return e - n == 1 && g[n] == '.' ? 1 : e - n == 2 && g[n] == '.' && g[n + 1] == '.' ? 2 : 0;
}

const char *lx_fs_cwd(void) { return cwdp(); }
const char *lx_fs_jail(void) { return jailp(); }
void lx_fs_set_jail(const char *g) { snprintf(jailp(), sizeof gjail_, "%s", g); }

int lx_fs_set_cwd(const char *g) {
	char hp[1200];
	lx_perm_off(1);  // restoring a fork child's cwd, which it may no longer be able to reach (su from /root)
	int rc = path_at(-100, g, 1, hp, sizeof hp);
	lx_perm_off(0);
	if (rc) return rc;
	if (chdir(hp)) return (int)lx_err(errno);
	const char *gg = lx_guest_of_host(hp);
	snprintf(cwdp(), sizeof gcwd_, "%s", gg ? gg : "/");
	return 0;
}

int lx_path(long dirfd, const char *guest, char *host, size_t cap) { return path_at(dirfd, guest, 1, host, cap); }
int lx_path_file(long dirfd, const char *guest, char *host, size_t cap) { return file_at(dirfd, guest, 1, host, cap); }
int lx_path_nofollow(long dirfd, const char *guest, char *host, size_t cap) { return path_at(dirfd, guest, 0, host, cap); }

const char *lx_guest_of_host(const char *hp) {
	if (strncmp(hp, root, rootlen)) return NULL;
	return hp[rootlen] ? hp + rootlen : "/";
}

// /proc/self/fd/N (ttyname, realpath of an fd): the guest path of what guest fd N is. -1: not open.
int lx_fd_guest_path(int pfd, char *g, size_t cap) {
	char hp[1200];
	if (lx_fd_host(pfd) < 0) return -1;
	int ty = lx_fd_tty(pfd);
	if (ty == 1) snprintf(g, cap, "/dev/console");
	else if (ty > 1 && ty < LX_DEV_DRM) snprintf(g, cap, "/dev/pts/%d", ty - 2);
	else if (ty < 0) snprintf(g, cap, "/dev/ptmx");
	else if (ty == LX_DEV_DRM) snprintf(g, cap, "/dev/dri/card0");
	else if (ty >= LX_DEV_INPUT && ty < LX_DEV_TIMERFD) snprintf(g, cap, "/dev/input/event%d", ty - LX_DEV_INPUT);
	else if (LX_IS_SND(ty)) snprintf(g, cap, "/dev/snd/%s", lx_snd_name(ty - LX_DEV_SND));
	else if (ty == LX_DEV_PROCDIR) lx_proc_dirpath(lx_fd_host(pfd), g, cap);
	else if (ty && ty != LX_DEV_CGROUP && ty != LX_DEV_COMM && ty != LX_DEV_HOSTNAME && ty != LX_DEV_DOMAINNAME && ty != LX_DEV_DGRAM && ty != LX_DEV_SEQPACKET) snprintf(g, cap, "anon_inode:[%s]", ty == LX_DEV_TIMERFD ? "timerfd" : ty == LX_DEV_EVENTFD ? "eventfd" : ty == LX_DEV_SIGNALFD ? "signalfd" : ty == LX_DEV_INOTIFY ? "inotify" : ty == LX_DEV_EPOLL ? "eventpoll" : ty == LX_DEV_PIDFD || ty == LX_DEV_PIDFD_NB ? "pidfd" : "socket");
	else if (fcntl(lx_fd_host(pfd), F_GETPATH, hp) == 0 && host_dev(hp)) snprintf(g, cap, "%s", hp);
	else if (fcntl(lx_fd_host(pfd), F_GETPATH, hp) == 0 && !strncmp(hp, root, rootlen) && (hp[rootlen] == '/' || !hp[rootlen]))
		snprintf(g, cap, "%s", hp[rootlen] ? hp + rootlen : "/");
	else {  // pipe:[ino] / socket:[ino] as Linux; [VERIFY] iOS gives pipes and sockets a nonzero st_ino
		struct stat st;
		int ok = !fstat(lx_fd_host(pfd), &st);
		unsigned long long ino = ok && st.st_ino ? (unsigned long long)st.st_ino : (unsigned long long)pfd;
		// shortcut: files outside the guest root show as sockets, upgrade if a tool needs their real kind
		snprintf(g, cap, "%s:[%llu]", ok && S_ISFIFO(st.st_mode) ? "pipe" : "socket", ino);
	}
	return 0;
}

// The sound nodes are placeholder files: a listing must call them character devices (PipeWire counts a card's
// PCMs by d_type)
static int snd_node(int dir, const char *name) {
	char hp[1024], p[280];
	const char *g;
	snprintf(p, sizeof p, "/dev/snd/%s", name);
	return lx_snd_path(p) >= 0 && !fcntl(dir, F_GETPATH, hp) && (g = lx_guest_of_host(hp)) && !strcmp(g, "/dev/snd");
}

// ---- directories (getdents64 over readdir; one DIR* per guest fd, in its lx_file) ----
static long getdents64(int g, uint8_t *buf, size_t cap) {
	int h = lx_fd_host(g);
	if (h < 0) return -9;
	if (lx_fd_tty(g) == LX_DEV_PROCDIR) return lx_proc_getdents(h, buf, cap);
	DIR *dir = lx_files[g].dir;
	if (!dir) {
		struct stat st;
		if (lx_fd_is_path(h)) return -9;
		if (!fstat(h, &st) && S_ISDIR(st.st_mode) && !st.st_nlink) return -2;  // removed
		int d = dup(h);
		if (d < 0 || !(dir = fdopendir(d))) { if (d >= 0) close(d); return lx_err(errno); }
		lx_files[g].dir = dir;
	}
	size_t used = 0;
	static _Atomic long cookie = 1;  // d_off: opaque, and lseek on a directory only rewinds (case 62)
	for (;;) {
		// an entry that did not fit is kept for the next call: it stays valid until the next readdir. Not telldir
		// and seekdir: Darwin keeps a list of every position handed out and searches it
		struct dirent *e = lx_files[g].held ? lx_files[g].held : readdir(dir);
		if (!e) break;
		lx_files[g].held = NULL;
		size_t nl = strlen(e->d_name), rl = (19 + nl + 1 + 7) & ~(size_t)7;
		if (used + rl > cap) { lx_files[g].held = e; if (!used) return -22; break; }
		uint8_t *d = buf + used;
		uint64_t ino = e->d_ino; int64_t off = atomic_fetch_add(&cookie, 1); uint16_t r16 = (uint16_t)rl;
		memcpy(d, &ino, 8); memcpy(d + 8, &off, 8); memcpy(d + 16, &r16, 2);
		d[18] = e->d_type == DT_REG && snd_node(h, e->d_name) ? DT_CHR : e->d_type;  // DT_* values match
		memcpy(d + 19, e->d_name, nl + 1);
		memset(d + 19 + nl + 1, 0, rl - 19 - nl - 1);
		used += rl;
	}
	return (long)used;
}

int lx_fd_is_path(int h) { int f = fcntl(h, F_GETFL); return f >= 0 && f & O_EVTONLY; }  // O_PATH (lx_open_flags)

#define A(i) (r->x[i])
#define S(i) ((const char *)r->x[i])
#define H(i) ({ int _h = lx_fd_host((int)r->x[i]); if (_h < 0) return -9; _h; })  // guest fd arg -> host fd
// the /dev/pts number of a guest fd that is a pty slave, else -1
static int fd_pts(int g) { int t = lx_fd_tty(g); return t > 1 && t < LX_DEV_DRM ? t - 2 : -1; }
#define RET(e) do { long _v = (long)(e); return _v < 0 ? lx_err(errno) : _v; } while (0)

#define L_O_PATH 010000000
// (Darwin reads through O_EVTONLY.) shortcut: known where it was opened and to its dups, not after exec or SCM_RIGHTS
#define O_PATH_FD(i) (A(i) < LX_MAXFD && lx_files[A(i)].path)
// What the mount an open file is on makes of its stat. That there is nothing to change (on the root mount, or no
// guest path at all: pipes, sockets) is remembered for the descriptor, as F_GETPATH costs more than the rest of fstat; as on Linux, a later mount does not move an open file
static void fd_mnt_stat(int g, struct stat *st) {
	if (lx_files[g].onroot) return;
	char gbuf[1200];
	if (!lx_fd_guest_path(g, gbuf, sizeof gbuf) && (gbuf[0] != '/' || lx_mnt_stat(gbuf, st))) lx_files[g].onroot = 1;
}

// openat of a real file (or one of lxk's host-side stand-ins): permissions, and the owner of a new file
static long open_check(const char *hp, long fl) {
	int creat = (fl & 0100) != 0, nofollow = (fl & 0100000) != 0;
	int want = ((fl & 3) == 0 ? 4 : (fl & 3) == 1 ? 2 : 6) | (fl & 01000 ? 2 : 0);
	struct stat st;
	if (fl & L_O_PATH) return 0;  // no access to the file
	if (((fl & 3) || fl & 01100) && lx_may_change(-1, hp)) {  // a read-only mount: no writing, no new files
		int have = !(nofollow ? lstat(hp, &st) : stat(hp, &st));
		if (have ? S_ISREG(st.st_mode) && !(creat && fl & 0200) && ((fl & 3) || fl & 01000) : creat) return -30;
	}
	if (lx_privileged()) return 0;
	if (nofollow ? lstat(hp, &st) : stat(hp, &st)) return errno == ENOENT && creat ? lx_may_create(hp) : 0;
	// O_EXCL, a symlink (ELOOP), writing to a directory (EISDIR): the host's errors come first
	if ((creat && (fl & 0200)) || S_ISLNK(st.st_mode) || (S_ISDIR(st.st_mode) ? want & 2 : fl & 040000)) return 0;
	lx_meta_apply(&st, -1, hp, nofollow);
	if (fl & 01000000 && st.st_uid != lx_cred.u[3]) return -1;  // O_NOATIME: the owner's (it does nothing here)
	return lx_may_at(hp, nofollow, &st, want);
}

// rename and link do not cross mounts, though here they all are one disk
static int cross_mount(const char *hp, const char *hp2) {
	int a = lx_mnt_id(lx_guest_of_host(hp), NULL), b = lx_mnt_id(lx_guest_of_host(hp2), NULL);
	return a && b && a != b;
}

static int open_file(const char *hp, long fl, mode_t mode) {  // -> host fd, or -1 with errno
	int hf = lx_open_flags(fl), fd;
	struct lx_newown own;
	if (fl & L_O_PATH) return open(hp, hf);
	// root making a plain file in a plain directory: the host's file is already right
	if (!(fl & 0100) || (!lx_new_owner(hp, &own) && (mode & 07600) == 0600)) fd = open(hp, hf, mode);
	else {
		fd = open(hp, hf | O_EXCL, lx_host_mode(mode, 0));
		if (fd >= 0) lx_new_record(fd, NULL, mode & 07777, &own);
		else if (errno == EEXIST && !(fl & 0200)) fd = open(hp, hf, mode);
	}
	if (fd >= 0 && (fl & 01000) && !lx_privileged()) lx_drop_setid(fd, NULL);
	return fd;
}

// A new directory, FIFO, regular file or symlink: permissions before, owner after. make() -> 0 or -1 with errno.
static long make_node(const char *hp, long mode, int isdir, int (*make)(const char *, mode_t, const char *),
                      const char *arg) {
	struct stat st;
	long e = lx_may_change(-1, hp) && lstat(hp, &st) ? -30 : lx_may_create(hp);  // (one that is there: EEXIST)
	if (e) return e;
	struct lx_newown own;
	int need = lx_new_owner(hp, &own) || (mode >= 0 && ((mode & 07000) || (mode & (isdir ? 0700 : 0600)) != (isdir ? 0700 : 0600)));
	if (make(hp, mode < 0 ? 0 : need ? lx_host_mode((mode_t)mode, isdir) : (mode_t)mode, arg)) return lx_err(errno);
	if (need) lx_new_record(-1, hp, mode, &own);
	return 0;
}
static int make_dir(const char *hp, mode_t mode, const char *arg) { return mkdir(hp, mode); }
static int make_fifo(const char *hp, mode_t mode, const char *arg) { return mkfifo(hp, mode & 0777); }
static int make_sock(const char *hp, mode_t mode, const char *arg) {  // Darwin's mknod does not make any
	union { struct sockaddr_un un; uint8_t room[256]; } a = {.un.sun_family = AF_UNIX};
	size_t n = strlen(hp), at = offsetof(struct sockaddr_un, sun_path);
	if (at + n + 1 > 255) return errno = ENAMETOOLONG, -1;
	memcpy(a.room + at, hp, n + 1);
	a.un.sun_len = (unsigned char)(at + n + 1);
	int s = socket(AF_UNIX, SOCK_STREAM, 0), r = s < 0 ? -1 : bind(s, (struct sockaddr *)&a, a.un.sun_len), e = errno;
	if (s >= 0) close(s);
	if (!r) chmod(hp, mode & 0777);
	return errno = e, r;
}
static int make_link(const char *hp, mode_t mode, const char *arg) { return symlink(arg, hp); }
static int make_file(const char *hp, mode_t mode, const char *arg) {
	int fd = open(hp, O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC, mode & 0777);
	if (fd >= 0) close(fd);
	return fd < 0 ? -1 : 0;
}

// Linux moves at most 0x7ffff000 bytes a call and says how many; Darwin refuses more than INT_MAX (EINVAL)
#define MAXRW 0x7ffff000ull
static int too_large(long nr, const struct lx_regs *r) {
	if (nr != 65 && nr != 66) return A(2) > MAXRW;
	const struct iovec *v = (const struct iovec *)A(1);
	uint64_t all = 0;
	for (int i = 0; i < (int)A(2) && i < 1024 && all <= MAXRW; i++) all += v[i].iov_len < MAXRW + 1 ? v[i].iov_len : MAXRW + 1;
	return all > MAXRW;
}
static __attribute__((noinline)) long large_rw(long nr, struct lx_regs *r, int *handled) {
	struct lx_regs q = *r;  // the guest's registers stay as they are
	struct iovec v[1024];
	if (nr == 65 || nr == 66) {
		const struct iovec *in = (const struct iovec *)A(1);
		uint64_t left = MAXRW;
		int n = 0;
		for (int i = 0; i < (int)A(2) && i < 1024; i++) if ((int64_t)in[i].iov_len < 0) return -22;
		for (; n < (int)A(2) && n < 1024 && left; n++) {
			v[n] = in[n];
			if (v[n].iov_len > left) v[n].iov_len = left;
			left -= v[n].iov_len;
		}
		q.x[1] = (uint64_t)v, q.x[2] = (uint64_t)n;
	} else q.x[2] = MAXRW;
	return sys_fs(nr, &q, handled);
}

long sys_fs(long nr, struct lx_regs *r, int *handled) {
	char hp[1200], hp2[1200];
	int rc;
	*handled = 1;
	if (nr >= 63 && nr <= 68 && too_large(nr, r)) return large_rw(nr, r, handled);
	if ((nr == 65 || nr == 66) && !A(2)) return H(0) < 0 ? -9 : 0;  // no pieces: Darwin's EINVAL
	int ty = nr >= 63 && nr <= 66 ? lx_fd_tty((int)A(0)) : 0;
	if (ty == LX_DEV_SEQPACKET || ty == LX_DEV_DGRAM) return lx_sock_rw(nr, r, H(0), ty);
	switch (nr) {
	case 63:
		if (O_PATH_FD(0)) return -9;
		if (ty) {
			if (LX_IS_SND(ty)) return lx_snd_rw(H(0), ty, (void *)A(1), A(2), 0);
			if (ty == LX_DEV_TIMERFD || ty == LX_DEV_EVENTFD) return lx_counter_read(H(0), (void *)A(1), A(2));
			if (ty == LX_DEV_INOTIFY) return lx_inotify_read(H(0), (void *)A(1), A(2));
			if (ty == LX_DEV_SIGNALFD) return lx_signalfd_read(H(0), (void *)A(1), A(2));
			if (ty == LX_DEV_CGROUP) return lx_cg_read(H(0), (void *)A(1), A(2));
			if (lx_fd_is_tty((int)A(0))) return lx_tty_read(ty - 1, H(0), (void *)A(1), A(2));
			if (ty < 0) return lx_tty_master_read(-ty - 1, H(0), (void *)A(1), A(2));
		}
		RET(read(H(0), (void *)A(1), A(2)));
	case 64:
		if (ty) {
			if (LX_IS_SND(ty)) return lx_snd_rw(H(0), ty, (void *)A(1), A(2), 1);
			if (ty == LX_DEV_CGROUP) return lx_cg_write(H(0), (const void *)A(1), A(2));
			if (ty == LX_DEV_EVENTFD) return lx_eventfd_write(H(0), (const void *)A(1), A(2));
			if (ty == LX_DEV_COMM) return lx_comm_write(H(0), (const void *)A(1), A(2));
			if (ty == LX_DEV_HOSTNAME || ty == LX_DEV_DOMAINNAME) return lx_uts_write(ty == LX_DEV_DOMAINNAME, H(0), (const void *)A(1), A(2));
			if (lx_fd_is_tty((int)A(0))) { long j = lx_tty_write_check(ty - 1); if (j) return j; }  // TOSTOP
		}
		if (lx_write_limited((int)A(0))) {
			size_t n = A(2);
			long e = lx_write_check((int)A(0), -1, &n);
			if (e) return e;
			RET(write(H(0), (const void *)A(1), n));
		}
		RET(write(H(0), (const void *)A(1), A(2)));
	case 65: if (O_PATH_FD(0)) return -9;
		if (lx_fd_tty((int)A(0)) == LX_DEV_CGROUP) {  // musl's stdio reads with readv
			const struct iovec *iv = (const struct iovec *)A(1);
			long tot = 0;
			for (int i = 0; i < (int)A(2); i++) {
				long k = lx_cg_read(H(0), iv[i].iov_base, iv[i].iov_len);
				if (k < 0) return tot ? tot : k;
				tot += k;
				if ((size_t)k < iv[i].iov_len) break;
			}
			return tot;
		}
		if (lx_fd_tty((int)A(0)) == LX_DEV_TIMERFD || lx_fd_tty((int)A(0)) == LX_DEV_EVENTFD) {  // one buffer, as Linux
			const struct iovec *iv = (const struct iovec *)A(1);
			if (A(2) > 1024) return -22;
			size_t room = 0, at = 0;
			for (int i = 0; i < (int)A(2); i++) room += iv[i].iov_len < 8 ? iv[i].iov_len : 8;
			if (!A(2)) return 0;
			char v[8];
			long k = lx_counter_read(H(0), v, room < 8 ? room : 8);
			for (int i = 0; i < (int)A(2) && at < 8 && k == 8; i++) {
				size_t n = iv[i].iov_len < 8 - at ? iv[i].iov_len : 8 - at;
				memcpy(iv[i].iov_base, v + at, n);
				at += n;
			}
			return k;
		}
		if (lx_fd_tty((int)A(0)) == LX_DEV_SIGNALFD) {  // the first buffer: shortcut, nobody scatters records
			const struct iovec *iv = (const struct iovec *)A(1);
			return (int)A(2) > 0 ? lx_signalfd_read(H(0), iv[0].iov_base, iv[0].iov_len) : 0;
		}
		if (lx_fd_is_tty((int)A(0))) return lx_tty_readv(lx_fd_tty((int)A(0)) - 1, H(0), (const struct iovec *)A(1), (int)A(2));
		if (lx_fd_tty((int)A(0)) < 0 && (int)A(2) > 0) {  // a pty master: the first piece (a short read is allowed)
			const struct iovec *iv = (const struct iovec *)A(1);
			return lx_tty_master_read(-lx_fd_tty((int)A(0)) - 1, H(0), iv[0].iov_base, iv[0].iov_len);
		}
		RET(readv(H(0), (const struct iovec *)A(1), (int)A(2)));
	case 66: if (lx_fd_tty((int)A(0)) == LX_DEV_COMM) {  // stdio: the first piece is the name
			const struct iovec *iv = (const struct iovec *)A(1);
			long all = 0, rv = 0;
			for (int i = 0; i < (int)A(2); i++) {
				if (!all && iv[i].iov_len) rv = lx_comm_write(H(0), iv[i].iov_base, iv[i].iov_len);
				all += (long)iv[i].iov_len;
			}
			return rv < 0 ? rv : all;
		}
		if (lx_fd_tty((int)A(0)) == LX_DEV_HOSTNAME || lx_fd_tty((int)A(0)) == LX_DEV_DOMAINNAME) {
			const struct iovec *iv = (const struct iovec *)A(1);
			long tot = 0;
			for (int i = 0; i < (int)A(2); i++)
				tot += lx_uts_write(lx_fd_tty((int)A(0)) == LX_DEV_DOMAINNAME, H(0), iv[i].iov_base, iv[i].iov_len);
			return tot;
		}
		if (lx_fd_tty((int)A(0)) == LX_DEV_CGROUP) {
			const struct iovec *iv = (const struct iovec *)A(1);
			int cnt = (int)A(2);
			long tot = 0;
			char tmp[256];
			for (int i = 0; i < cnt && (size_t)tot < sizeof tmp - 1; i++) {
				size_t take = iv[i].iov_len;
				if (take > sizeof tmp - 1 - (size_t)tot) take = sizeof tmp - 1 - (size_t)tot;
				memcpy(tmp + tot, iv[i].iov_base, take);
				tot += (long)take;
			}
			long rv = lx_cg_write(H(0), tmp, (size_t)tot);
			if (rv < 0) return rv;
			long all = 0;
			for (int i = 0; i < cnt; i++) all += (long)iv[i].iov_len;
			return all;
		}
		if (lx_fd_tty((int)A(0)) == LX_DEV_EVENTFD) {  // Linux writes it once per piece
			const struct iovec *iv = (const struct iovec *)A(1);
			if (A(2) > 1024) return -22;
			long tot = 0;
			for (int i = 0; i < (int)A(2); i++) {
				long k = lx_eventfd_write(H(0), iv[i].iov_base, iv[i].iov_len);
				if (k < 0) return tot ? tot : k;
				tot += k;
				if ((size_t)k != iv[i].iov_len) break;
			}
			return tot;
		}
		if (lx_fd_is_tty((int)A(0))) { long j = lx_tty_write_check(lx_fd_tty((int)A(0)) - 1); if (j) return j; }
		if (lx_write_limited((int)A(0))) return lx_writev_checked((int)A(0), (const struct iovec *)A(1), (int)A(2), -1);
		RET(writev(H(0), (const struct iovec *)A(1), (int)A(2)));
	case 67: if (O_PATH_FD(0)) return -9; RET(pread(H(0), (void *)A(1), A(2), (off_t)A(3)));
	case 68: {
		size_t n = A(2);
		if (lx_write_limited((int)A(0)) && (int64_t)A(3) >= 0) {
			long e = lx_write_check((int)A(0), (int64_t)A(3), &n);
			if (e) return e;
		}
		RET(pwrite(H(0), (const void *)A(1), n, (off_t)A(3)));
	}
	case 62: { int h = H(0); if (lx_files[A(0)].dir && A(1) == 0 && A(2) == 0) rewinddir(lx_files[A(0)].dir), lx_files[A(0)].held = NULL;
		int wh = (int)A(2);  // Linux: SEEK_DATA 3, SEEK_HOLE 4; Darwin has them the other way round (cp of a sparse file copied the holes)
		if (wh < 0 || wh > 4) return h < 0 ? -9 : -22;
		RET(lseek(h, (off_t)A(1), wh == 3 ? SEEK_DATA : wh == 4 ? SEEK_HOLE : wh)); }
	case 57: return lx_fd_close((int)A(0));
	case 436: {  // close_range(first, last, flags): CLOSE_RANGE_CLOEXEC 4 marks instead; UNSHARE 2: one table anyway
		if (A(0) > A(1) || (A(2) & ~6ull)) return -22;
		for (uint64_t g = A(0); g <= A(1) && g < LX_MAXFD; g++)
			if (lx_files[g].host >= 0) { if (A(2) & 4) lx_files[g].cloexec = 1; else lx_fd_close((int)g); }
		return 0;
	}
	case 32: {  // LOCK_SH 1, EX 2, NB 4, UN 8, as Darwin's
		int op = (int)A(1) & ~4, h = H(0);
		if (op != 1 && op != 2 && op != 8) return -22;
		RET(flock(h, (int)A(1)));
	}
	case 71: {  // sendfile(out, in, offset*, count): copy through a buffer (Darwin sendfile only does file -> socket)
		int out = H(0), in = H(1);
		// as Linux: a tty is no sendfile source (EINVAL; callers fall back to read/write). Reading the tty's host
		// socket here would also skip the line discipline's EOF (busybox cat > f, then ^D, never ended)
		if (lx_fd_is_tty((int)A(1)) || lx_fd_tty((int)A(0)) == LX_DEV_SEQPACKET) return -22;  // (its messages are framed by write)
		int64_t *offp = (int64_t *)A(2);
		size_t left = A(3), done = 0;
		if (lx_write_limited((int)A(0))) {
			long e = lx_write_check((int)A(0), -1, &left);
			if (e) return e;
		}
		char buf[65536];
		while (left) {
			size_t want = left < sizeof buf ? left : sizeof buf;
			ssize_t k = offp ? pread(in, buf, want, (off_t)(*offp + (int64_t)done)) : read(in, buf, want);
			if (k < 0) { if (done) break; return lx_err(errno); }
			if (k == 0) break;
			ssize_t w = write(out, buf, (size_t)k);
			if (w < 0) {
				int e = errno;
				if (!offp) lseek(in, -(off_t)k, SEEK_CUR);  // shortcut: lost from a non-seekable input
				if (!done) return lx_err(e);  // not 0: nginx takes that for a truncated file
				break;
			}
			done += (size_t)w;
			left -= (size_t)w;
			if (w < k) { if (!offp) lseek(in, (off_t)(w - k), SEEK_CUR); break; }
		}
		if (offp) *offp += (int64_t)done;
		return (long)done;
	}
	case 43: case 44: {  // statfs(path, buf), fstatfs(fd, buf): Linux aarch64 struct statfs (120 bytes)
		struct statfs d;
		char gbuf[1200];
		const char *g = NULL;
		if (nr == 44) {
			if (fstatfs(H(0), &d)) {
				struct stat st;
				if (errno == EBADF || fstat(H(0), &st) || (!S_ISFIFO(st.st_mode) && !S_ISSOCK(st.st_mode))) return lx_err(errno);
				uint64_t *o = (uint64_t *)A(1);  // Darwin: EINVAL
				memset(o, 0, 120);
				o[0] = S_ISFIFO(st.st_mode) ? 0x50495045 : 0x534f434b, o[1] = o[9] = 4096, o[8] = 255;  // PIPEFS_MAGIC, SOCKFS_MAGIC
				return 0;
			}
			if (!lx_fd_guest_path((int)A(0), gbuf, sizeof gbuf) && gbuf[0] == '/') g = gbuf;
		} else {
			char hp[PATH_MAX];
			long e = lx_path_file(-100, S(0), hp, sizeof hp);
			if (e < 0) return e;
			if (statfs(hp, &d)) return lx_err(errno);
			g = lx_guest_of_host(hp);
		}
		uint64_t *o = (uint64_t *)A(1);
		memset(o, 0, 120);
		o[0] = 0xef53;  // EXT4_SUPER_MAGIC: default for the root disk
		o[1] = d.f_bsize; o[2] = d.f_blocks; o[3] = d.f_bfree; o[4] = d.f_bavail; o[5] = d.f_files; o[6] = d.f_ffree;
		o[8] = 255; o[9] = d.f_bsize;  // f_namelen, f_frsize (f_fsid stays 0)
		if (g) lx_mnt_statfs(g, o);
		return 0;
	}  // LOCK_SH/EX/NB/UN have the same values
	case 56: {  // openat
		long fl = (long)A(2);
		if (!lx_fd_room(1)) return -24;  // before anything is created
		// emulated devices (shortcut: absolute paths only)
		int dk = 0, dh = -1;
		if (lx_snd_path(S(1)) >= 0) return lx_snd_open(lx_snd_path(S(1)), fl);
		if (!strcmp(S(1), "/dev/dri/card0")) {
			long h = lx_drm_open();
			if (h < 0) return h;
			dh = (int)h; dk = LX_DEV_DRM;
		} else if (lx_input_path(S(1)) >= 0) {
			int n = lx_input_path(S(1));
			long e = lk_input(n, &dh);
			if (e < 0) return e;
			dk = LX_DEV_INPUT + n;
		} else if (!strcmp(S(1), "/dev/tty")) {
			// the controlling terminal: the pty this process took with TIOCSCTTY, else the tty on fd 0, 1 or 2
			// shortcut: not inherited across fork/exec as a record (children find it on their fds 0-2)
			if (ctty > 1) {
				long e = lk_pty(1, ctty - 1, &dh);
				if (e < 0) return e;
				dk = ctty;
			} else {
				int t = lx_fd_is_tty(0) ? 0 : lx_fd_is_tty(1) ? 1 : lx_fd_is_tty(2) ? 2 : -1;
				if (t < 0) return -6;  // ENXIO: no controlling terminal
				return lx_fd_dup(t, 0, -1, (fl & 02000000) != 0);
			}
		} else if (pty_path(S(1)) != -1) {  // the controlling-tty rules of O_NOCTTY are not modelled
			int pty = pty_path(S(1));
			long id = lk_pty(pty == -2 ? 0 : 1, pty + 1, &dh);
			if (id < 0) return id;
			dk = pty == -2 ? -(int)id - 1 : pty + 2;
			if (pty == -2) lx_pty_new((int)id - 1), lx_tty_master_new((int)id);
		}
		if (dk) {
			if (fl & 04000) fcntl(dh, F_SETFL, fcntl(dh, F_GETFL) | O_NONBLOCK);  // O_NONBLOCK
			return lx_fd_install(dh, 0, -1, (fl & 02000000) != 0, dk);
		}
		if (fl & L_O_PATH) fl &= L_O_PATH | 02140000;  // only O_CLOEXEC, O_DIRECTORY and O_NOFOLLOW count with it
		// O_EXCL does not follow a symlink either: it is there (EEXIST)
		if ((rc = path_at((long)A(0), S(1), !(fl & 0100000) && (fl & 0300) != 0300, hp, sizeof hp))) return rc;
		if ((fl & 0100) && S(1)[strlen(S(1)) - 1] == '/') return -21;  // EISDIR
		const char *g = lx_guest_of_host(hp);
		if (g) lx_sysfs_power_refresh(g);
		char selfd[40];
		int pd = 0, sf = -1, e1 = 0;
		snprintf(selfd, sizeof selfd, "/proc/%d/fd/%%d%%n", (int)lx_getpid());
		// a tty or other emulated device by its /proc fd name (/dev/stdout): keep what lxk knows about it
		if (g && (sscanf(g, "/proc/self/fd/%d%n", &sf, &e1) == 1 || sscanf(g, selfd, &sf, &e1) == 1) && !g[e1] && lx_fd_tty(sf))
			return lx_fd_dup(sf, 0, -1, (fl & 02000000) != 0);
		long pv = g ? lx_proc_open(g, fl, &pd) : 1;
		int cx = (fl & 02000000) != 0;
		if (pv != 1) return pv < 0 ? pv : lx_fd_install((int)pv, 0, -1, cx, pd == 2 ? LX_DEV_COMM : pd == 3 ? LX_DEV_HOSTNAME : pd == 4 ? LX_DEV_DOMAINNAME : pd ? LX_DEV_PROCDIR : 0);
		long denied = open_check(hp, fl);
		if (denied) return denied;
		if (g) {
			int iscg = 0;
			long cv = lx_cg_open(hp, g, fl, &iscg);
			if (cv != 1) return cv < 0 ? cv : lx_fd_install((int)cv, 0, -1, cx, iscg ? LX_DEV_CGROUP : 0);
		}
		int h = open_file(hp, fl, (mode_t)A(3));
		// read-only, not O_DIRECTORY/O_PATH: may be ld.so opening a library (conv.c). Only an ELF costs more than
		// the one read; converting it replaces the file, which is then opened again
		char magic[4];
		if (h >= 0 && !(fl & 3) && !(fl & (040000 | 010000000)) && pread(h, magic, 4, 0) == 4 && !memcmp(magic, "\177ELF", 4)) {
			struct stat was, now;
			lx_conv_maybe(hp);
			if (!fstat(h, &was) && !stat(hp, &now) && (was.st_ino != now.st_ino || was.st_dev != now.st_dev)) {
				close(h);
				h = open_file(hp, fl & ~(long)0300 /* O_CREAT | O_EXCL */, 0);
			}
		}
		if (h < 0 && errno == EOPNOTSUPP) return -6;  // a socket: ENXIO. shortcut: with O_PATH too
		long fd = lx_fd_install(h, 0, -1, cx, 0);
		if (fd >= 0 && !(fl & 3)) lx_files[fd].reg = 0;
		if (fd >= 0 && fl & L_O_PATH) lx_files[fd].path = 1;
		return fd;
	}
	case 80: {
		struct stat st;
		if (fstat(H(0), &st)) return lx_err(errno);
		int ty = lx_fd_tty((int)A(0));
		if (ty && ty < LX_DEV_TIMERFD) tty_stat(&st, dev_of(ty));  // a socket underneath: show the device
		if (!ty || ty == LX_DEV_CGROUP) lx_meta_apply(&st, H(0), NULL, 0); else if (ty >= LX_DEV_TIMERFD) st.st_uid = st.st_gid = 0;  // (ttys: tty_stat)
		if (LX_IS_SND(ty)) lx_snd_stat(&st, ty - LX_DEV_SND);
		if (ty == LX_DEV_PROCDIR) st.st_mode = S_IFDIR | 0555;
		else if (!ty || ty == LX_DEV_CGROUP) fd_mnt_stat((int)A(0), &st);
		lx_stat_out(&st, (void *)A(1));
		return 0;
	}
	case 79: {  // newfstatat
		struct stat st;
		long fl = (long)A(3);
		if (fl & ~0x7900L) return -22;
		int pty = (fl & 0x1000) && !S(1)[0] ? -1 : !strcmp(S(1), "/dev/dri/card0") ? -3 : !strcmp(S(1), "/dev/tty") ? -4
		          : lx_input_path(S(1)) >= 0 ? -10 - lx_input_path(S(1)) : pty_path(S(1));
		if ((fl & 0x1000) && !S(1)[0]) {  // AT_EMPTY_PATH
			if (fstat(H(0), &st)) return lx_err(errno);
			int ty = lx_fd_tty((int)A(0));
			if (ty && ty < LX_DEV_TIMERFD) tty_stat(&st, dev_of(ty));
			if (!ty || ty == LX_DEV_CGROUP) lx_meta_apply(&st, H(0), NULL, 0); else if (ty >= LX_DEV_TIMERFD) st.st_uid = st.st_gid = 0;  // (ttys: tty_stat)
			if (LX_IS_SND(ty)) lx_snd_stat(&st, ty - LX_DEV_SND);
			if (ty == LX_DEV_PROCDIR) st.st_mode = S_IFDIR | 0555;
			else if (!ty || ty == LX_DEV_CGROUP) fd_mnt_stat((int)A(0), &st);
		} else if (pty != -1) {
			memset(&st, 0, sizeof st);
			tty_stat(&st, pty);
		} else {
			if ((rc = path_at((long)A(0), S(1), !(fl & 0x100), hp, sizeof hp))) return rc;
			const char *g = lx_guest_of_host(hp);
			long pv = g ? lx_proc_stat(g, !(fl & 0x100), &st) : 1;
			if (pv < 0) return pv;
			if (pv == 1) {
				if (((fl & 0x100) ? lstat(hp, &st) : stat(hp, &st))) return lx_err(errno);
				lx_meta_apply(&st, -1, hp, (fl & 0x100) != 0);
				if (g) lx_mnt_stat(g, &st);
				if (g && lx_snd_path(g) >= 0) lx_snd_stat(&st, lx_snd_path(g));  // a placeholder file underneath
			}
		}
		lx_stat_out(&st, (void *)A(2));
		return 0;
	}
	case 61: return getdents64((int)A(0), (uint8_t *)A(1), A(2));
	case 78: {  // readlinkat
		if (!*S(1) && (int)A(0) != -100) {  // the symlink an O_PATH fd is
			struct stat st;
			if (H(0) < 0) return -9;
			if (fstat(H(0), &st) || !S_ISLNK(st.st_mode) || fcntl(H(0), F_GETPATH, hp)) return -2;
			if ((int)A(3) <= 0) return -22;
			RET(readlink(hp, (char *)A(2), A(3)));
		}
		if ((rc = path_at((long)A(0), S(1), 0, hp, sizeof hp))) return rc;
		const char *g = lx_guest_of_host(hp);
		long pv = g ? lx_proc_readlink(g, (char *)A(2), A(3)) : 1;  // /proc/self/exe, /proc/PID/fd/N, ...
		if (pv != 1) return pv;
		if ((int)A(3) <= 0) return -22;
		RET(readlink(hp, (char *)A(2), A(3)));
	}
	case 48: case 439: {  // faccessat(dirfd, path, mode), faccessat2(..., flags): AT_EACCESS 0x200, real ids without
		long fl = nr == 439 ? (long)A(3) : 0;
		int want = (int)A(2);
		const char *name = (fl & 0x1000) && !*S(1) && (int)A(0) == -100 ? "." : S(1);  // AT_EMPTY_PATH of AT_FDCWD
		if (want & ~7 || fl & ~0x1300L) return -22;
		// not access(): X_OK is EPERM inside the iOS sandbox, and the host knows nothing of the guest's ids
		struct stat st;
		long e = 0;
		lx_perm_real_ids(!(fl & 0x200));
		if (!*name && (fl & 0x1000)) {  // the fd itself
			int h = lx_fd_host((int)A(0));
			if (h < 0 || fstat(h, &st)) e = -9;
			else if (!lx_privileged()) lx_meta_apply(&st, h, NULL, 0);
		} else if (!(e = file_at((long)A(0), name, !(fl & 0x100), hp, sizeof hp))) {
			const char *g = lx_guest_of_host(hp);
			long pv = g ? lx_proc_stat(g, !(fl & 0x100), &st) : 1;  // test -r /dev/stdin, -x /proc/self/exe
			if (pv < 0) e = pv;
			else if (pv == 1 && ((fl & 0x100) ? lstat(hp, &st) : stat(hp, &st))) e = lx_err(errno);
			else if (pv == 1 && !lx_privileged()) lx_meta_apply(&st, -1, hp, (fl & 0x100) != 0);  // root: the x bits are the host's
			if (!e && g && lx_snd_path(g) >= 0) lx_snd_stat(&st, lx_snd_path(g));
		}
		if (!e && want) e = lx_may(&st, want);
		if (!e && want & 2 && *name && (S_ISREG(st.st_mode) || S_ISDIR(st.st_mode))) e = lx_may_change(-1, hp);
		lx_perm_real_ids(0);
		return e;
	}
	case 17: {  // getcwd
		const char *cwd = cwdp(), *jail = jailp();
		size_t jl = strlen(jail);
		struct stat st;
		snprintf(hp, sizeof hp, "%s%s", root, cwd);
		if (stat(hp, &st)) {  // renamed (the host knows where to) or removed
			char now[1200];
			const char *g = !lx_vview() && getcwd(now, sizeof now) ? lx_guest_of_host(now) : NULL;
			if (!g) return -2;
			snprintf(cwdp(), sizeof gcwd_, "%s", g);
		}
		if (jl && !strncmp(cwd, jail, jl) && (cwd[jl] == '/' || !cwd[jl])) cwd = cwd[jl] ? cwd + jl : "/";
		size_t n = strlen(cwd) + 1;
		if (n > A(1)) return -34;
		memcpy((void *)A(0), cwd, n);
		return (long)n;
	}
	case 49: {  // chdir
		struct stat st;
		if ((rc = file_at(-100, S(0), 1, hp, sizeof hp))) return rc;
		if (stat(hp, &st)) return lx_err(errno);
		if (!S_ISDIR(st.st_mode)) return -20;
		long e = lx_may_path(hp, 1);
		if (e) return e;
		if (!lx_vview() && chdir(hp)) return lx_err(errno);  // host cwd is process-wide: not for a vfork child
		const char *g = lx_guest_of_host(hp);
		snprintf(cwdp(), sizeof gcwd_, "%s", g ? g : "/");
		return 0;
	}
	case 51: {  // chroot: root only (sshd's privilege separation, start-stop-daemon --chroot)
		struct stat st;
		if ((rc = path_at(-100, S(0), 1, hp, sizeof hp))) return rc;
		if (stat(hp, &st)) return lx_err(errno);
		if (!S_ISDIR(st.st_mode)) return -20;
		long e = lx_may_path(hp, 1);
		if (e) return e;
		const char *g = lx_guest_of_host(hp);
		if (!g || !lx_capable(CAP_SYS_CHROOT)) return -1;
		lx_fs_set_jail(strcmp(g, "/") ? g : "");
		return 0;
	}
	case 50: {  // fchdir
		char g[1024];
		if (fd_guest_dir(H(0), g, sizeof g)) return -9;
		struct stat st;
		if (!lx_privileged() && !fstat(H(0), &st)) {
			lx_meta_apply(&st, H(0), NULL, 0);
			long e = lx_may(&st, 1);
			if (e) return e;
		}
		if (!lx_vview() && fchdir(H(0))) return lx_err(errno);
		snprintf(cwdp(), sizeof gcwd_, "%s", g);
		return 0;
	}
	case 34: {
		if ((rc = path_at((long)A(0), S(1), 0, hp, sizeof hp))) return rc;
		long e = make_node(hp, (long)(A(2) & 01777), 1, make_dir, NULL);
		if (e) return e;
		const char *g = lx_guest_of_host(hp);
		if (g) {
			long cv = lx_cg_mkdir(g);
			if (cv < 0) { rmdir(hp); return cv; }
		}
		return 0;
	}
	case 35: {
		if (A(2) & ~0x200ull) return -22;
		if (dots(S(1))) return A(2) ? dots(S(1)) == 1 ? -22 : -39 : -21;  // rmdir: EINVAL, ENOTEMPTY; unlink: EISDIR
		if ((rc = path_at((long)A(0), S(1), 0, hp, sizeof hp))) return rc;
		const char *g = lx_guest_of_host(hp);
		long e = lx_may_change(-1, hp);
		if (e || (e = lx_may_delete(hp))) return e;
		if (A(2) & 0x200) {
			if (g) {
				long cv = lx_cg_rmdir(g);
				if (cv != 1) return cv;
				int top = 0;
				lx_mnt_id(g, &top);
				if (top) return -16;
			}
			RET(rmdir(hp));
		}
		if (g) {
			long cv = lx_cg_unlink_check(g);
			if (cv < 0) return cv;
		}
		if (!unlink(hp)) return 0;
		int e2 = errno;
		struct stat st;  // Darwin says EPERM of a directory; musl's remove() goes by Linux's EISDIR
		return lx_err(e2 == EPERM && !lstat(hp, &st) && S_ISDIR(st.st_mode) ? EISDIR : e2);
	}
	case 38: case 276:  // renameat, renameat2 (Linux NOREPLACE 1 / EXCHANGE 2 -> Darwin RENAME_EXCL / RENAME_SWAP)
		if ((rc = path_at((long)A(0), S(1), 0, hp, sizeof hp)) || (rc = path_at((long)A(2), S(3), 0, hp2, sizeof hp2))) return rc;
		if (nr == 276 && ((A(4) & ~3ull) || A(4) == 3)) return -22;
		if (dots(S(1)) || dots(S(3))) return -16;
		{
			struct stat st;  // only a directory can be "name/"
			if (S(3)[strlen(S(3)) - 1] == '/' && !lstat(hp, &st) && !S_ISDIR(st.st_mode)) return -20;
			long e = cross_mount(hp, hp2) ? -18 : lx_may_change(-1, hp);
			if (e || (e = lx_may_change(-1, hp2)) || (e = lx_may_rename(hp, hp2, nr == 276 && A(4) == 2))) return e;
		}
		if (nr == 276 && A(4)) {
			RET(renamex_np(hp, hp2, A(4) == 1 ? RENAME_EXCL : RENAME_SWAP));
		}
		RET(rename(hp, hp2));
	case 36: if (!*S(0)) return -2; if ((rc = path_at((long)A(1), S(2), 0, hp, sizeof hp))) return rc; return make_node(hp, -1, 0, make_link, S(0));
	case 37: {  // linkat(olddir, old, newdir, new, flags): AT_SYMLINK_FOLLOW 0x400, AT_EMPTY_PATH 0x1000
		if (A(4) & ~0x1400ull) return -22;
		if (A(4) & 0x1000 && !*S(1)) {
			if (H(0) < 0) return -9;
			if (fcntl(H(0), F_GETPATH, hp)) return lx_err(errno);
		} else if ((rc = file_at((long)A(0), S(1), (A(4) & 0x400) != 0, hp, sizeof hp))) return rc;
		if ((rc = path_at((long)A(2), S(3), 0, hp2, sizeof hp2))) return rc;
		long e = cross_mount(hp, hp2) ? -18 : lx_may_change(-1, hp2);
		if (e || (e = lx_may_link(hp)) || (e = lx_may_create(hp2))) return e;
		// not link(): that follows a symlink, and by the host's root
		if (!linkat(AT_FDCWD, hp, AT_FDCWD, hp2, 0)) return 0;
		int e2 = errno;
		struct stat st;
		char to[1024];
		ssize_t k = (e2 == EPERM || e2 == ENOTSUP) && !lstat(hp, &st) && S_ISLNK(st.st_mode) ? readlink(hp, to, sizeof to - 1) : -1;
		if (k < 0) return lx_err(e2);
		to[k] = 0;  // a file system without hard links to symlinks: another one like it
		RET(symlink(to, hp2));
	}
	case 53:
		if (pty_path(S(1)) >= 0) return lx_pty_chmod(pty_path(S(1)), (mode_t)A(2));
		if (pty_path(S(1)) != -1) return 0;  // ptmx
		if ((rc = file_at((long)A(0), S(1), 1, hp, sizeof hp))) return rc;
		return lx_chmod(-1, hp, (mode_t)A(2));
	case 452: {  // fchmodat2: AT_SYMLINK_NOFOLLOW (symlinks have no mode on Linux: EOPNOTSUPP), AT_EMPTY_PATH
		if (A(3) & ~0x1100ull) return -22;
		if ((A(3) & 0x1000) && !*S(1)) return lx_fd_tty((int)A(0)) ? 0 : lx_chmod(H(0), NULL, (mode_t)A(2));
		if (pty_path(S(1)) >= 0) return lx_pty_chmod(pty_path(S(1)), (mode_t)A(2));
		if (pty_path(S(1)) != -1) return 0;
		if ((rc = file_at((long)A(0), S(1), !(A(3) & 0x100), hp, sizeof hp))) return rc;
		struct stat st;
		if ((A(3) & 0x100) && !lstat(hp, &st) && S_ISLNK(st.st_mode)) return -95;
		return lx_chmod(-1, hp, (mode_t)A(2));
	}
	case 52: if (fd_pts((int)A(0)) >= 0) return lx_pty_chmod(fd_pts((int)A(0)), (mode_t)A(1));
		if (lx_fd_tty((int)A(0))) return 0;
		return lx_fd_is_path(H(0)) ? -9 : lx_chmod(H(0), NULL, (mode_t)A(1));
	case 54:  // fchownat
		if (A(4) & ~0x1100ull) return -22;
		if ((A(4) & 0x1000) && !*S(1)) return lx_fd_tty((int)A(0)) ? 0 : lx_chown(H(0), NULL, 0, (uint32_t)A(2), (uint32_t)A(3));
		if (pty_path(S(1)) >= 0) return lx_pty_chown(pty_path(S(1)), (uint32_t)A(2), (uint32_t)A(3));
		if (pty_path(S(1)) != -1) return 0;
		if ((rc = file_at((long)A(0), S(1), !(A(4) & 0x100), hp, sizeof hp))) return rc;
		return lx_chown(-1, hp, (A(4) & 0x100) != 0, (uint32_t)A(2), (uint32_t)A(3));
	case 55: if (fd_pts((int)A(0)) >= 0) return lx_pty_chown(fd_pts((int)A(0)), (uint32_t)A(1), (uint32_t)A(2));
		if (lx_fd_tty((int)A(0))) return 0;
		return lx_fd_is_path(H(0)) ? -9 : lx_chown(H(0), NULL, 0, (uint32_t)A(1), (uint32_t)A(2));
	case 33: {  // mknodat: FIFOs and regular files; device nodes need privileges we don't emulate (EPERM, as in a container)
		mode_t mode = (mode_t)A(2);
		if ((rc = path_at((long)A(0), S(1), 0, hp, sizeof hp))) return rc;
		if (S_ISFIFO(mode)) return make_node(hp, mode & 07777, 0, make_fifo, NULL);
		if (S_ISREG(mode) || !(mode & S_IFMT)) return make_node(hp, mode & 07777, 0, make_file, NULL);
		if (S_ISSOCK(mode)) return make_node(hp, mode & 07777, 0, make_sock, NULL);
		return S_ISCHR(mode) || S_ISBLK(mode) || S_ISDIR(mode) ? -1 : -22;
	}
	case 88: {  // utimensat; Linux UTIME_NOW/OMIT ((1<<30)-1/-2) -> Darwin's; NULL path = the fd itself (futimens)
		struct timespec ts[2], *tp = NULL;
		if (A(3) & ~0x1100ull) return -22;
		if (A(2)) {
			memcpy(ts, (const void *)A(2), sizeof ts);
			for (int i = 0; i < 2; i++)
				if (ts[i].tv_nsec == (1 << 30) - 1) ts[i].tv_nsec = UTIME_NOW;
				else if (ts[i].tv_nsec == (1 << 30) - 2) ts[i].tv_nsec = UTIME_OMIT;
				else if (ts[i].tv_nsec < 0 || ts[i].tv_nsec >= 1000000000) return -22;
			if (ts[0].tv_nsec == UTIME_OMIT && ts[1].tv_nsec == UTIME_OMIT) return 0;
			tp = ts;
		}
		struct stat st;
		if (!A(1) || ((A(3) & 0x1000) && !*S(1))) {  // AT_EMPTY_PATH
			if (lx_fd_tty((int)A(0))) return 0;
			long ro = lx_may_change(H(0), NULL);
			if (ro) return ro;
			if (!lx_privileged() && !fstat(H(0), &st)) {
				lx_meta_apply(&st, H(0), NULL, 0);
				long e = lx_may_utime(&st, tp);
				if (e) return e;
			}
			RET(futimens(H(0), tp));
		}
		if (pty_path(S(1)) != -1) return 0;
		if ((rc = file_at((long)A(0), S(1), !(A(3) & 0x100), hp, sizeof hp))) return rc;
		if (lx_may_change(-1, hp) && !lstat(hp, &st)) return -30;
		if (!lx_privileged() && !((A(3) & 0x100) ? lstat(hp, &st) : stat(hp, &st))) {
			lx_meta_apply(&st, -1, hp, (A(3) & 0x100) != 0);
			long e = lx_may_utime(&st, tp);
			if (e) return e;
		}
		RET(utimensat(AT_FDCWD, hp, tp, (A(3) & 0x100) ? AT_SYMLINK_NOFOLLOW : 0));
	}
	case 46: {
		long e = lx_size_check(H(0), (int64_t)A(1));
		if (e) return e;
		RET(ftruncate(H(0), (off_t)A(1)));
	}
	case 82: case 83: {  // fsync, fdatasync; no pipes or sockets (Darwin: ENOTSUP), no /dev/null (Darwin: 0)
		struct stat st;
		int h = H(0);
		if (!fsync(h)) return !fstat(h, &st) && (S_ISCHR(st.st_mode) || S_ISFIFO(st.st_mode)) ? -22 : 0;
		return errno == ENOTSUP ? -22 : lx_err(errno);
	}
	case 81: sync(); return 0;
	case 166: return (long)umask((mode_t)A(0));
	case 23: return lx_fd_dup((int)A(0), 0, -1, 0);
	case 24:  // dup3
		if (A(0) == A(1) || A(2) & ~02000000ull) return -22;
		if ((long)A(1) < 0 || A(1) >= LX_MAXFD || A(1) >= lx_rlim_cur(7)) return -9;
		return lx_fd_dup((int)A(0), 0, (int)A(1), (A(2) & 02000000) != 0);
	case 59: {  // pipe2
		int p[2], g[2];
		if (A(1) & ~02204000ull) return -22;  // O_CLOEXEC, O_NONBLOCK; O_DIRECT (packets) shortcut: accepted, a stream
		if (pipe(p)) return lx_err(errno);
		if (A(1) & 04000) { fcntl(p[0], F_SETFL, O_NONBLOCK); fcntl(p[1], F_SETFL, O_NONBLOCK); }
		int cx = (A(1) & 02000000) != 0;
		long g0 = lx_fd_install(p[0], 0, -1, cx, 0);
		if (g0 < 0) { close(p[1]); return g0; }
		long g1 = lx_fd_install(p[1], 0, -1, cx, 0);
		if (g1 < 0) { lx_fd_close((int)g0); return g1; }
		g[0] = (int)g0; g[1] = (int)g1;
		if (!lx_copy((void *)A(0), g, sizeof g)) return 0;
		lx_fd_close(g[0]), lx_fd_close(g[1]);
		return -14;
	}
	case 25: {  // fcntl
		int g = (int)A(0), fd = H(0);
		if (fd < 0) return -9;
		switch ((int)A(1)) {
		case 0: case 1030:  // F_DUPFD, F_DUPFD_CLOEXEC
			if ((long)A(2) < 0 || A(2) >= LX_MAXFD || A(2) >= lx_rlim_cur(7)) return -22;
			return lx_fd_dup(g, (int)A(2), -1, A(1) == 1030);
		case 1: return lx_files[g].cloexec;
		case 2: lx_files[g].cloexec = A(2) & 1; return 0;
		case 8: case 9: case 10: case 11: case 15: case 16: return lx_aio_fcntl(g, (int)A(1), A(2));  // SIGIO
		case 1033: {  // F_ADD_SEALS
			int s = lx_seals(fd);
			struct stat st;
			if (s < 0 || A(2) & ~0x3full) return -22;
			if ((fcntl(fd, F_GETFL) & O_ACCMODE) == O_RDONLY || s & 1 /* F_SEAL_SEAL */) return -1;
			// shortcut: only this process's mappings are seen, Linux refuses for anyone's
			if (A(2) & 8 && !(s & 8) && (fstat(fd, &st) || lx_vm_shared_writable((uint64_t)st.st_dev, st.st_ino))) return -16;
			uint32_t v = (uint32_t)s | (uint32_t)A(2);
			return fsetxattr(fd, LX_SEALS, &v, sizeof v, 0, 0) ? lx_err(errno) : 0;
		}
		case 1034: { int s = lx_seals(fd); return s < 0 ? -22 : s; }  // F_GET_SEALS
		case 1031: case 1032: {  // F_SETPIPE_SZ, F_GETPIPE_SZ. Darwin's pipes grow to 64 KiB and no further
			struct stat st;
			if (fstat(fd, &st) || !S_ISFIFO(st.st_mode)) return -9;
			if (A(1) == 1032) return lx_files[g].pipesz ? lx_files[g].pipesz : 65536;
			if (A(2) > 65536) return A(2) > 1u << 31 ? -22 : -1;
			int n = 16384;  // the page, rounded up to a power of two
			while (n < (int)A(2)) n *= 2;
			return lx_files[g].pipesz = n;  // shortcut: told, not set, and the other end does not hear of it
		}
		case 3: {  // F_GETFL -> Linux flags
			int f = fcntl(fd, F_GETFL);
			if (f < 0) return lx_err(errno);
			if (f & O_EVTONLY) return L_O_PATH;
			long l = f & 3;
			if (f & O_APPEND) l |= 02000;
			if (f & O_NONBLOCK) l |= 04000;
			if (lx_aio_on(g)) l |= 020000;  // O_ASYNC
			if (lx_fd_tty(g) == LX_DEV_PIDFD_NB) l |= 04000;
			return l;
		}
		case 4:
			if (fcntl(fd, F_SETFL, lx_open_flags((long)A(2)) & (O_APPEND | O_NONBLOCK))) return lx_err(errno);
			lx_aio_set(g, !!(A(2) & 020000));  // a file that cannot signal just drops O_ASYNC
			return 0;
		case 5: case 6: case 7: case 36: case 37: case 38: return lx_fcntl_lock(fd, (int)A(1), (void *)A(2));
		default: return -22;
		}
	}
	case 29: {  // ioctl
		int fd = H(0);
		if (fd < 0) return -9;
		switch ((uint32_t)A(1)) {
		case 0x5452: return A(2) ? lx_aio_set((int)A(0), *(int *)A(2) != 0) : -14;  // FIOASYNC
		case 0x8901: case 0x8902: return A(2) ? lx_aio_fcntl((int)A(0), 8, (uint64_t)*(int *)A(2)) : -14;  // FIOSETOWN, SIOCSPGRP
		case 0x8903: case 0x8904:  // FIOGETOWN, SIOCGPGRP
			if (!A(2)) return -14;
			*(int *)A(2) = (int)lx_aio_fcntl((int)A(0), 9, 0);
			return 0;
		}
		int ty = lx_fd_tty((int)A(0));
		unsigned long req = (uint32_t)A(1);  // Linux: unsigned int cmd (musl passes an int: _IOR values sign-extend)
		if (ty == LX_DEV_DRM) return lx_drm_ioctl(fd, req, (void *)A(2));
		if ((req & 0xff00) == 0x8900 && (ty == 0 || ty == LX_DEV_DGRAM || ty == LX_DEV_SEQPACKET || ty == LX_DEV_NETLINK || ty == LX_DEV_NLROUTE || ty == LX_DEV_NLMON))
			return lx_if_ioctl(fd, req, (void *)A(2));  // SIOC*IF*: any socket
		if ((ty == LX_DEV_SEQPACKET || ty == LX_DEV_DGRAM) && req == 0x541b) { *(int *)A(2) = lx_msg_next(fd, ty); return 0; }  // FIONREAD
		if (LX_IS_SND(ty) && req != 0x5421) return lx_snd_ioctl(fd, ty, req, (void *)A(2));
		if (ty >= LX_DEV_INPUT) {
			if (req == 0x5421) {  // FIONBIO
				int fl = fcntl(fd, F_GETFL);
				RET(fcntl(fd, F_SETFL, *(int *)A(2) ? fl | O_NONBLOCK : fl & ~O_NONBLOCK));
			}
			if (req == 0x541b && ty == LX_DEV_INOTIFY) { int n = 0; if (ioctl(fd, FIONREAD, &n)) return lx_err(errno); *(int *)A(2) = n; return 0; }
			return ty < LX_DEV_TIMERFD ? lx_input_ioctl(ty - LX_DEV_INPUT, req, (void *)A(2)) : -25;
		}
		if (ty > 0 && req == 0x540e) {  // TIOCSCTTY: remember it for /dev/tty opens in this process
			long v = lx_tty_ioctl(ty - 1, 0, fd, req, (void *)A(2));
			if (!v) ctty = ty;
			return v;
		}
		if (ty) return lx_tty_ioctl(ty > 0 ? ty - 1 : -ty - 1, ty < 0, fd, req, (void *)A(2));
		switch (req) {
		case 0x5413: { struct winsize w; RET(ioctl(fd, TIOCGWINSZ, &w) ? -1 : (memcpy((void *)A(2), &w, 8), 0)); }
		case 0x5421: {  // FIONBIO
			int fl = fcntl(fd, F_GETFL);
			RET(fcntl(fd, F_SETFL, *(int *)A(2) ? fl | O_NONBLOCK : fl & ~O_NONBLOCK));
		}
		case 0x541b: { int n = 0; if (ioctl(fd, FIONREAD, &n)) return lx_err(errno); *(int *)A(2) = n; return 0; }  // FIONREAD
		case 0x5401:  // TCGETS: only "is a tty" matters for now
			if (!isatty(fd)) return -25;
			memset((void *)A(2), 0, 60);
			return 0;
		default: return -25;  // ENOTTY
		}
	}
	}
	*handled = 0;
	return 0;
}
