// File ownership and permissions as Linux. The host would let the app's user do anything to every file, so what a
// guest may do is decided here: DAC with fsuid/fsgid and supplementary groups, the owners of new files, chmod,
// chown and timestamp rules, set-id bits. Owners and the bits the host cannot hold are records (meta.h).
// Root (fsuid 0) is let through before anything is looked up, so checks cost other users only.
// shortcut: checked, then done by path: a guest racing itself can slip between (the guest is no security boundary)
#include "lxk.h"
#include "meta.h"
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdatomic.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static __thread int real_ids;  // access(): asked with the real ids
static __thread int off;       // lxk's own lookups (restoring a fork child's cwd)
void lx_perm_real_ids(int on) { real_ids = on; }
void lx_perm_off(int on) { off = on; }
static uint32_t fsuid(void) { return lx_cred.u[real_ids ? 0 : 3]; }
static uint32_t fsgid(void) { return lx_cred.g[real_ids ? 0 : 3]; }
int lx_privileged(void) { return off || (real_ids ? !lx_cred.u[0] : lx_capable(CAP_DAC_OVERRIDE)); }

static int in_group(uint32_t gid) {
	if (gid == fsgid()) return 1;
	for (int i = 0; i < lx_cred.ngroups; i++) if (lx_cred.groups[i] == gid) return 1;
	return 0;
}

// ---- records ----
// Darwin keeps no xattrs on sockets and FIFOs (EPERM): their records are symlinks in the cache, by inode.
// shortcut: never removed (inodes are not reused, so a stale one is only a few bytes)
static int special(const struct stat *st) { return S_ISFIFO(st->st_mode) || S_ISSOCK(st->st_mode); }
static void side_path(const struct stat *st, char *out, size_t cap) {
	snprintf(out, cap, "%s/own/%llx.%llx", lxk_cfg->cache, (unsigned long long)st->st_dev, (unsigned long long)st->st_ino);
}

// A pipe or socket that is no file (Darwin: st_dev 0) has no record; chmod and chown of one change nothing
static int nameless(const struct stat *st) { return special(st) && !st->st_dev; }

// A record kept as a symlink "uid.gid.extra" in the cache
static int side_read(const char *p, struct lx_meta *m) {
	char v[64] = {0};
	*m = (struct lx_meta){0, 0, 0};
	return readlink(p, v, sizeof v - 1) > 0 && sscanf(v, "%u.%u.%u", &m->uid, &m->gid, &m->extra) == 3;
}

static int side_write(const char *p, const struct lx_meta *m) {
	char tmp[1300], v[64];
	if (!m->uid && !m->gid && !m->extra) return unlink(p) && errno != ENOENT ? -1 : 0;
	snprintf(tmp, sizeof tmp, "%s/own", lxk_cfg->cache);
	mkdir(tmp, 0755);
	snprintf(v, sizeof v, "%u.%u.%u", m->uid, m->gid, m->extra);
	snprintf(tmp, sizeof tmp, "%s.%d.tmp", p, getpid());
	unlink(tmp);
	return symlink(v, tmp) || rename(tmp, p) ? -1 : 0;
}

static int rec_get(int fd, const char *hp, int nofollow, const struct stat *st, struct lx_meta *m) {
	if (!special(st)) return lx_meta_read(fd, hp, nofollow, m);
	*m = (struct lx_meta){0, 0, 0};
	if (nameless(st)) return 0;
	char p[1200];
	side_path(st, p, sizeof p);
	return side_read(p, m);
}

static int rec_set(int fd, const char *hp, int nofollow, const struct stat *st, const struct lx_meta *m) {
	if (!special(st)) return lx_meta_write(fd, hp, nofollow, m);
	char p[1200];
	side_path(st, p, sizeof p);
	return side_write(p, m);
}

