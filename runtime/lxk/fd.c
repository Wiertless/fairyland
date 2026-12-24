// Guest fd table: guest fd -> host fd. Guest fds are their own namespace, so lxk's and the app's host fds never
// show up in the guest, the guest's 0-2 can be anything (the lxk tty), and fork can hand exactly the guest's fds
// to the child. dup shares the open file description (host dup), as on Linux.
#include "lxk.h"
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdatomic.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <unistd.h>

static struct lx_file files_[LX_MAXFD];  // the process's table
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;

struct lx_vview *lx_vview(void) { struct lx_thread *t = lx_self(); return t ? t->vfork : NULL; }
struct lx_file *lx_ftab(void) { struct lx_vview *v = lx_vview(); return v ? v->files : files_; }

static _Atomic uint32_t next_ofd;

void lx_fd_init(const int stdio[3], int tty_mask) {
	static int raised;
	struct rlimit rl;  // the host's 256 would be the guest's limit; more than its table for lxk's own and a vfork child's dups
	if (!raised++ && !getrlimit(RLIMIT_NOFILE, &rl) && rl.rlim_cur < 4 * LX_MAXFD) {
		rl.rlim_cur = rl.rlim_max < 4 * LX_MAXFD ? rl.rlim_max : 4 * LX_MAXFD;
		setrlimit(RLIMIT_NOFILE, &rl);
	}
	for (int i = 0; i < LX_MAXFD; i++) files_[i] = (struct lx_file){.host = -1};
	for (int i = 0; i < 3; i++) {
		if (stdio[i] < 0) continue;
		int h = fcntl(stdio[i], F_DUPFD_CLOEXEC, 3);
		files_[i] = (struct lx_file){.host = h, .tty = (tty_mask >> i) & 1, .ofd = ++next_ofd};
	}
}

int lx_fd_host(int g) { return g >= 0 && g < LX_MAXFD ? lx_files[g].host : -1; }
int lx_fd_tty(int g) { return g >= 0 && g < LX_MAXFD && lx_files[g].host >= 0 ? lx_files[g].tty : 0; }
int lx_fd_is_tty(int g) { int t = lx_fd_tty(g); return t > 0 && t < LX_DEV_DRM; }

static int ofd_elsewhere(const struct lx_file *f) {
	struct lx_file *t = lx_files;
	for (int i = 0; i < LX_MAXFD; i++) if (&t[i] != f && t[i].host >= 0 && t[i].ofd == f->ofd) return 1;
	return 0;
}

static void release(struct lx_file *f) {  // caller holds lock
	if (f->aio && f >= files_ && f < files_ + LX_MAXFD) lx_aio_closing(f);
	// (shortcut: a file also open in another process, by fork or SCM_RIGHTS, is reported at each one's close; a
	// vfork child's closes are not)
	if (f->reg && f->host >= 0 && !f->tty && !lx_vview() && !ofd_elsewhere(f)) lx_inotify_closed(f->host);
	if (f->dir) closedir(f->dir);  // owns a dup of host
	int pts = f->host >= 0 && f->tty > 1 && f->tty < LX_DEV_DRM ? f->tty : 0;
	if (f->host >= 0 && f->tty >= LX_DEV_MQ && f->tty < LX_DEV_MQ + 6) lx_mq_closed(f->host);
	if (f->host >= 0) { lx_passcred_closed(f->host); lx_epoll_closed(f); close(f->host); }
	*f = (struct lx_file){.host = -1};
	if (!pts) return;
	struct lx_file *t = lx_files;
	for (int i = 0; i < LX_MAXFD; i++) if (t[i].host >= 0 && t[i].tty == pts) return;
	lk_pty_gone();  // the last fd of a pty's slave here: maybe anywhere
}

static int fd_limit(void) {
	uint64_t l = lx_rlim_cur(7);  // RLIMIT_NOFILE
	return l < LX_MAXFD ? (int)l : LX_MAXFD;
}
int lx_fd_room(int n) {
	for (int g = 0, l = fd_limit(); g < l; g++)
		if (lx_files[g].host < 0 && !--n) return 1;
	return 0;
}

