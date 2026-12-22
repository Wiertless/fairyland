// Event fds for event loops (libwayland, glib, libuv): epoll on a kqueue, timerfd, signalfd and inotify on datagram
// socketpairs, memfd as an unlinked file. Per process: none of these survive fork into the child (shortcut: a
// kqueue cannot be passed between processes; timer/signal registrations live in this process's tables).
#include "lxk.h"
#include <dirent.h>
#include <dispatch/dispatch.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/event.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define A(i) (r->x[i])
#define EPOLLIN 0x1
#define EPOLLPRI 0x2
#define EPOLLOUT 0x4
#define EPOLLERR 0x8
#define EPOLLHUP 0x10
#define EPOLLRDHUP 0x2000
#define EPOLLONESHOT (1u << 30)
#define EPOLLET (1u << 31)
struct l_epoll_event { uint32_t events, pad; uint64_t data; };  // arm64: not packed

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;

// ---- epoll ----
// Registrations per epoll instance (kqueue fd): EEXIST/ENOENT, the requested events (results are filtered by
// them), the data, and which filters to remove. EPOLLIN/PRI/RDHUP -> EVFILT_READ, EPOLLOUT -> EVFILT_WRITE.
// Own lock: fd.c calls lx_epoll_closed with its lock held.
#define NREG 4096
static struct reg { int kq, fd; uint32_t events; uint64_t data; } regs[NREG];
static int nregs;
static pthread_mutex_t eplock = PTHREAD_MUTEX_INITIALIZER;
#define RD(e) ((e) & (EPOLLIN | EPOLLPRI | EPOLLRDHUP))

static struct reg *find_reg(int kq, int fd) {  // caller holds eplock
	for (int i = 0; i < nregs; i++) if (regs[i].kq == kq && regs[i].fd == fd) return &regs[i];
	return NULL;
}

// A host fd is being closed (fd.c): kqueue drops its knotes, so drop our entries too (and an epoll fd's own).
// shortcut: Linux keeps a registration until the last dup of the file closes; here closing the registered guest
// fd ends it even if a dup is still open (each guest fd has its own host fd). Upgrade if a loop relies on it.
void lx_epoll_closed(int host) {
	pthread_mutex_lock(&eplock);
	for (int i = 0; i < nregs; i++) if (regs[i].kq == host || regs[i].fd == host) regs[i--] = regs[--nregs];
	pthread_mutex_unlock(&eplock);
}

static long epoll_ctl_(int kq, int op, int fd, const struct l_epoll_event *ev);

// fork: kqueues do not cross processes, so the child rebuilds each epoll set from its guest-numbered entries
// (an entry with fd -1 only marks an epoll fd). Entries whose fd the child lacks are dropped.
int lx_epoll_save(struct lx_epsave *out, int max) {
	int n = 0;
	for (int g = 0; g < LX_MAXFD && n < max; g++) {
		if (lx_fd_tty(g) != LX_DEV_EPOLL) continue;
		int kq = lx_fd_host(g);
		out[n++] = (struct lx_epsave){.ep = g, .fd = -1};
		pthread_mutex_lock(&eplock);
		for (int i = 0; i < nregs && n < max; i++) {
			if (regs[i].kq != kq) continue;
			for (int f = 0; f < LX_MAXFD; f++)
				if (lx_fd_host(f) == regs[i].fd) { out[n++] = (struct lx_epsave){.ep = g, .fd = f, .events = regs[i].events, .data = regs[i].data}; break; }
		}
		pthread_mutex_unlock(&eplock);
	}
	return n;
}

void lx_epoll_restore(const struct lx_epsave *in, int n, const int16_t *fdfl) {
	for (int i = 0; i < n; i++) {
		if (in[i].fd < 0) {
			int kq = kqueue();
			if (kq >= 0) lx_fd_install(kq, 0, in[i].ep, fdfl[in[i].ep] & 1, LX_DEV_EPOLL);
			continue;
		}
		int kq = lx_fd_host(in[i].ep), h = lx_fd_host(in[i].fd);
		struct l_epoll_event ev = {in[i].events, 0, in[i].data};
		if (kq >= 0 && h >= 0) epoll_ctl_(kq, 1, h, &ev);
	}
}