// Host stat -> what the guest sees. none: the file has no xattr (lx_stat_x), so no record either
void lx_meta_apply(struct stat *st, int fd, const char *hp, int nofollow) { lx_meta_apply_x(st, fd, hp, nofollow, 0); }
void lx_meta_apply_x(struct stat *st, int fd, const char *hp, int nofollow, int none) {
	if (S_ISCHR(st->st_mode)) {  // host_dev passthrough: Linux's numbers (elogind and udisks check /dev/null's)
		int mj = major(st->st_rdev), mn = minor(st->st_rdev);
		st->st_rdev = makedev(1, mj == 3 ? (mn == 2 ? 3 : 5) : mn ? 9 : 8);  // Darwin: null 3:2, zero 3:3, random M:0, urandom M:1
		st->st_mode = S_IFCHR | 0666;
		st->st_uid = st->st_gid = 0;
		return;
	}
	struct lx_meta m = {0, 0, 0};
	if (!none) rec_get(fd, hp, nofollow, st, &m);
	st->st_uid = m.uid; st->st_gid = m.gid;
	st->st_mode = (st->st_mode & S_IFMT) | lx_meta_perm(st->st_mode, &m, S_ISDIR(st->st_mode));
}

static int guest_stat(const char *hp, int nofollow, struct stat *st) {
	int x = lx_stat_x(-1, hp, st);
	if (x < 0 && (errno == ENOENT || errno == ENOTDIR)) return -1;
	if (x < 0 || (!nofollow && S_ISLNK(st->st_mode))) {
		x = 0;
		if (nofollow ? lstat(hp, st) : stat(hp, st)) return -1;
	}
	lx_meta_apply_x(st, -1, hp, nofollow, x);
	return 0;
}

// execve: the Linux owner and set-id bits of the image (lx_cred_exec). As Linux, setgid counts only with group x.
void lx_fs_owner(const char *hp, uint32_t *uid, uint32_t *gid, uint32_t *setid) {
	struct lx_meta m;
	struct stat st;
	lx_meta_read(-1, hp, 0, &m);
	*uid = m.uid; *gid = m.gid;
	*setid = m.extra & 06000;
	if (*setid & 02000 && (stat(hp, &st) || !(st.st_mode & 010))) *setid &= ~02000u;
}

// ---- checks ----
// want: 4 read, 2 write, 1 execute / search. st: as the guest sees it
long lx_may(const struct stat *st, int want) {
	if (off) return 0;
	if (lx_privileged()) return want & 1 && !S_ISDIR(st->st_mode) && !(st->st_mode & 0111) ? -13 : 0;
	int bits = fsuid() == st->st_uid ? st->st_mode >> 6 : in_group(st->st_gid) ? st->st_mode >> 3 : st->st_mode;
	return want & ~bits & 7 ? -13 : 0;
}

// Of host path hp (symlinks followed). A missing file passes: the host call reports it.
long lx_may_path(const char *hp, int want) {
	struct stat st;
	return lx_privileged() || guest_stat(hp, 0, &st) ? 0 : lx_may(&st, want);
}

// A directory a path goes through (anything else is the host's ENOTDIR or ENOENT)
long lx_may_search(const char *hp) {
	struct stat st;
	return lx_privileged() || guest_stat(hp, 0, &st) || !S_ISDIR(st.st_mode) ? 0 : lx_may(&st, 1);
}

// The directories that a path goes through: may the guest search all of them, from the first `from` bytes of host path
// hp on? (hp has no symlinks.) Asked at every path of a normal user, so a yes is remembered until a process changes a
// directory's owner, mode or name (lx_dirs_changed), or this one its ids.
#define NWALK 128
static struct { uint64_t gen; uint32_t uid, gid, from, len; char path[232]; } walks[NWALK];
static pthread_mutex_t wl = PTHREAD_MUTEX_INITIALIZER;
void lx_walks_forget(void) { pthread_mutex_lock(&wl); memset(walks, 0, sizeof walks); pthread_mutex_unlock(&wl); }  // the groups changed, or the guest