// Installs host fd h at the lowest free guest fd >= min (or exactly at `at` if at >= 0, replacing it).
// Takes ownership of h. Returns the guest fd or -errno.
long lx_fd_install(int h, int min, int at, int cloexec, int tty) {
	if (h < 0) return lx_err(errno);
	fcntl(h, F_SETFD, FD_CLOEXEC);  // host-side: never leaks into host children
	pthread_mutex_lock(&lock);
	int g = at;
	// the limit is for new numbers: fds open above a lowered one stay usable, and `at` is checked by dup3
	int lim = at < 0 ? fd_limit() : LX_MAXFD;
	if (at < 0) for (g = min < 0 ? 0 : min; g < lim && lx_files[g].host >= 0; g++) {}
	if (g < 0 || g >= lim) { pthread_mutex_unlock(&lock); close(h); return at < 0 ? -24 : -9; }
	if (lx_files[g].host >= 0) lx_plk_closed(lx_files[g].host);
	release(&lx_files[g]);
	struct stat st;
	int reg = !fstat(h, &st) && S_ISREG(st.st_mode);
	lx_files[g] = (struct lx_file){.host = h, .cloexec = cloexec, .tty = tty, .ofd = ++next_ofd,
	                               .anon = reg && !st.st_nlink, .reg = reg && st.st_nlink};
	pthread_mutex_unlock(&lock);
	return g;
}

long lx_fd_close(int g) {
	pthread_mutex_lock(&lock);
	if (lx_fd_host(g) < 0) { pthread_mutex_unlock(&lock); return -9; }
	lx_plk_closed(lx_files[g].host);
	release(&lx_files[g]);
	pthread_mutex_unlock(&lock);
	return 0;
}

long lx_fd_dup(int g, int min, int at, int cloexec) {
	int h = lx_fd_host(g);
	if (h < 0) return -9;
	if (at == g) return g;
	int aio = lx_files[g].aio, pipesz = lx_files[g].pipesz, reg = lx_files[g].reg, path = lx_files[g].path;
	uint32_t ofd = lx_files[g].ofd;  // the open file's, so the new fd's too
	long n = lx_fd_install(fcntl(h, F_DUPFD_CLOEXEC, 3), min, at, cloexec, lx_files[g].tty);
	if (n >= 0) lx_files[n].aio = aio, lx_files[n].pipesz = pipesz, lx_files[n].ofd = ofd, lx_files[n].reg = reg, lx_files[n].path = path;
	return n;
}

void lx_fd_exec(void) {  // execve: close O_CLOEXEC fds, forget directory streams
	pthread_mutex_lock(&lock);
	for (int i = 0; i < LX_MAXFD; i++) {
		if (lx_files[i].host < 0) continue;
		if (lx_files[i].cloexec) { lx_plk_closed(lx_files[i].host); release(&lx_files[i]); }
		else if (lx_files[i].dir) { closedir(lx_files[i].dir); lx_files[i].dir = NULL; lx_files[i].held = NULL; }
	}
	pthread_mutex_unlock(&lock);
}

// The vfork child works on dups: the parent's other threads keep using (and polling) the parent's entries.
void lx_fd_vfork_copy(struct lx_file *out) {
	pthread_mutex_lock(&lock);
	struct lx_file *f = lx_files;
	for (int i = 0; i < LX_MAXFD; i++)
		out[i] = f[i].host < 0 ? (struct lx_file){.host = -1}
		                       : (struct lx_file){.host = fcntl(f[i].host, F_DUPFD_CLOEXEC, 3), .cloexec = f[i].cloexec, .tty = f[i].tty, .aio = f[i].aio,
		                                     .anon = f[i].anon, .pipesz = f[i].pipesz, .ofd = f[i].ofd};
	pthread_mutex_unlock(&lock);
}

// The host fds as they are now (-1: none), for a fork child. -> 1: they are dups, the caller's to close, because another
// thread may close its own meanwhile
int lx_fd_fork(int out[LX_MAXFD]) {
	int others = !lx_vview() && lx_thread_others();
	pthread_mutex_lock(&lock);
	for (int i = 0; i < LX_MAXFD; i++) out[i] = others && lx_files[i].host >= 0 ? fcntl(lx_files[i].host, F_DUPFD_CLOEXEC, 3) : lx_files[i].host;
	pthread_mutex_unlock(&lock);
	return others;
}

void lx_fd_vfork_drop(struct lx_file *in) {
	pthread_mutex_lock(&lock);
	for (int i = 0; i < LX_MAXFD; i++) if (in[i].host >= 0) release(&in[i]);
	pthread_mutex_unlock(&lock);
}

void lx_fd_fini(void) {
	pthread_mutex_lock(&lock);
	for (int i = 0; i < LX_MAXFD; i++) if (files_[i].host >= 0) release(&files_[i]);
	pthread_mutex_unlock(&lock);
}
