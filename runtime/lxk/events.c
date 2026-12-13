// Event fds for event loops (libwayland, glib, libuv): epoll on a kqueue, timerfd and signalfd on datagram
// socketpairs, memfd as an unlinked file. Per process: none of these survive fork into the child (shortcut: a
// kqueue cannot be passed between processes; timer/signal registrations live in this process's tables).
#include "lxk.h"
#include <dispatch/dispatch.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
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
		if (n < 0) { if (!first) break; return lx_err(errno); }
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
		uint64_t one_ = 1;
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

// A signal sent to a thread that blocks it: if a signalfd watches it, it becomes a record there (consumed).
int lx_signalfd_take(int sig) {
	pthread_mutex_lock(&lock);
	int done = 0;
	for (int i = 0; i < NSIGFD && !done; i++) {
		if (sigfds[i].w <= 0 || !(sigfds[i].mask >> (sig - 1) & 1)) continue;
		uint8_t rec[128] = {0};  // struct signalfd_siginfo: ssi_signo first
		uint32_t s = (uint32_t)sig;
		memcpy(rec, &s, 4);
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

// A timerfd / signalfd guest fd is being closed: free its slot.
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
	case 47: return -95;  // fallocate: EOPNOTSUPP (posix_fallocate callers fall back to ftruncate)
	case 26: return -38;  // inotify_init1: ENOSYS (shortcut: no file watching)
	}
	*handled = 0;
	return 0;
}