long lx_may_walk(char *hp, size_t from) {
	char *end = strrchr(hp, '/');
	size_t len = (size_t)(end - hp);
	if (len < from || !end[1]) return 0;  // nothing is looked up
	uint64_t gen = lx_dirs_gen(), h = from;
	int keep = gen && !off && len < sizeof walks->path;
	for (size_t i = 0; keep && i < len; i += 8) {
		uint64_t w = 0;
		memcpy(&w, hp + i, len - i < 8 ? len - i : 8);
		h = (h ^ w) * 0x9e3779b97f4a7c15ull, h ^= h >> 29;
	}
	__typeof__(walks[0]) *w = &walks[h % NWALK];
	uint32_t u = fsuid(), g = fsgid();
	if (keep) {
		pthread_mutex_lock(&wl);
		int hit = w->gen == gen && w->uid == u && w->gid == g && w->from == from && w->len == len && !memcmp(w->path, hp, len);
		pthread_mutex_unlock(&wl);
		if (hit) return 0;
	}
	for (char *s = hp + from; s <= end && (s = strchr(s, '/')); s++) {
		*s = 0;
		long e = lx_may_search(hp);
		*s = '/';
		if (e) return e;
	}
	if (keep) {
		pthread_mutex_lock(&wl);
		w->gen = gen, w->uid = u, w->gid = g, w->from = (uint32_t)from, w->len = (uint32_t)len;
		memcpy(w->path, hp, len);
		pthread_mutex_unlock(&wl);
	}
	return 0;
}

static void parent_of(const char *hp, char *out, size_t cap) {
	snprintf(out, cap, "%s", hp);
	char *s = strrchr(out, '/');
	if (s && s != out) *s = 0;
}

static int parent_stat(const char *hp, struct stat *st) {
	char p[1200];
	parent_of(hp, p, sizeof p);
	return guest_stat(p, 0, st) || !S_ISDIR(st->st_mode) ? -1 : 0;
}

// Making a name at hp: write and search on the directory (an existing one is the host's EEXIST)
long lx_may_create(const char *hp) {
	struct stat st, d;
	if (lx_privileged() || !lstat(hp, &st) || parent_stat(hp, &d)) return 0;
	return lx_may(&d, 3);
}

// Removing the name hp: the same, and in a sticky directory the file or the directory must be the caller's
long lx_may_delete(const char *hp) {
	struct stat st, d;
	if (lx_privileged() || guest_stat(hp, 1, &st) || parent_stat(hp, &d)) return 0;
	long e = lx_may(&d, 3);
	if (e) return e;
	return d.st_mode & 01000 && st.st_uid != fsuid() && d.st_uid != fsuid() ? -1 : 0;
}

long lx_may_rename(const char *from, const char *to, int exchange) {
	if (lx_privileged()) return 0;
	struct stat a, b;
	long e = lx_may_delete(from);
	if (e) return e;
	int have = !lstat(to, &b);
	if ((e = have ? lx_may_delete(to) : lx_may_create(to))) return e;
	// a directory that changes parents has its ".." rewritten: write access to it too
	char p[1200], q[1200];
	parent_of(from, p, sizeof p);
	parent_of(to, q, sizeof q);
	if (!strcmp(p, q) || lstat(from, &a)) return 0;
	if (S_ISDIR(a.st_mode) && (e = lx_may_path(from, 2))) return e;
	return exchange && have && S_ISDIR(b.st_mode) ? lx_may_path(to, 2) : 0;
}

long lx_may_change(int fd, const char *hp) {
	char p[1200];
	if (!atomic_load_explicit(&lx_ro_mounts, memory_order_relaxed) || off) return 0;
	if (fd >= 0) { if (fcntl(fd, F_GETPATH, p) < 0) return 0; hp = p; }
	const char *g = lx_guest_of_host(hp);
	return g && lx_mnt_readonly(g) ? -30 : 0;
}

// link(): fs.protected_hardlinks, which Alpine sets. Another user's file only if it is a plain one the caller could
// read and write anyway.
long lx_may_link(const char *hp) {
	struct stat st;
	if (lx_privileged() || guest_stat(hp, 1, &st) || st.st_uid == fsuid()) return 0;
	return !S_ISREG(st.st_mode) || st.st_mode & 04000 || (st.st_mode & 02010) == 02010 || lx_may(&st, 6) ? -1 : 0;
}