static long epoll_ctl_(int kq, int op, int fd, const struct l_epoll_event *ev) {
	struct stat st;
	if (!fstat(fd, &st) && (S_ISREG(st.st_mode) || S_ISDIR(st.st_mode))) return -1;  // EPERM: not pollable
	uint32_t want = op == 2 ? 0 : ev->events;
	pthread_mutex_lock(&eplock);
	struct reg *g = find_reg(kq, fd);
	long rc = op == 1 ? (g ? -17 : nregs == NREG ? -28 : 0) : g ? 0 : -2;  // EEXIST, ENOSPC, ENOENT
	if (rc) { pthread_mutex_unlock(&eplock); return rc; }
	// MOD drops and re-adds the filters: EV_CLEAR / EV_DISPATCH cannot be changed on an existing knote.
	// shortcut: events without IN/PRI/RDHUP/OUT (only HUP/ERR wanted) add no filter, so they report nothing.
	uint16_t fl = (want & EPOLLET ? EV_CLEAR : 0) | (want & EPOLLONESHOT ? EV_DISPATCH : 0);
	struct kevent ch[4];
	int n = 0;
	if (g && RD(g->events)) EV_SET(&ch[n++], fd, EVFILT_READ, EV_DELETE, 0, 0, NULL);
	if (g && (g->events & EPOLLOUT)) EV_SET(&ch[n++], fd, EVFILT_WRITE, EV_DELETE, 0, 0, NULL);
	if (RD(want)) EV_SET(&ch[n++], fd, EVFILT_READ, EV_ADD | EV_ENABLE | fl, 0, 0, NULL);
	if (want & EPOLLOUT) EV_SET(&ch[n++], fd, EVFILT_WRITE, EV_ADD | EV_ENABLE | fl, 0, 0, NULL);
	for (int i = 0; i < n; i++)  // one at a time: a failed delete must not drop the add
		if (kevent(kq, &ch[i], 1, NULL, 0, NULL) < 0 && !(ch[i].flags & EV_DELETE)) rc = lx_err(errno);
	if (op == 2 || (rc && g)) *g = regs[--nregs];
	else if (!rc) {
		if (!g) g = &regs[nregs++];
		*g = (struct reg){kq, fd, want, ev->data};
	}
	pthread_mutex_unlock(&eplock);
	return rc;
}

// One result per fd per wait: the READ and WRITE filters' events are OR'ed into it (kqueue returns them apart).
static long epoll_wait_(int kq, struct l_epoll_event *out, int max, const struct timespec *ts) {
	if (max <= 0) return -22;
	static const struct timespec zero;
	struct kevent kev[64];
	int m = 0;
	for (int first = 1;; first = 0) {  // after the first batch, poll for the rest without blocking
		int want = max - m < 64 ? max - m : 64;
		int n = kevent(kq, NULL, 0, kev, want, first ? ts : &zero);
		if (n < 0) {
			if (lx_strace) {
				int er = errno;
				struct stat st;
				int fs = fstat(kq, &st);
				LOG("[lxk] epoll: kevent(kq host %d) errno %d; fstat %d mode %o", kq, er, fs, fs ? 0 : (unsigned)st.st_mode);
				errno = er;
			}
			if (!first) break;
			return lx_err(errno);
		}
		pthread_mutex_lock(&eplock);
		for (int i = 0; i < n; i++) {
			int fd = (int)kev[i].ident, eof = (kev[i].flags & EV_EOF) != 0;
			struct reg *g = find_reg(kq, fd);
			if (!g) continue;  // deleted or closed since the event was queued
			struct stat st;
			int sock = eof && !fstat(fd, &st) && S_ISSOCK(st.st_mode);
			uint32_t e;
			// As Linux: a pipe whose writer closed is HUP (+IN while data is left), one whose reader closed is
			// OUT|ERR; a socket whose peer closed is IN|RDHUP|HUP (shortcut: also after a mere shutdown(SHUT_WR),
			// where Linux gives no HUP: kqueue's EV_EOF does not tell the two apart).
			if (kev[i].filter == EVFILT_READ)
				e = (!eof || sock || kev[i].data > 0 ? EPOLLIN : 0) |
				    (eof ? EPOLLHUP | (sock ? EPOLLRDHUP : 0) | (sock && kev[i].fflags ? EPOLLERR : 0) : 0);
			else e = EPOLLOUT | (eof ? (sock ? EPOLLHUP : EPOLLERR) : 0);
			e &= g->events | EPOLLHUP | EPOLLERR;  // HUP and ERR are always reported
			if (!e) continue;
			int j = 0;
			while (j < m && out[j].pad != (uint32_t)fd) j++;
			if (j == m) out[m++] = (struct l_epoll_event){0, (uint32_t)fd, g->data};
			out[j].events |= e;
			if (g->events & EPOLLONESHOT) {  // disarm the whole registration, not only the filter that fired
				struct kevent d[2];
				int k = 0;
				if (RD(g->events)) EV_SET(&d[k++], fd, EVFILT_READ, EV_DISABLE, 0, 0, NULL);
				if (g->events & EPOLLOUT) EV_SET(&d[k++], fd, EVFILT_WRITE, EV_DISABLE, 0, 0, NULL);
				for (int x = 0; x < k; x++) kevent(kq, &d[x], 1, NULL, 0, NULL);
			}
		}
		pthread_mutex_unlock(&eplock);
		if (n < want || m == max) break;
	}
	for (int j = 0; j < m; j++) out[j].pad = 0;
	return m;
}

// ---- timerfd ----
#define NTIMER 64
static struct timer { ino_t ino; int w, clock; dispatch_source_t src; uint64_t interval_ns, due_ns; } timers[NTIMER];
static dispatch_queue_t tq;

static uint64_t mono_ns(void) {
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec;
}

static struct timer *timer_of(int host) {  // caller holds lock
	struct stat st;
	if (fstat(host, &st)) return NULL;
	for (int i = 0; i < NTIMER; i++) if (timers[i].src && timers[i].ino == st.st_ino) return &timers[i];
	return NULL;
}

static long timerfd_create_(int clock, int flags) {
	int sv[2];
	if (socketpair(AF_UNIX, SOCK_DGRAM, 0, sv)) return lx_err(errno);
	int one = 1;
	setsockopt(sv[1], SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
	fcntl(sv[1], F_SETFL, O_NONBLOCK);
	fcntl(sv[1], F_SETFD, FD_CLOEXEC);
	struct stat st;
	fstat(sv[0], &st);
	pthread_mutex_lock(&lock);
	if (!tq) tq = dispatch_queue_create("lxk.timerfd", DISPATCH_QUEUE_SERIAL);
	int i = 0;
	while (i < NTIMER && timers[i].src) i++;
	if (i == NTIMER) { pthread_mutex_unlock(&lock); close(sv[0]); close(sv[1]); return -24; }
	struct timer *t = &timers[i];
	t->ino = st.st_ino; t->w = sv[1]; t->clock = clock;
	t->interval_ns = t->due_ns = 0;
	t->src = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, tq);
	dispatch_source_set_event_handler(t->src, ^{
		uint64_t one_ = dispatch_source_get_data(t->src);  // expirations since the last handler run (overruns)
		pthread_mutex_lock(&lock);
		(void)!send(t->w, &one_, sizeof one_, 0);
		t->due_ns = t->interval_ns ? mono_ns() + t->interval_ns : 0;
		pthread_mutex_unlock(&lock);
	});
	dispatch_source_set_timer(t->src, DISPATCH_TIME_FOREVER, DISPATCH_TIME_FOREVER, 0);
	dispatch_resume(t->src);
	pthread_mutex_unlock(&lock);
	if (flags & 04000) fcntl(sv[0], F_SETFL, O_NONBLOCK);
	return lx_fd_install(sv[0], 0, -1, (flags & 02000000) != 0, LX_DEV_TIMERFD);
}

struct l_itimerspec { struct timespec interval, value; };
static uint64_t ns_of(const struct timespec *t) { return (uint64_t)t->tv_sec * 1000000000ull + (uint64_t)t->tv_nsec; }
static struct timespec ts_of(uint64_t ns) { return (struct timespec){(time_t)(ns / 1000000000ull), (long)(ns % 1000000000ull)}; }

static void get_(struct timer *t, struct l_itimerspec *o) {
	uint64_t now = mono_ns();
	o->interval = ts_of(t->interval_ns);
	o->value = ts_of(t->due_ns > now ? t->due_ns - now : t->due_ns ? 1 : 0);
}

static long timerfd_settime_(int host, int flags, const struct l_itimerspec *in, struct l_itimerspec *old) {
	if ((flags & ~3) || in->value.tv_nsec < 0 || in->value.tv_nsec >= 1000000000 || in->interval.tv_nsec < 0 ||
	    in->interval.tv_nsec >= 1000000000 || in->value.tv_sec < 0 || in->interval.tv_sec < 0) return -22;
	pthread_mutex_lock(&lock);
	struct timer *t = timer_of(host);
	if (!t) { pthread_mutex_unlock(&lock); return -22; }
	if (old) get_(t, old);
	uint64_t v = ns_of(&in->value), iv = ns_of(&in->interval), now = mono_ns();
	if (v && (flags & 1)) {  // TFD_TIMER_ABSTIME: a deadline on the timer's clock (0 REALTIME, else monotonic)
		struct timespec c;
		clock_gettime(t->clock == 0 ? CLOCK_REALTIME : CLOCK_MONOTONIC, &c);
		v = v > ns_of(&c) ? v - ns_of(&c) : 1;
	}
	char drain[64];
	while (recv(host, drain, sizeof drain, MSG_DONTWAIT) > 0) {}  // settime resets the expiration count
	t->interval_ns = iv;
	t->due_ns = v ? now + v : 0;
	dispatch_source_set_timer(t->src, v ? dispatch_time(DISPATCH_TIME_NOW, (int64_t)v) : DISPATCH_TIME_FOREVER,
	                          iv ? iv : DISPATCH_TIME_FOREVER, 0);
	pthread_mutex_unlock(&lock);
	return 0;
}