// utimensat: "now" for the owner or anyone who may write, other times for the owner only. tp: Darwin's
long lx_may_utime(const struct stat *st, const struct timespec *tp) {
	if (lx_privileged() || st->st_uid == fsuid()) return 0;
	if (tp && tp[0].tv_nsec == UTIME_OMIT && tp[1].tv_nsec == UTIME_OMIT) return 0;
	if (tp && (tp[0].tv_nsec != UTIME_NOW || tp[1].tv_nsec != UTIME_NOW)) return -1;
	return lx_may(st, 2);
}

// ---- changing ----
long lx_chmod(int fd, const char *hp, mode_t mode) {
	struct stat st;
	if (fd >= 0 ? fstat(fd, &st) : stat(hp, &st)) return lx_err(errno);
	if (nameless(&st)) return 0;
	long ro = lx_may_change(fd, hp);
	if (ro) return ro;
	int isdir = S_ISDIR(st.st_mode);
	struct lx_meta m;
	int had = rec_get(fd, hp, 0, &st, &m);
	if (!lx_privileged()) {
		if (m.uid != fsuid()) return -1;
		if (!in_group(m.gid)) mode &= ~(mode_t)02000;
	}
	if (fd >= 0 ? fchmod(fd, lx_host_mode(mode, isdir)) : chmod(hp, lx_host_mode(mode, isdir))) return lx_err(errno);
	lx_meta_mode(&m, mode & 07777, isdir);
	if (!had && !m.extra) return 0;
	return rec_set(fd, hp, 0, &st, &m) ? lx_err(errno) : 0;
}

long lx_chown(int fd, const char *hp, int nofollow, uint32_t uid, uint32_t gid) {
	struct stat st;
	if (fd >= 0 ? fstat(fd, &st) : nofollow ? lstat(hp, &st) : stat(hp, &st)) return lx_err(errno);
	if (nameless(&st)) return 0;
	long ro = lx_may_change(fd, hp);
	if (ro) return ro;
	struct lx_meta m;
	rec_get(fd, hp, nofollow, &st, &m);
	uint32_t none = 0xffffffffu;
	if (!lx_privileged()) {
		int own = m.uid == fsuid();
		if (uid != none && (!own || uid != m.uid)) return -1;
		if (gid != none && (!own || (gid != m.gid && !in_group(gid)))) return -1;
		if (!own) return 0;  // chown(f, -1, -1)
	}
	mode_t mode = lx_meta_perm(st.st_mode, &m, S_ISDIR(st.st_mode));
	if (!S_ISDIR(st.st_mode)) {  // set-id bits go, root's chown too (setgid without group x is no set-id bit)
		if (mode & 010 || (!lx_privileged() && !in_group(m.gid))) m.extra &= ~02000u;
		m.extra &= ~04000u;
	}
	if (uid != none) m.uid = uid;
	if (gid != none) m.gid = gid;
	// shortcut: symlink owners are not kept where the host refuses link xattrs [VERIFY iOS]
	if (rec_set(fd, hp, nofollow, &st, &m)) return errno == EPERM && S_ISLNK(st.st_mode) ? 0 : lx_err(errno);
	return 0;
}

// A write by anyone but root takes the set-id bits
void lx_drop_setid(int fd, const char *hp) {
	struct stat st;
	struct lx_meta m;
	if ((fd >= 0 ? fstat(fd, &st) : stat(hp, &st)) || !S_ISREG(st.st_mode) || !lx_meta_read(fd, hp, 0, &m)) return;
	uint32_t drop = m.extra & (st.st_mode & 010 ? 06000 : 04000);
	if (!drop) return;
	m.extra &= ~drop;
	lx_meta_write(fd, hp, 0, &m);
}

// The syscalls that change a file's content through a descriptor (lxk.c, for fsuid != 0 only)
void lx_perm_write(long nr, const uint64_t *a) {
	int g;
	switch (nr) {
	case 46: case 47: case 64: case 66: case 68: case 70: case 71: case 287: g = (int)a[0]; break;
	case 76: case 285: g = (int)a[2]; break;  // splice, copy_file_range: the output
	default: return;
	}
	int h = lx_fd_host(g);
	// shortcut: looked at on the first write through each descriptor; a chmod u+s after it is not undone
	if (h < 0 || lx_files[g].wrote) return;
	lx_files[g].wrote = 1;
	lx_drop_setid(h, NULL);
}