// read(timerfd): the number of expirations since the last read (u64).
long lx_timerfd_read(int host, void *buf, size_t n) {
	if (n < 8) return -22;
	uint64_t c, sum = 0;
	ssize_t k = recv(host, &c, sizeof c, 0);  // blocks unless O_NONBLOCK
	if (k < 0) return lx_err(errno);
	sum += c;
	while (recv(host, &c, sizeof c, MSG_DONTWAIT) == (ssize_t)sizeof c) sum += c;
	memcpy(buf, &sum, 8);
	return 8;
}

// ---- signalfd ----
#define NSIGFD 16
static struct sigfd { ino_t ino; int w; uint64_t mask; } sigfds[NSIGFD];

// The latest child exit, for SIGCHLD's ssi_pid/ssi_code/ssi_status (util-linux script/expect act on those).
// shortcut: one slot; two children exiting at once can pair a record with the other one's info (waitpid still sees both)
static _Atomic int64_t chld_pid, chld_code_status;
void lx_sigchld_note(int pid, int code, int status) { chld_code_status = (int64_t)code << 32 | (uint32_t)status; chld_pid = pid; }

// A signal sent to a thread that blocks it: if a signalfd watches it, it becomes a record there (consumed).
int lx_signalfd_take(int sig) {
	pthread_mutex_lock(&lock);
	int done = 0;
	for (int i = 0; i < NSIGFD && !done; i++) {
		if (sigfds[i].w <= 0 || !(sigfds[i].mask >> (sig - 1) & 1)) continue;
		uint8_t rec[128] = {0};  // struct signalfd_siginfo: ssi_signo first
		uint32_t s = (uint32_t)sig;
		memcpy(rec, &s, 4);
		if (sig == 17) {  // ssi_code @8, ssi_pid @12, ssi_status @40
			int64_t cs = chld_code_status;
			int32_t code = (int32_t)(cs >> 32), st = (int32_t)cs;
			uint32_t pid = (uint32_t)chld_pid;
			memcpy(rec + 8, &code, 4); memcpy(rec + 12, &pid, 4); memcpy(rec + 40, &st, 4);
		} else {  // SI_USER (0) from this process, as fill_info does for the handler's siginfo
			uint32_t pid = (uint32_t)lx_getpid();
			memcpy(rec + 12, &pid, 4);
		}
		if (send(sigfds[i].w, rec, sizeof rec, 0) == (ssize_t)sizeof rec) done = 1;
	}
	pthread_mutex_unlock(&lock);
	return done;
}

static long signalfd_(int g, const uint64_t *mask, int flags) {
	pthread_mutex_lock(&lock);
	if (g >= 0) {  // update the mask of an existing one
		struct stat st;
		int h = lx_fd_host(g), ok = 0;
		if (h >= 0 && !fstat(h, &st))
			for (int i = 0; i < NSIGFD; i++) if (sigfds[i].w > 0 && sigfds[i].ino == st.st_ino) { sigfds[i].mask = *mask; ok = 1; }
		pthread_mutex_unlock(&lock);
		return ok ? g : -22;
	}
	int i = 0;
	while (i < NSIGFD && sigfds[i].w > 0) i++;
	int sv[2];
	if (i == NSIGFD || socketpair(AF_UNIX, SOCK_DGRAM, 0, sv)) { pthread_mutex_unlock(&lock); return -24; }
	int one = 1;
	setsockopt(sv[1], SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
	fcntl(sv[1], F_SETFL, O_NONBLOCK);
	fcntl(sv[1], F_SETFD, FD_CLOEXEC);
	struct stat st;
	fstat(sv[0], &st);
	sigfds[i] = (struct sigfd){st.st_ino, sv[1], *mask};
	pthread_mutex_unlock(&lock);
	if (flags & 04000) fcntl(sv[0], F_SETFL, O_NONBLOCK);
	return lx_fd_install(sv[0], 0, -1, (flags & 02000000) != 0, LX_DEV_SIGNALFD);
}

// ---- inotify ----
// An instance is a dgram socketpair (one datagram per struct inotify_event); each watch is a dispatch VNODE source
// on the path opened O_EVTONLY. Directories keep a listing snapshot, diffed on NOTE_WRITE/NOTE_LINK to make
// IN_CREATE/IN_DELETE/IN_MOVED_FROM+TO (an inode that moved names); regular children get their own sources for
// IN_MODIFY/IN_ATTRIB with a name.
#define IN_MODIFY 0x2
#define IN_ATTRIB 0x4
#define IN_CLOSE_WRITE 0x8
#define IN_MOVED_FROM 0x40
#define IN_MOVED_TO 0x80
#define IN_CREATE 0x100
#define IN_DELETE 0x200
#define IN_DELETE_SELF 0x400
#define IN_MOVE_SELF 0x800
#define IN_IGNORED 0x8000
#define IN_ONLYDIR 0x1000000
#define IN_MASK_CREATE 0x10000000
#define IN_MASK_ADD 0x20000000
#define IN_ISDIR 0x40000000
#define IN_ONESHOT 0x80000000u
#define NINO 32
#define NWATCH 256
#define NOTE_ALL (NOTE_WRITE | NOTE_EXTEND | NOTE_ATTRIB | NOTE_DELETE | NOTE_RENAME | NOTE_LINK)
static struct ino_inst { ino_t ino; int w, nextwd; } inos[NINO];
struct child { ino_t ino; int dir; dispatch_source_t src; char name[256]; };
static struct watch {
	int inst, wd, dir, gen; uint32_t mask; dev_t dev; ino_t ino; dispatch_source_t src;
	char path[1024]; struct child *c; int nc;
} watches[NWATCH];
static dispatch_queue_t iq;
static int nchild_src;  // open child sources (each holds an fd)
static uint32_t cookie;

static void in_emit(struct watch *w, uint32_t mask, uint32_t ck, const char *name) {  // caller holds lock
	if (!(mask & (w->mask | IN_IGNORED))) return;
	struct { int32_t wd; uint32_t mask, cookie, len; char name[256 + 16]; } e = {w->wd, mask, ck, 0, {0}};
	if (name) { size_t n = strlen(name); e.len = (uint32_t)((n + 16) & ~15ul); memcpy(e.name, name, n); }
	// shortcut: a full queue drops events (no IN_Q_OVERFLOW); the buffer is sized for a few thousand
	(void)!send(inos[w->inst].w, &e, 16 + e.len, 0);
}

static dispatch_source_t vnode_src(const char *path, int wi, ino_t child);
static void child_watch(struct watch *w, struct child *c) {  // caller holds lock
	c->src = NULL;
	// shortcut: at most 256 children (all watches) get IN_MODIFY/IN_ATTRIB; raise if config dirs get missed
	if (c->dir || !(w->mask & (IN_MODIFY | IN_ATTRIB | IN_CLOSE_WRITE)) || nchild_src >= 256) return;
	char p[1300];
	snprintf(p, sizeof p, "%s/%s", w->path, c->name);
	if ((c->src = vnode_src(p, (int)(w - watches), c->ino))) nchild_src++;
}

static void unsrc(dispatch_source_t *s) { if (*s) { dispatch_source_cancel(*s); dispatch_release(*s); *s = NULL; } }

static void in_free(struct watch *w) {  // caller holds lock
	for (int i = 0; i < w->nc; i++) if (w->c[i].src) { unsrc(&w->c[i].src); nchild_src--; }
	free(w->c);
	unsrc(&w->src);
	w->c = NULL; w->nc = 0; w->gen++;
}

static void in_remove(struct watch *w) { in_emit(w, IN_IGNORED, 0, NULL); in_free(w); }

static int scan(const char *path, struct child **out) {  // -> count, or -1
	DIR *d = opendir(path);
	if (!d) return -1;
	int n = 0, cap = 0;
	struct child *c = NULL;
	struct dirent *de;
	while ((de = readdir(d))) {
		if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, "..")) continue;
		if (n == cap) c = realloc(c, (size_t)(cap = cap ? cap * 2 : 16) * sizeof *c);
		c[n] = (struct child){de->d_ino, de->d_type == DT_DIR, NULL, {0}};
		snprintf(c[n++].name, sizeof c->name, "%s", de->d_name);
	}
	closedir(d);
	*out = c;
	return n;
}

static struct child *by_name(struct child *c, int n, const char *name) {
	for (int i = 0; i < n; i++) if (!strcmp(c[i].name, name)) return &c[i];
	return NULL;
}