// ---- new files ----
// The record a file made at hp starts with: the caller's fsuid and fsgid, the group of a setgid directory. Returns 0
// if that is the default (root, root in a plain directory): nothing to store. One getxattr.
int lx_new_owner(const char *hp, struct lx_newown *n) {
	char p[1200];
	struct lx_meta d;
	parent_of(hp, p, sizeof p);
	lx_meta_read(-1, p, 0, &d);
	n->sgid = (d.extra & 02000) != 0;
	n->uid = fsuid();
	n->gid = n->sgid ? d.gid : fsgid();
	return n->uid || n->gid || n->sgid;
}

// After making fd (or hp) with host mode `mode | owner access`: the record, for a guest mode of `mode` less the umask
// (which the host applied). Symlinks, sockets: mode -1.
void lx_new_record(int fd, const char *hp, long mode, const struct lx_newown *n) {
	struct stat st;
	if (fd >= 0 ? fstat(fd, &st) : lstat(hp, &st)) return;
	int isdir = S_ISDIR(st.st_mode);
	struct lx_meta m = {n->uid, n->gid, 0};
	if (mode >= 0 && !S_ISLNK(st.st_mode)) {
		mode_t guest = (st.st_mode & mode & 0777) | (mode & 07000);
		if (isdir) guest = (guest & ~(mode_t)06000) | (n->sgid ? 02000 : 0);
		mode_t host = lx_host_mode(st.st_mode & 07777, isdir);
		if (host != (st.st_mode & 07777)) { if (fd >= 0) fchmod(fd, host); else chmod(hp, host); }
		lx_meta_mode(&m, guest, isdir);
	}
	if (!m.uid && !m.gid && !m.extra) return;
	if (rec_set(fd, hp, 1, &st, &m)) LOG("[lxk] owner of a new file: %s", strerror(errno));
}

// ---- ptys ----
// A slave (/dev/pts/n) has no file, and every process must see who it belongs to (login and sshd chown it):
// the record {uid, gid, mode} in the cache, made when the pair is opened.
static void pty_rec(int n, struct lx_meta *m) {
	char p[1200];
	snprintf(p, sizeof p, "%s/own/pts.%d", lxk_cfg->cache, n);
	if (!side_read(p, m)) *m = (struct lx_meta){0, 5, 0620};  // root:tty
}
static long pty_put(int n, const struct lx_meta *m) {
	char p[1200];
	snprintf(p, sizeof p, "%s/own/pts.%d", lxk_cfg->cache, n);
	return side_write(p, m) ? lx_err(errno) : 0;
}

void lx_pty_new(int n) { pty_put(n, &(struct lx_meta){fsuid(), 5, 0620}); }  // devpts: gid=5,mode=620

void lx_pty_stat(int n, struct stat *st) {
	struct lx_meta m;
	pty_rec(n, &m);
	st->st_uid = m.uid; st->st_gid = m.gid;
	st->st_mode = S_IFCHR | (m.extra & 07777);
}

long lx_pty_chown(int n, uint32_t uid, uint32_t gid) {
	struct lx_meta m;
	pty_rec(n, &m);
	uint32_t none = 0xffffffffu;
	if (!lx_privileged() && ((uid != none && (m.uid != fsuid() || uid != m.uid)) ||
	                         (gid != none && (m.uid != fsuid() || (gid != m.gid && !in_group(gid)))))) return -1;
	if (uid != none) m.uid = uid;
	if (gid != none) m.gid = gid;
	return pty_put(n, &m);
}

long lx_pty_chmod(int n, mode_t mode) {
	struct lx_meta m;
	pty_rec(n, &m);
	if (!lx_privileged() && m.uid != fsuid()) return -1;
	m.extra = mode & 07777;
	return pty_put(n, &m);
}