static void rescan(struct watch *w) {  // caller holds lock
	struct child *nc;
	int n = scan(w->path, &nc);
	if (n < 0) return;
	int *seen = calloc((size_t)n + 1, sizeof *seen);  // new entries already accounted for
	for (int i = 0; i < w->nc; i++) {
		struct child *o = &w->c[i], *m = by_name(nc, n, o->name);
		if (m && m->ino == o->ino) { m->src = o->src; seen[m - nc] = 1; continue; }
		struct child *to = NULL;  // the same inode under a new name: a rename within this directory
		for (int j = 0; j < n && !to; j++) if (!seen[j] && nc[j].ino == o->ino && !by_name(w->c, w->nc, nc[j].name)) to = &nc[j];
		uint32_t isdir = o->dir ? IN_ISDIR : 0;
		if (to) {
			uint32_t ck = ++cookie;
			in_emit(w, IN_MOVED_FROM | isdir, ck, o->name);
			in_emit(w, IN_MOVED_TO | isdir, ck, to->name);
			to->src = o->src; seen[to - nc] = 1;
			continue;
		}
		if (o->src) { unsrc(&o->src); nchild_src--; }
		// shortcut: a name replaced by another inode (rename over it, coalesced) shows as IN_CREATE only
		if (!m) in_emit(w, IN_DELETE | isdir, 0, o->name);
	}
	free(w->c);
	w->c = nc; w->nc = n;
	for (int j = 0; j < n; j++) if (!seen[j]) {
		child_watch(w, &nc[j]);  // before IN_CREATE: a guest that writes right after seeing it must get IN_MODIFY
		in_emit(w, IN_CREATE | (nc[j].dir ? IN_ISDIR : 0), 0, nc[j].name);
	}
	free(seen);
}

static void in_event(int wi, int gen, ino_t child, unsigned long fl) {  // caller holds lock
	struct watch *w = &watches[wi];
	if (!w->src || w->gen != gen) return;  // removed meanwhile
	struct child *c = NULL;
	if (child) {
		for (int i = 0; i < w->nc && !c; i++) if (w->c[i].ino == child) c = &w->c[i];
		if (!c) return;
		// shortcut: no close tracking: IN_CLOSE_WRITE comes with every IN_MODIFY (kqueue coalesces writes)
		if (fl & (NOTE_WRITE | NOTE_EXTEND)) { in_emit(w, IN_MODIFY, 0, c->name); in_emit(w, IN_CLOSE_WRITE, 0, c->name); }
		if (fl & NOTE_ATTRIB) in_emit(w, IN_ATTRIB, 0, c->name);
		if (fl & (NOTE_DELETE | NOTE_RENAME)) rescan(w);
	} else {
		uint32_t isdir = w->dir ? IN_ISDIR : 0;
		if (w->dir && (fl & (NOTE_WRITE | NOTE_LINK))) rescan(w);
		if (!w->dir && (fl & (NOTE_WRITE | NOTE_EXTEND))) { in_emit(w, IN_MODIFY, 0, NULL); in_emit(w, IN_CLOSE_WRITE, 0, NULL); }
		if (fl & NOTE_ATTRIB) in_emit(w, IN_ATTRIB | isdir, 0, NULL);
		// shortcut: the snapshot path is not updated after IN_MOVE_SELF (later rescans see the old path)
		if (fl & NOTE_RENAME) in_emit(w, IN_MOVE_SELF | isdir, 0, NULL);
		if (fl & NOTE_DELETE) { in_emit(w, IN_DELETE_SELF | isdir, 0, NULL); in_remove(w); return; }
	}
	if (w->mask & IN_ONESHOT) in_remove(w);  // shortcut: removed after any change, even one the mask filtered
}

static dispatch_source_t vnode_src(const char *path, int wi, ino_t child) {  // caller holds lock
	int fd = open(path, O_EVTONLY | O_CLOEXEC);
	if (fd < 0) return NULL;
	dispatch_source_t s = dispatch_source_create(DISPATCH_SOURCE_TYPE_VNODE, (uintptr_t)fd, NOTE_ALL, iq);
	int gen = watches[wi].gen;
	dispatch_source_set_event_handler(s, ^{
		unsigned long fl = dispatch_source_get_data(s);
		pthread_mutex_lock(&lock);
		in_event(wi, gen, child, fl);
		pthread_mutex_unlock(&lock);
	});
	dispatch_source_set_cancel_handler(s, ^{ close(fd); });
	dispatch_resume(s);
	return s;
}

static int inst_of(int host) {  // caller holds lock
	struct stat st;
	if (host < 0 || fstat(host, &st)) return -1;
	for (int i = 0; i < NINO; i++) if (inos[i].w > 0 && inos[i].ino == st.st_ino) return i;
	return -1;
}

static long inotify_init_(int flags) {
	if (flags & ~(04000 | 02000000)) return -22;
	int sv[2], one = 1, big = 256 << 10;
	pthread_mutex_lock(&lock);
	int i = 0;
	while (i < NINO && inos[i].w > 0) i++;
	if (i == NINO || socketpair(AF_UNIX, SOCK_DGRAM, 0, sv)) { pthread_mutex_unlock(&lock); return -24; }
	if (!iq) iq = dispatch_queue_create("lxk.inotify", DISPATCH_QUEUE_SERIAL);
	setsockopt(sv[1], SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
	setsockopt(sv[1], SOL_SOCKET, SO_SNDBUF, &big, sizeof big);
	setsockopt(sv[0], SOL_SOCKET, SO_RCVBUF, &big, sizeof big);
	fcntl(sv[1], F_SETFL, O_NONBLOCK);
	fcntl(sv[1], F_SETFD, FD_CLOEXEC);
	struct stat st;
	fstat(sv[0], &st);
	inos[i] = (struct ino_inst){st.st_ino, sv[1], 0};
	pthread_mutex_unlock(&lock);
	if (flags & 04000) fcntl(sv[0], F_SETFL, O_NONBLOCK);
	return lx_fd_install(sv[0], 0, -1, (flags & 02000000) != 0, LX_DEV_INOTIFY);
}

static long inotify_add_(int host, const char *gpath, uint32_t mask) {
	char hp[1024];
	struct stat st;
	// shortcut: IN_DONT_FOLLOW / IN_EXCL_UNLINK are ignored (symlinks are followed)
	long e = lx_path(-100, gpath, hp, sizeof hp);
	if (e) return e;
	if (stat(hp, &st)) return lx_err(errno);
	if ((mask & IN_ONLYDIR) && !S_ISDIR(st.st_mode)) return -20;
	if ((mask & IN_MASK_ADD) && (mask & IN_MASK_CREATE)) return -22;
	if (!(mask & 0xfff)) return -22;
	pthread_mutex_lock(&lock);
	int in = inst_of(host), free_ = -1;
	long rc = -22;
	if (in < 0) goto out;
	for (int i = 0; i < NWATCH; i++) {
		struct watch *w = &watches[i];
		if (!w->src) { if (free_ < 0) free_ = i; continue; }
		if (w->inst != in || w->dev != st.st_dev || w->ino != st.st_ino) continue;
		if (mask & IN_MASK_CREATE) { rc = -17; goto out; }
		w->mask = (mask & IN_MASK_ADD ? w->mask : 0) | (mask & ~(uint32_t)IN_MASK_ADD);
		rc = w->wd;
		goto out;
	}
	rc = -28;  // ENOSPC: out of watches, as Linux at max_user_watches
	if (free_ < 0) goto out;
	struct watch *w = &watches[free_];
	w->inst = in; w->dir = S_ISDIR(st.st_mode); w->mask = mask; w->dev = st.st_dev; w->ino = st.st_ino;
	snprintf(w->path, sizeof w->path, "%s", hp);
	w->c = NULL; w->nc = 0;
	if (w->dir) { int n = scan(hp, &w->c); w->nc = n < 0 ? 0 : n; }
	if (!(w->src = vnode_src(hp, free_, 0))) { rc = lx_err(errno); free(w->c); w->c = NULL; w->nc = 0; goto out; }
	for (int j = 0; j < w->nc; j++) child_watch(w, &w->c[j]);
	rc = w->wd = ++inos[in].nextwd;
out:
	pthread_mutex_unlock(&lock);
	return rc;
}

static long inotify_rm_(int host, int wd) {
	pthread_mutex_lock(&lock);
	int in = inst_of(host);
	long rc = -22;
	for (int i = 0; in >= 0 && i < NWATCH; i++)
		if (watches[i].src && watches[i].inst == in && watches[i].wd == wd) { in_remove(&watches[i]); rc = 0; break; }
	pthread_mutex_unlock(&lock);
	return rc;
}

// read(inotify): whole events, as many as fit; EINVAL if the first one does not.
long lx_inotify_read(int host, void *buf, size_t n) {
	char e[16 + 256 + 16];
	ssize_t k = recv(host, e, sizeof e, MSG_PEEK);  // blocks unless O_NONBLOCK
	if (k < 0) return lx_err(errno);
	if ((size_t)k > n) return -22;
	size_t got = 0;
	while (k > 0 && got + (size_t)k <= n) {
		got += (size_t)recv(host, (char *)buf + got, (size_t)k, MSG_DONTWAIT);
		k = recv(host, e, sizeof e, MSG_PEEK | MSG_DONTWAIT);
	}
	return (long)got;
}

// A timerfd / signalfd / inotify guest fd is being closed: free its slot.
// shortcut: the slot goes with the first close, so a dup'd timerfd/signalfd stops when either copy closes.
void lx_events_closed(int host) {
	struct stat st;
	if (host < 0 || fstat(host, &st)) return;
	pthread_mutex_lock(&lock);
	for (int i = 0; i < NTIMER; i++)
		if (timers[i].src && timers[i].ino == st.st_ino) {
			dispatch_source_cancel(timers[i].src);
			dispatch_release(timers[i].src);
			timers[i].src = NULL;
			int w = timers[i].w;
			dispatch_async(tq, ^{ close(w); });  // after a handler that may be sending on it
		}
	for (int i = 0; i < NSIGFD; i++)
		if (sigfds[i].w > 0 && sigfds[i].ino == st.st_ino) { close(sigfds[i].w); sigfds[i].w = 0; }
	for (int i = 0; i < NINO; i++)
		if (inos[i].w > 0 && inos[i].ino == st.st_ino) {
			for (int j = 0; j < NWATCH; j++) if (watches[j].src && watches[j].inst == i) in_free(&watches[j]);
			int w = inos[i].w;
			inos[i].w = 0;
			dispatch_async(iq, ^{ close(w); });  // after a handler that may be sending on it
		}
	pthread_mutex_unlock(&lock);
}

// ---- syscalls ----
long sys_events(long nr, struct lx_regs *r, int *handled) {
	*handled = 1;
	switch (nr) {
	case 20: {  // epoll_create1
		if (A(0) & ~02000000ul) return -22;
		int kq = kqueue();
		if (kq < 0) return lx_err(errno);
		lx_epoll_closed(kq);  // the number may still carry entries of an fd closed outside fd.c
		return lx_fd_install(kq, 0, -1, (A(0) & 02000000) != 0, LX_DEV_EPOLL);
	}
	case 21: {  // epoll_ctl(epfd, op, fd, event)
		int kq = lx_fd_host((int)A(0)), h = lx_fd_host((int)A(2));
		if (kq < 0 || h < 0) return -9;
		if (lx_fd_tty((int)A(0)) != LX_DEV_EPOLL || A(0) == A(2) || A(1) < 1 || A(1) > 3) return -22;
		if (A(1) != 2 && !A(3)) return -14;
		return epoll_ctl_(kq, (int)A(1), h, (const struct l_epoll_event *)A(3));
	}
	case 22: case 441: {  // epoll_pwait(epfd, events, max, timeout ms, sigmask, size), epoll_pwait2 (timespec timeout)
		int kq = lx_fd_host((int)A(0));
		if (kq < 0) return -9;
		if (lx_fd_tty((int)A(0)) != LX_DEV_EPOLL || (int)A(2) <= 0) return -22;
		struct timespec ts, *tp = NULL;
		if (nr == 22 && (int)A(3) >= 0) { ts = (struct timespec){(int)A(3) / 1000, (long)((int)A(3) % 1000) * 1000000}; tp = &ts; }
		if (nr == 441 && A(3)) { ts = *(const struct timespec *)A(3); tp = &ts; }
		const uint64_t *mask = (const uint64_t *)A(4);
		long v = lx_sigmask_begin(mask, A(5));
		if (!v) v = epoll_wait_(kq, (struct l_epoll_event *)A(1), (int)A(2), tp);
		return lx_sigmask_end(mask, v);
	}
	case 85: return timerfd_create_((int)A(0), (int)A(1));  // timerfd_create(clockid, flags)
	case 86: {                                   // timerfd_settime(fd, flags, new, old)
		int h = lx_fd_host((int)A(0));
		if (h < 0) return -9;
		return timerfd_settime_(h, (int)A(1), (const struct l_itimerspec *)A(2), (struct l_itimerspec *)A(3));
	}
	case 87: {  // timerfd_gettime
		int h = lx_fd_host((int)A(0));
		pthread_mutex_lock(&lock);
		struct timer *t = h >= 0 ? timer_of(h) : NULL;
		if (t) get_(t, (struct l_itimerspec *)A(1));
		pthread_mutex_unlock(&lock);
		return t ? 0 : -22;
	}
	case 74: return signalfd_((int)A(0), (const uint64_t *)A(1), (int)A(3));  // signalfd4(fd, mask, size, flags)
	case 279: {  // memfd_create(name, flags): an unlinked file (sealing calls are accepted: F_ADD_SEALS)
		char p[1200];
		static _Atomic int n;
		snprintf(p, sizeof p, "%s/memfd.%d.%d", lxk_cfg->cache, getpid(), n++);
		int fd = open(p, O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
		if (fd < 0) return lx_err(errno);
		unlink(p);
		return lx_fd_install(fd, 0, -1, (A(1) & 1) != 0, 0);
	}
	case 223: return 0;   // fadvise64: advice only
	case 47: return -95;  // fallocate: EOPNOTSUPP (posix_fallocate callers fall back to ftruncate)
	case 26: return inotify_init_((int)A(0));  // inotify_init1(flags)
	case 27: {  // inotify_add_watch(fd, path, mask)
		int h = lx_fd_host((int)A(0));
		if (h < 0) return -9;
		return inotify_add_(h, (const char *)A(1), (uint32_t)A(2));
	}
	case 28: {  // inotify_rm_watch(fd, wd)
		int h = lx_fd_host((int)A(0));
		if (h < 0) return -9;
		return inotify_rm_(h, (int)A(1));
	}
	}
	*handled = 0;
	return 0;
}
