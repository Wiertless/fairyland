// Event fds for event loops (libwayland, glib, libuv): epoll on a kqueue, eventfd / timerfd / signalfd / inotify on
// socketpairs, memfd as an unlinked file.
// On Linux eventfd, timerfd and inotify are one object however many processes hold them (dup, fork, exec,
// SCM_RIGHTS), so their state lives in the kernel server and the guest's fd is just a socket that names it (in
// SO_SNDTIMEO, which travels with the socket, as for pidfds) and is readable while there is something to read. A
// signalfd reads the reading process's signals: it stays here, and a new process makes its own. A kqueue cannot
// be passed at all: a fork child rebuilds its epoll sets.
#include "lxk.h"
#include <dirent.h>
#include <dispatch/dispatch.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/event.h>
#include <sys/ioctl.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/xattr.h>
#include <time.h>
#include <unistd.h>

#define A(i) (r->x[i])
#define EPOLLIN 0x1
#define EPOLLPRI 0x2
#define EPOLLOUT 0x4
#define EPOLLERR 0x8
#define EPOLLHUP 0x10
#define EPOLLRDHUP 0x2000
#define EPOLLEXCLUSIVE (1u << 28)
#define EPOLLWAKEUP (1u << 29)
#define EPOLLONESHOT (1u << 30)
#define EPOLLET (1u << 31)
struct l_epoll_event { uint32_t events, pad; uint64_t data; };  // arm64: not packed

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;

// Which directions of socket h are over: 1 reading (the peer shut or closed), 2 writing
int lx_sock_shut(int h) {
	int kq = kqueue(), r = 0;
	if (kq < 0) return 0;
	struct kevent ch[2], out[2];
	EV_SET(&ch[0], h, EVFILT_READ, EV_ADD, 0, 0, NULL);
	EV_SET(&ch[1], h, EVFILT_WRITE, EV_ADD, 0, 0, NULL);
	static const struct timespec zero;
	int n = kevent(kq, ch, 2, out, 2, &zero);
	for (int i = 0; i < n; i++) if (out[i].flags & EV_EOF) r |= out[i].filter == EVFILT_READ ? 1 : 2;
	close(kq);
	return r;
}

// Darwin's poll says HUP when either direction is over, Linux only when both are (a half-closed connection reads
// the end, POLLRDHUP, and still writes). Also drops the news of a unix datagram peer's end, which Linux has not.
// kind: lx_file.tty
short lx_poll_fix(int h, int kind, short events, short re) {
	// Darwin cannot watch /dev/null and its like; what has no poll call of its own is always ready on Linux
	if (re & POLLNVAL && fcntl(h, F_GETFL) >= 0) return (short)(events & (POLLIN | POLLOUT | POLLRDNORM));
	int ty = 0;
	socklen_t tl = sizeof ty;
	// Darwin gives it for any data in a pipe and at any end; on Linux it is a socket's urgent byte
	if (re & POLLPRI && (re & POLLHUP || getsockopt(h, SOL_SOCKET, SO_TYPE, &ty, &tl))) re &= ~POLLPRI;
	if (!(re & POLLHUP)) {
		int n = 0, err = 0;
		if (kind != LX_DEV_DGRAM || !(re & (POLLIN | POLLERR)) || ioctl(h, FIONREAD, &n) || n ||
		    getsockopt(h, SOL_SOCKET, SO_ERROR, &err, &tl) || err != ECONNRESET) return re;
		lx_dgram_reset(h);
		return (short)(re & ~(POLLIN | POLLERR));
	}
	if (kind < 0 || getsockopt(h, SOL_SOCKET, SO_TYPE, &ty, &tl) || ty != SOCK_STREAM) return re;  // pipes and a pty's master: as they are
	int shut = lx_sock_shut(h);
	if (shut != 3) re = (short)(re & ~POLLHUP);
	if (shut & 1) re |= (short)(events & (POLLIN | 0x2000 /* POLLRDHUP */));
	if (!(shut & 2) && (events & POLLOUT)) {
		struct pollfd p = {.fd = h, .events = POLLOUT};
		if (poll(&p, 1, 0) > 0) re |= (short)(p.revents & POLLOUT);  // Darwin's HUP had taken it
	}
	return re;
}

// ---- epoll ----
// Registrations per epoll instance: EEXIST/ENOENT, the requested events (results are filtered by them), the data,
// and which filters to remove. EPOLLIN/PRI/RDHUP -> EVFILT_READ, EPOLLOUT -> EVFILT_WRITE. Both sides are known by
// their open file (lx_file.ofd), so a dup of the epoll fd is the same instance and a registration lasts as long as
// the file: when the registered fd closes and a dup stays open, it moves to a private copy of the descriptor.
// shortcut: other processes holding the file (fork) do not keep it.
// Own lock: fd.c calls lx_epoll_closed with its lock held.
static struct reg { int kq, fd; uint32_t ep, ofd, events; uint8_t flt, orphan; int8_t kind; uint64_t data; } *regs;  // kind: lx_file.tty
_Static_assert(LX_DEV_MQ + 5 < 128, "reg.kind");
static int nregs, capregs;
static pthread_mutex_t eplock = PTHREAD_MUTEX_INITIALIZER;
#define RD(e) ((e) & (EPOLLIN | EPOLLPRI | EPOLLRDHUP))

static struct reg *find_reg(uint32_t ep, int fd) {  // caller holds eplock
	for (int i = 0; i < nregs; i++) if (regs[i].ep == ep && regs[i].fd == fd) return &regs[i];
	return NULL;
}

// Adds or removes r's filters on r->fd. -> 0 / -errno of an add
static long filters(const struct reg *r, int add) {
	// shortcut: a registration wanting neither IN nor OUT watches for the end with a low-water mark no data reaches (a
	// full buffer does: EV_CLEAR, or it would fire on and on)
	int idle = !(r->events & (EPOLLIN | EPOLLOUT));
	uint16_t fl = (uint16_t)((r->events & EPOLLET ? EV_CLEAR : 0) | (r->events & EPOLLONESHOT ? EV_DISPATCH : 0));
	long rc = 0;
	for (int f = 0; f < 2; f++) {  // one at a time: a failed delete must not drop the add
		if (!(r->flt & 1 << f)) continue;
		struct kevent ch;
		EV_SET(&ch, r->fd, f ? EVFILT_WRITE : EVFILT_READ, add ? EV_ADD | EV_ENABLE | fl | (idle ? EV_CLEAR : 0) : EV_DELETE,
		       add && idle ? NOTE_LOWAT : 0, add && idle ? INT32_MAX : 0, NULL);
		if (kevent(r->kq, &ch, 1, NULL, 0, NULL) < 0 && add) rc = lx_err(errno);
	}
	return rc;
}

static void reg_drop(struct reg *g) {  // caller holds eplock
	filters(g, 0);
	if (g->orphan) close(g->fd);
	*g = regs[--nregs];
}

// A guest fd is going (fd.c, before the host close, which drops the knotes of its number)
void lx_epoll_closed(const struct lx_file *f) {
	if (lx_vview() || !__atomic_load_n(&nregs, __ATOMIC_RELAXED)) return;  // a vfork child's copies hold no registrations
	int other = -1;          // another fd of the same open file
	struct lx_file *t = lx_files;
	for (int i = 0; i < LX_MAXFD && other < 0; i++) if (&t[i] != f && t[i].host >= 0 && t[i].ofd == f->ofd) other = t[i].host;
	pthread_mutex_lock(&eplock);
	for (int i = 0; i < nregs; i++) {
		struct reg *g = &regs[i];
		if (f->tty == LX_DEV_EPOLL && g->ep == f->ofd) {
			if (other < 0) reg_drop(g), i--;
			else if (g->kq == f->host) g->kq = other;
		} else if (g->ofd == f->ofd) {
			if (other < 0) reg_drop(g), i--;
			else if (g->fd == f->host && !g->orphan) {
				int h = fcntl(f->host, F_DUPFD_CLOEXEC, 3);
				filters(g, 0);
				if (h < 0) { *g = regs[--nregs], i--; continue; }
				g->fd = h, g->orphan = 1;
				filters(g, 1);
			}
		}
	}
	pthread_mutex_unlock(&eplock);
}

// Does instance `from` watch instance `to`, directly or through others? (depth: Linux nests 5)
static int ep_reaches(uint32_t from, uint32_t to, int depth) {
	if (from == to || depth > 4) return 1;
	for (int i = 0; i < nregs; i++)
		if (regs[i].ep == from && ep_reaches(regs[i].ofd, to, depth + 1)) return 1;
	return 0;
}

static long epoll_ctl_(int epg, int op, int fdg, const struct l_epoll_event *ev);

// fork: kqueues do not cross processes, so the child rebuilds each epoll set from its guest-numbered entries
// (an entry with fd -1 only marks an epoll fd). Entries whose fd the child lacks are dropped.
int lx_epoll_save(struct lx_epsave *out, int max) {
	int n = 0;
	for (int g = 0; g < LX_MAXFD && n < max; g++) {
		if (lx_fd_tty(g) != LX_DEV_EPOLL) continue;
		uint32_t ep = lx_files[g].ofd;
		out[n++] = (struct lx_epsave){.ep = g, .fd = -1};
		pthread_mutex_lock(&eplock);
		for (int i = 0; i < nregs && n < max; i++) {
			if (regs[i].ep != ep) continue;
			for (int f = 0; f < LX_MAXFD; f++)
				if (lx_fd_host(f) == regs[i].fd) { out[n++] = (struct lx_epsave){.ep = g, .fd = f, .events = regs[i].events, .data = regs[i].data}; break; }
		}
		pthread_mutex_unlock(&eplock);
	}
	return n;
}

void lx_epoll_restore(const struct lx_epsave *in, int n, const int16_t *fdfl) {
	for (int i = 0; i < n; i++) {  // the instances first: they may watch each other
		int kq = in[i].fd < 0 ? kqueue() : -1;
		if (kq >= 0) lx_fd_install(kq, 0, in[i].ep, fdfl[in[i].ep] & 1, LX_DEV_EPOLL);
	}
	for (int i = 0; i < n; i++) {
		if (in[i].fd < 0) continue;
		struct l_epoll_event ev = {in[i].events & ~EPOLLEXCLUSIVE, 0, in[i].data};
		if (lx_fd_host(in[i].ep) >= 0 && lx_fd_host(in[i].fd) >= 0) epoll_ctl_(in[i].ep, 1, in[i].fd, &ev);
	}
}

static long epoll_ctl_(int epg, int op, int fdg, const struct l_epoll_event *ev) {
	int kq = lx_fd_host(epg), fd = lx_fd_host(fdg);
	uint32_t ep = lx_files[epg].ofd, ofd = lx_files[fdg].ofd;
	struct stat st;
	if (!fstat(fd, &st) && (S_ISREG(st.st_mode) || S_ISDIR(st.st_mode))) return -1;  // EPERM: not pollable
	uint32_t want = op == 2 ? 0 : ev->events;
	int nest = lx_fd_tty(fdg) == LX_DEV_EPOLL;
	if (want & EPOLLEXCLUSIVE && (op != 1 || nest || want & ~(EPOLLIN | EPOLLOUT | EPOLLERR | EPOLLHUP | EPOLLET | EPOLLWAKEUP | EPOLLEXCLUSIVE))) return -22;
	pthread_mutex_lock(&eplock);
	struct reg *g = find_reg(ep, fd);
	long rc = op == 1 ? (g ? -17 : 0) : !g ? -2 : op == 3 && g->events & EPOLLEXCLUSIVE ? -22 : 0;  // EEXIST, ENOENT
	if (!rc && op == 1 && nest && ep_reaches(ofd, ep, 0)) rc = -40;  // ELOOP
	if (!rc && !g && nregs == capregs) {
		struct reg *more = realloc(regs, (size_t)(capregs ? capregs * 2 : 64) * sizeof *regs);
		if (more) regs = more, capregs = capregs ? capregs * 2 : 64;
		else rc = -12;
	}
	if (rc) { pthread_mutex_unlock(&eplock); return rc; }
	// MOD drops and re-adds the filters: EV_CLEAR / EV_DISPATCH cannot be changed on an existing knote.
	if (g) filters(g, 0);
	if (op == 2) *g = regs[--nregs];
	else {
		uint8_t flt = (uint8_t)((RD(want) ? 1 : 0) | (want & EPOLLOUT ? 2 : 0));
		if (nest) flt = 1;  // never writable (and kqueue refuses to watch one for that)
		if (!flt) flt = (fcntl(fd, F_GETFL) & O_ACCMODE) == O_WRONLY ? 2 : 1;
		struct reg nr_ = {kq, fd, ep, ofd, want, flt, 0, (int8_t)lx_fd_tty(fdg), ev->data};
		if ((rc = filters(&nr_, 1))) { filters(&nr_, 0); if (g) *g = regs[--nregs]; }
		else if (g) *g = nr_;
		else regs[nregs++] = nr_;
	}
	pthread_mutex_unlock(&eplock);
	return rc;
}

static int ep_ready(int kq, uint32_t ep, int depth);

// What kqueue's event k means to registration g: 0, nothing it wants to hear of. Caller holds eplock.
static uint32_t ep_events(const struct reg *g, const struct kevent *k, int depth) {
	int fd = g->fd, eof = (k->flags & EV_EOF) != 0;
	struct stat st;
	int sock = eof && !fstat(fd, &st) && S_ISSOCK(st.st_mode);
	uint32_t e;
	// (edge-triggered: looking would make the next edge)
	if (g->kind == LX_DEV_EPOLL && !(g->events & EPOLLET) && !ep_ready(fd, g->ofd, depth + 1)) return 0;
	if (g->kind == LX_DEV_DGRAM && !k->data && !eof && k->filter == EVFILT_READ && !lx_poll_fix(fd, g->kind, POLLIN, POLLIN)) return 0;
	// As Linux: a pipe whose writer closed is HUP (+IN while data is left), one whose reader closed is
	// OUT|ERR; a socket whose peer shut down or closed is IN|RDHUP, and HUP once both directions are over.
	uint32_t hup = sock && g->kind >= 0 && lx_sock_shut(fd) != 3 ? 0 : EPOLLHUP;
	if (g->kind < 0 && eof) e = (k->filter == EVFILT_READ && k->data > 0 ? EPOLLIN : 0) | EPOLLHUP;  // a pty's master: no slave is open
	else if (k->filter == EVFILT_READ)
		e = (!eof || sock || k->data > 0 ? EPOLLIN : 0) |
		    (eof ? hup | (sock ? EPOLLRDHUP : 0) | (sock && k->fflags ? EPOLLERR : 0) : 0);
	else e = EPOLLOUT | (eof ? (sock ? hup : EPOLLERR) : 0);
	return e & (g->events | EPOLLHUP | EPOLLERR);  // HUP and ERR are always reported
}

// Has epoll instance ep (its kqueue: kq) anything to report? A kqueue also counts events whose condition has passed
// since they were queued, until someone takes them: this does. Caller holds eplock.
static int ep_ready(int kq, uint32_t ep, int depth) {
	static const struct timespec zero;
	struct kevent kev[8];
	int n = depth > 5 ? 0 : kevent(kq, NULL, 0, kev, 8, &zero), ready = 0;
	for (int i = 0; i < n; i++) {
		struct reg *g = find_reg(ep, (int)kev[i].ident);
		if (!g) continue;
		ready |= ep_events(g, &kev[i], depth) != 0;
		if (g->events & (EPOLLET | EPOLLONESHOT)) {  // it is the guest's to take: put it back
			struct reg one = *g;
			one.flt = kev[i].filter == EVFILT_READ ? 1 : 2;
			filters(&one, 0);
			filters(&one, 1);
		}
	}
	return ready;
}

int lx_epoll_ready(int g) {
	pthread_mutex_lock(&eplock);
	int r = ep_ready(lx_fd_host(g), lx_files[g].ofd, 0);
	pthread_mutex_unlock(&eplock);
	return r;
}

// A wait ended with its (small) array full: kqueue may still hold the other filter's event of an fd in it. Caller
// holds eplock.
static void other_half(uint32_t ep, struct l_epoll_event *out, int m) {
	for (int j = 0; j < m; j++) {
		struct reg *g = find_reg(ep, (int)out[j].pad);
		if (!g || g->flt != 3 || (RD(out[j].events) && out[j].events & EPOLLOUT)) continue;
		struct pollfd p = {.fd = g->fd, .events = (short)(g->events & (EPOLLIN | EPOLLOUT | EPOLLRDHUP))};  // the same bits
		if (poll(&p, 1, 0) > 0) out[j].events |= (uint32_t)lx_poll_fix(g->fd, g->kind, p.events, p.revents) & (g->events | EPOLLHUP | EPOLLERR);
	}
}

// One result per fd per wait: the READ and WRITE filters' events are OR'ed into it (kqueue returns them apart).
// What is left until `end` (monotonic). 0: nothing
static int left_until(const struct timespec *end, struct timespec *left) {
	struct timespec now;
	clock_gettime(CLOCK_MONOTONIC, &now);
	*left = (struct timespec){end->tv_sec - now.tv_sec, end->tv_nsec - now.tv_nsec};
	if (left->tv_nsec < 0) left->tv_sec--, left->tv_nsec += 1000000000;
	if (left->tv_sec < 0) { *left = (struct timespec){0, 0}; return 0; }
	return 1;
}

static long epoll_wait_(int epg, struct l_epoll_event *gout, int max, const struct timespec *ts) {
	if (max <= 0) return -22;
	struct l_epoll_event out[LX_MAXFD];  // the guest's is filled when nothing is locked any more
	if (max > LX_MAXFD) max = LX_MAXFD;
	int kq = lx_fd_host(epg);
	uint32_t ep = lx_files[epg].ofd;
	static const struct timespec zero;
	struct timespec left, end = {0, 0};
	struct lx_thread *th = lx_self();
	if (ts && (th->restarted == 22 || th->restarted == 441)) {  // made again: until the same deadline
		end = th->deadline;
		left_until(&end, &left);
		ts = &left;
	} else if (ts) {
		clock_gettime(CLOCK_MONOTONIC, &end);
		end.tv_sec += ts->tv_sec < 1000000000 ? ts->tv_sec : 1000000000;
		end.tv_nsec += ts->tv_nsec;
		if (end.tv_nsec >= 1000000000) end.tv_sec++, end.tv_nsec -= 1000000000;
		th->deadline = end;
	}
	struct kevent kev[64];
	int m = 0, rounds = 0;
	for (int block = 1;;) {  // after the first batch, poll for the rest without blocking
		int want = max - m < 64 ? max - m : 64, had = m;
		int n = kevent(kq, NULL, 0, kev, want, block ? ts : &zero);
		block = 0;
		if (n < 0) {
			if (lx_strace) {
				int er = errno;
				struct stat st;
				int fs = fstat(kq, &st);
				LOG("[lxk] epoll: kevent(kq host %d) errno %d; fstat %d mode %o", kq, er, fs, fs ? 0 : (unsigned)st.st_mode);
				errno = er;
			}
			if (m) break;
			return lx_err(errno);
		}
		pthread_mutex_lock(&eplock);
		for (int i = 0; i < n; i++) {
			int fd = (int)kev[i].ident;
			struct reg *g = find_reg(ep, fd);
			if (!g) continue;  // deleted or closed since the event was queued
			uint32_t e = ep_events(g, &kev[i], 0);
			if (!e) {
				if (g->events & EPOLLONESHOT && g->events & (EPOLLIN | EPOLLOUT)) {  // it has not had its shot: on again
					struct kevent on;
					EV_SET(&on, fd, kev[i].filter, EV_ENABLE | EV_DISPATCH, 0, 0, NULL);
					kevent(kq, &on, 1, NULL, 0, NULL);
				}
				continue;
			}
			int j = 0;
			while (j < m && out[j].pad != (uint32_t)fd) j++;
			if (j == m) out[m++] = (struct l_epoll_event){0, (uint32_t)fd, g->data};
			out[j].events |= e;
			if (g->events & EPOLLONESHOT) {  // disarm the whole registration, not only the filter that fired
				for (int f = 0; f < 2; f++) {
					if (!(g->flt & 1 << f)) continue;
					struct kevent d;
					EV_SET(&d, fd, f ? EVFILT_WRITE : EVFILT_READ, EV_DISABLE, 0, 0, NULL);
					kevent(kq, &d, 1, NULL, 0, NULL);
				}
			}
		}
		if (m == max && max <= 8) other_half(ep, out, m);
		pthread_mutex_unlock(&eplock);
		// full, or everything there was: kqueue hands level-triggered events out again and again, so a batch without a
		// new fd (64 of them are ready) is the end as well
		if (m == max || (m && (n < want || m == had))) break;
		if (!m) {
			if (!n || (ts && !ts->tv_sec && !ts->tv_nsec)) break;
			// everything that fired was filtered away: go on waiting for what is left of the timeout
			if (rounds++) usleep(1000);
			if (ts) {
				if (!left_until(&end, &left)) break;
				ts = &left;
			}
			if (lx_signal_deliverable(lx_self()) || atomic_load(&lx_exiting)) return -4;
			block = 1;
		}
	}
	for (int j = 0; j < m; j++) out[j].pad = 0;
	return m && lx_copy(gout, out, (size_t)m * sizeof *out) ? -14 : m;
}

// ---- what a socket stands for ----
enum { TAG_EVENT = 435, TAG_TIMER, TAG_INOTIFY, TAG_SIGNAL, TAG_MQ, TAG_DEV = 450 };  // tv_usec of SO_SNDTIMEO; 434 is a pidfd, 440..443 sound

static int tag(int fd, int id, int magic) {
	struct timeval tv = {.tv_sec = id, .tv_usec = magic};
	return setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
}

static int tag_of(int host, int *id) {  // -> magic, or 0
	struct timeval tv = {0};
	socklen_t n = sizeof tv;
	if (host < 0 || getsockopt(host, SOL_SOCKET, SO_SNDTIMEO, &tv, &n) ||
	    ((tv.tv_usec < TAG_EVENT || tv.tv_usec > TAG_MQ) && tv.tv_usec != TAG_DEV)) return 0;
	*id = (int)tv.tv_sec;
	return (int)tv.tv_usec;
}
static int id_of(int host, int magic) { int id; return tag_of(host, &id) == magic ? id : -1; }

int lx_events_kind(int host) {  // lx_file.tty of an fd received over a socket
	static const int ty[] = {LX_DEV_EVENTFD, LX_DEV_TIMERFD, LX_DEV_INOTIFY, LX_DEV_SIGNALFD, LX_DEV_MQ + 2};
	int id, m = tag_of(host, &id);
	int k = m == TAG_DEV ? id : m ? ty[m - TAG_EVENT] : lx_snd_kind(host);
	return k ? k : lx_tty_kind(host);
}
// /dev/dri/card0 and /dev/input/event*: logind opens them and sends them to the compositor
void lx_dev_tag(int host, int kind) { tag(host, kind, TAG_DEV); }

// ---- eventfd and timerfd: the server side ----
// The guest holds one end of a stream socketpair that has a byte queued exactly while a read would return
// something. Requests carry that end along, so that the server can empty it under its lock. The object goes once
// every copy of the end is closed (EOF on the server's end).
enum { EV_NEW, EV_READ, EV_WRITE, EV_SETTIME, EV_GETTIME, EV_ADDWATCH, EV_RMWATCH, EV_CLOSEW,
       EV_MQOPEN, EV_MQUNLINK, EV_MQSEND, EV_MQRECV, EV_MQNOTIFY, EV_MQATTR };
struct mqmsg { struct mqmsg *next; uint32_t prio; size_t len; uint8_t d[]; };
struct obj {
	int id, kind, w;  // w: the server's end
	uint64_t count;   // eventfd
	int sema, clock;
	uint64_t interval, due;  // timerfd: period; the first expiration not read yet on its clock, 0 = disarmed
	int wall, cancel, cancelled;  // due is wall-clock time; TFD_TIMER_CANCEL_ON_SET, and it was set
	int64_t offset;               // wall clock minus monotonic when armed
	dispatch_source_t eof, timer;
	// message queue: count is its messages
	char name[256];
	int rfd, mode, notify_pid, notify_sig;  // rfd: the end to copy for mq_open, -1 once unlinked
	uint32_t uid, gid;
	int64_t maxmsg, msgsize, notify_value;
	struct mqmsg *msgs;
	uint64_t waits;  // when a blocked receiver last said so: the next message is its, without a notification
	struct obj *next;
};
static struct obj *objs;
static int next_id = 1;
static dispatch_queue_t tq;

// The clock dispatch timers run on (stops while the machine sleeps, as Linux's CLOCK_MONOTONIC does)
static uint64_t up_ns(void) { return clock_gettime_nsec_np(CLOCK_UPTIME_RAW); }

static uint64_t now_of(const struct obj *o) { return o->wall ? clock_gettime_nsec_np(CLOCK_REALTIME) : up_ns(); }
static int64_t wall_offset(void) { return (int64_t)(clock_gettime_nsec_np(CLOCK_REALTIME) - clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW)); }
static int clock_was_set(const struct obj *o) {
	int64_t d = wall_offset() - o->offset;
	return o->cancel && (d > 500000000 || d < -500000000);
}

static struct obj *obj_by(int id) {
	struct obj *o = objs;
	while (o && o->id != id) o = o->next;
	return o;
}

static void drain(int fd) {
	char b[256];
	while (fd >= 0 && recv(fd, b, sizeof b, MSG_DONTWAIT) > 0) {}
}
static void signal_(struct obj *o) { (void)!send(o->w, "", 1, MSG_DONTWAIT); }  // new data: an edge for EPOLLET

static void obj_free(struct obj *o) {  // caller holds lock
	for (struct obj **p = &objs; *p; p = &(*p)->next)
		if (*p == o) { *p = o->next; break; }
	if (o->timer) { dispatch_source_cancel(o->timer); dispatch_release(o->timer); }
	dispatch_source_cancel(o->eof);  // its cancel handler closes w
	dispatch_release(o->eof);
	for (struct mqmsg *m; (m = o->msgs);) o->msgs = m->next, free(m);
	free(o);
}

static void arm(struct obj *o, uint64_t ns) {
	uint64_t iv = o->interval < 1000000 ? 1000000 : o->interval;  // wakeups only (the count comes from the clock)
	if (o->cancel && ns > 1000000000) ns = 1000000000;                // look for a set clock
	dispatch_source_set_timer(o->timer, !ns ? DISPATCH_TIME_FOREVER : o->wall ? dispatch_walltime(NULL, (int64_t)ns)
	                                    : dispatch_time(DISPATCH_TIME_NOW, (int64_t)ns),
	                          ns && o->interval ? iv : DISPATCH_TIME_FOREVER, 0);
}

static void expired(int id) {
	pthread_mutex_lock(&lock);
	struct obj *o = obj_by(id);
	if (o && o->due) {
		uint64_t now = now_of(o);
		if (clock_was_set(o)) o->cancelled = 1, o->offset = wall_offset(), signal_(o);
		if (now >= o->due) signal_(o);
		else arm(o, o->due - now);  // early
	}
	pthread_mutex_unlock(&lock);
}

static long obj_new(int magic, uint64_t init, int sema, int *fd_out) {  // eventfd, timerfd; caller holds lock
	int sv[2], one = 1, id = next_id++;
	struct obj *o = calloc(1, sizeof *o);
	if (!o || socketpair(AF_UNIX, SOCK_STREAM, 0, sv)) { free(o); return -24; }
	fcntl(sv[0], F_SETFD, FD_CLOEXEC);
	fcntl(sv[1], F_SETFD, FD_CLOEXEC);
	setsockopt(sv[1], SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
	fcntl(sv[1], F_SETFL, O_NONBLOCK);
	if (tag(sv[0], id, magic)) { long e = lx_err(errno); close(sv[0]); close(sv[1]); free(o); return e; }
	if (!tq) tq = dispatch_queue_create("lxk.events", DISPATCH_QUEUE_SERIAL);
	o->id = id; o->kind = magic; o->w = sv[1]; o->sema = sema;
	o->rfd = -1;
	if (magic == TAG_EVENT) o->count = init;
	else if (magic == TAG_TIMER) {
		o->clock = (int)init;
		// STRICT: Darwin delays other timers by tens of ms to batch them, Linux does not. [VERIFY] on iOS
		o->timer = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, DISPATCH_TIMER_STRICT, tq);
		dispatch_source_set_event_handler(o->timer, ^{ expired(id); });
		arm(o, 0);
		dispatch_resume(o->timer);
	}
	int w = sv[1];
	o->eof = dispatch_source_create(DISPATCH_SOURCE_TYPE_READ, (uintptr_t)w, 0, tq);
	dispatch_source_set_event_handler(o->eof, ^{
		char b[64];
		ssize_t k = recv(w, b, sizeof b, MSG_DONTWAIT);
		if (k > 0 || (k < 0 && errno == EAGAIN)) return;
		pthread_mutex_lock(&lock);
		struct obj *g = obj_by(id);
		if (g) obj_free(g);
		pthread_mutex_unlock(&lock);
	});
	dispatch_source_set_cancel_handler(o->eof, ^{ close(w); });
	o->next = objs;
	objs = o;
	if (o->count) signal_(o);
	dispatch_resume(o->eof);
	*fd_out = sv[0];
	return 0;
}

struct times { uint64_t value, interval; };  // ns

static struct times times_of(const struct obj *o) {
	uint64_t now = now_of(o), v = 0;
	if (o->due > now) v = o->due - now;
	else if (o->due && o->interval) v = o->interval - (now - o->due) % o->interval;
	return (struct times){v, o->interval};
}

// EV_READ / WRITE / SETTIME / GETTIME; fd: the caller's end. Caller holds lock.
static long obj_op(struct lx_ipc *q, int fd) {
	struct obj *o = obj_by(q->id);
	if (!o) return -22;
	switch (q->op) {
	case EV_READ: {
		uint64_t v = 0;
		if (o->kind == TAG_EVENT) {
			v = o->sema && o->count ? 1 : o->count;
			o->count -= v;
			if (!o->count) drain(fd);
		} else {
			uint64_t now = now_of(o);
			if (o->cancelled || (o->due && clock_was_set(o))) {
				o->cancelled = 0, o->offset = wall_offset();
				drain(fd);
				return -125;  // ECANCELED
			}
			if (o->due && now >= o->due) {
				v = 1 + (o->interval ? (now - o->due) / o->interval : 0);
				o->due = o->interval ? o->due + v * o->interval : 0;
			}
			drain(fd);
		}
		memcpy(q->d, &v, sizeof v);
		return v ? 0 : -11;
	}
	case EV_WRITE: {
		uint64_t v = (uint64_t)q->a;
		if (o->kind != TAG_EVENT) return -22;
		if (v > UINT64_MAX - 1 - o->count) return -11;
		o->count += v;
		if (o->count) { drain(fd); signal_(o); }
		return 0;
	}
	case EV_SETTIME: case EV_GETTIME: {
		if (o->kind != TAG_TIMER) return -22;
		struct times old = times_of(o);
		memcpy(q->d, &old, sizeof old);
		if (q->op == EV_GETTIME) return 0;
		uint64_t v = (uint64_t)q->b;
		// TFD_TIMER_ABSTIME: a deadline on the timer's clock (0 REALTIME, else monotonic); a wall-clock one stays one
		o->wall = (q->a & 1) && (o->clock == 0 || o->clock == 8);
		o->cancel = o->wall && (q->a & 2);
		o->cancelled = 0;
		o->offset = wall_offset();
		if (v && (q->a & 1) && !o->wall) {
			uint64_t c = clock_gettime_nsec_np(CLOCK_MONOTONIC);
			v = v > c ? v - c : 1;
		}
		drain(fd);  // settime resets the expiration count
		o->interval = (uint64_t)q->c;
		uint64_t now = now_of(o);
		o->due = !v ? 0 : o->wall ? v : now + v;
		arm(o, !v ? 0 : !o->wall ? v : v > now ? v - now : 1);
		return 0;
	}
	}
	return -22;
}

// ---- POSIX message queues ----
// A queue is one of the server's objects (below eventfd's): its socketpair end, of which every mq_open gets a copy,
// is readable while there are messages. The server keeps one copy to hand out until mq_unlink, and drops the queue
// once all copies are closed. A descriptor's access mode and O_NONBLOCK are its lx_file.tty.
// shortcut: poll always says writable; no SIGEV_THREAD (musl wants the kernel to write to a netlink socket); no /dev/mqueue.
#define MQ_MAXMSG 10  // unprivileged limits and defaults (fs.mqueue.*)
#define MQ_MSGSIZE 8192
struct mqinfo { int64_t maxmsg, msgsize, cur; uint32_t prio, pid, sig, uid; int64_t value; };
_Static_assert(sizeof(struct mqinfo) <= sizeof ((struct lx_ipc *)0)->d, "kmsg");

// caller holds lock. name: from the caller's file
static long mq_open_(struct lx_ipc *q, const char *name, int *fd_out) {
	struct mqinfo in;
	memcpy(&in, q->d, sizeof in);
	int oflag = (int)q->a, acc = oflag & 3, n = 0;
	struct obj *o = NULL;
	for (struct obj *p = objs; p; p = p->next) {
		if (p->kind != TAG_MQ || p->rfd < 0) continue;
		n++;
		if (!strcmp(p->name, name)) o = p;
	}
	if (o) {
		if ((oflag & 0100) && (oflag & 0200)) return -17;  // O_CREAT | O_EXCL
		int bits = q->uid == o->uid ? o->mode >> 6 : q->gid == o->gid ? o->mode >> 3 : o->mode;
		if (q->uid && (((acc != 1) && !(bits & 4)) || (acc && !(bits & 2)))) return -13;
	} else {
		if (!(oflag & 0100)) return -2;
		if (!q->c) in.maxmsg = MQ_MAXMSG, in.msgsize = MQ_MSGSIZE;
		if (in.maxmsg <= 0 || in.msgsize <= 0 || in.maxmsg > (q->uid ? MQ_MAXMSG : 65536) || in.msgsize > (q->uid ? MQ_MSGSIZE : 1 << 24)) return -22;
		if (n >= 256) return -28;
		int fd;
		long e = obj_new(TAG_MQ, 0, 0, &fd);
		if (e) return e;
		o = objs;  // the newest
		o->rfd = fd;
		snprintf(o->name, sizeof o->name, "%s", name);
		o->uid = q->uid, o->gid = q->gid, o->mode = (int)q->b & 0777;
		o->maxmsg = in.maxmsg, o->msgsize = in.msgsize;
	}
	if ((*fd_out = fcntl(o->rfd, F_DUPFD_CLOEXEC, 3)) < 0) return lx_err(errno);
	return 0;
}

static long mq_unlink_(uint32_t uid, const char *name) {  // caller holds lock
	for (struct obj *o = objs; o; o = o->next)
		if (o->kind == TAG_MQ && o->rfd >= 0 && !strcmp(o->name, name)) {
			if (uid && uid != o->uid) return -13;
			close(o->rfd);
			o->rfd = -1;
			return 0;
		}
	return -2;
}

// EV_MQSEND / RECV / NOTIFY / ATTR on object o; fd: the message (send) or the caller's end (receive). *wake: a
// notification to send once the lock is dropped. Caller holds lock.
static long mq_op(struct lx_ipc *q, int fd, int *fd_out, struct mqinfo *wake) {
	struct obj *o = obj_by(q->id);
	if (!o || o->kind != TAG_MQ) return -9;
	struct mqinfo in;
	memcpy(&in, q->d, sizeof in);
	switch (q->op) {
	case EV_MQSEND: {
		size_t len = (size_t)q->b;
		if ((int64_t)len > o->msgsize) return -90;  // EMSGSIZE
		if (o->count >= (uint64_t)o->maxmsg) return -11;
		struct mqmsg *m = malloc(sizeof *m + len), **pp = &o->msgs;
		if (!m) return -12;
		if (len && pread(fd, m->d, len, 0) != (ssize_t)len) { free(m); return -5; }
		m->prio = (uint32_t)q->a, m->len = len;
		while (*pp && (*pp)->prio >= m->prio) pp = &(*pp)->next;  // highest first, in order within one
		m->next = *pp;
		*pp = m;
		if (!o->count++) {
			signal_(o);
			if (o->notify_pid && clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - o->waits > 250000000) {  // once
				*wake = (struct mqinfo){.pid = (uint32_t)o->notify_pid, .sig = (uint32_t)o->notify_sig, .value = o->notify_value,
				                        .prio = in.pid, .uid = q->uid};
				o->notify_pid = 0;
			}
		}
		return 0;
	}
	case EV_MQRECV: {  // b: 1 the caller waits if there is none, 2 it no longer does
		struct mqmsg *m = o->msgs;
		if (q->b) o->waits = q->b == 1 && !m ? clock_gettime_nsec_np(CLOCK_UPTIME_RAW) : 0;
		if (q->b == 2) return 0;
		if (q->a < o->msgsize) return -90;
		if (!m) return -11;
		int f = lx_proc_tmp();
		if (f < 0) return f;
		if (m->len && pwrite(f, m->d, m->len, 0) != (ssize_t)m->len) { close(f); return -5; }
		in = (struct mqinfo){.prio = m->prio, .cur = (int64_t)m->len};
		memcpy(q->d, &in, sizeof in);
		o->msgs = m->next;
		free(m);
		if (!--o->count) drain(fd);
		*fd_out = f;
		return 0;
	}
	case EV_MQNOTIFY:
		if (!q->c) {  // NULL sigevent: unregister one's own
			if (o->notify_pid == (int)in.pid) o->notify_pid = 0;
			return 0;
		}
		if (o->notify_pid && o->notify_pid != (int)q->b) return -16;  // EBUSY (b: a registrant found gone)
		o->notify_pid = (int)in.pid, o->notify_sig = (int)in.sig, o->notify_value = in.value;
		return 0;
	case EV_MQATTR: {
		struct mqinfo out = {o->maxmsg, o->msgsize, (int64_t)o->count, 0, 0, 0, 0, 0};
		memcpy(q->d, &out, sizeof out);
		return 0;
	}
	}
	return -22;
}

// ---- eventfd and timerfd: the caller's side ----
static long ev_new(int magic, uint64_t init, int sema, int flags, int tty) {
	struct lx_ipc q = {.op = EV_NEW, .a = magic, .b = (int64_t)init, .c = sema};
	int fd = -1;
	long r = lk_events(&q, -1, &fd);
	if (r < 0) return r;
	if (fd < 0) return -24;
	if (flags & 04000) fcntl(fd, F_SETFL, O_NONBLOCK);
	return lx_fd_install(fd, 0, -1, (flags & 02000000) != 0, tty);
}

// Sleeps up to ms or until host is readable; -EINTR if a signal or the guest's end wants the thread.
static long nap(int host, int ms) {
	if (atomic_load(&lx_exiting) || lx_signal_deliverable(lx_self())) return -4;
	struct pollfd p = {.fd = host, .events = host < 0 ? 0 : POLLIN};
	return poll(&p, 1, ms) < 0 ? lx_err(errno) : 0;
}

// read(eventfd / timerfd): the counter, or the number of expirations since the last read (u64).
long lx_counter_read(int host, void *buf, size_t n) {
	if (n < 8) return -22;
	for (;;) {
		struct lx_ipc q = {.op = EV_READ};
		int id;
		if (!tag_of(host, &id)) return -22;
		q.id = id;
		long r = lk_events(&q, host, NULL);
		if (!r) { memcpy(buf, q.d, 8); return 8; }
		if (r != -11 || (fcntl(host, F_GETFL) & O_NONBLOCK)) return r;
		if ((r = nap(host, 100))) return r;  // slices: a signal sent just before poll is not missed
	}
}

long lx_eventfd_write(int host, const void *buf, size_t n) {
	uint64_t v;
	if (n < 8) return -22;
	memcpy(&v, buf, 8);
	if (v == UINT64_MAX) return -22;
	for (;;) {
		struct lx_ipc q = {.op = EV_WRITE, .id = id_of(host, TAG_EVENT), .a = (int64_t)v};
		long r = lk_events(&q, host, NULL);
		if (!r) return 8;
		if (r != -11 || (fcntl(host, F_GETFL) & O_NONBLOCK)) return r;
		if ((r = nap(-1, 10))) return r;  // shortcut: a writer blocked on a full counter polls
	}
}

struct l_itimerspec { struct timespec interval, value; };
static uint64_t ns_of(const struct timespec *t) {  // saturating: a far deadline must not wrap
	return t->tv_sec >= 1000000000 * 4ll ? 4000000000000000000ull : (uint64_t)t->tv_sec * 1000000000ull + (uint64_t)t->tv_nsec;
}
static struct timespec ts_of(uint64_t ns) { return (struct timespec){(time_t)(ns / 1000000000ull), (long)(ns % 1000000000ull)}; }

static void put_times(struct l_itimerspec *o, const uint8_t *d) {
	struct times t;
	memcpy(&t, d, sizeof t);
	o->interval = ts_of(t.interval);
	o->value = ts_of(t.value);
}

static long timerfd_settime_(int host, int flags, const struct l_itimerspec *in, struct l_itimerspec *old) {
	if ((flags & ~3) || in->value.tv_nsec < 0 || in->value.tv_nsec >= 1000000000 || in->interval.tv_nsec < 0 ||
	    in->interval.tv_nsec >= 1000000000 || in->value.tv_sec < 0 || in->interval.tv_sec < 0) return -22;
	struct lx_ipc q = {.op = EV_SETTIME, .id = id_of(host, TAG_TIMER), .a = flags,
	                   .b = (int64_t)ns_of(&in->value), .c = (int64_t)ns_of(&in->interval)};
	long r = lk_events(&q, host, NULL);
	if (!r && old) put_times(old, q.d);
	return r;
}

// ---- signalfd ----
#define NSIGFD 16
static struct sigfd { int id, w; uint64_t mask; } sigfds[NSIGFD];  // w: our end, 0 = free

static _Atomic uint64_t watched;  // the union of the signalfds' masks: cheap when no signal is read this way

static void wake_one(struct sigfd *s) {  // readable: a byte per signal that came; caller holds lock
	if (send(s->w, "", 1, 0) < 0 && errno != EAGAIN && errno != ENOBUFS) { close(s->w); s->w = 0; }  // every copy closed
}

void lx_signalfd_wake(int sig) {  // sig just became pending
	if (!(atomic_load(&watched) >> (sig - 1) & 1)) return;
	pthread_mutex_lock(&lock);
	for (int i = 0; i < NSIGFD; i++)
		if (sigfds[i].w > 0 && sigfds[i].mask >> (sig - 1) & 1) wake_one(&sigfds[i]);
	pthread_mutex_unlock(&lock);
}

static void watch(struct sigfd *s) {  // a new mask; caller holds lock
	s->mask &= ~(1ull << 8 | 1ull << 18);  // SIGKILL, SIGSTOP
	atomic_fetch_or(&watched, s->mask);
	if (lx_signal_pending() & s->mask) wake_one(s);
}

// A datagram socketpair has no EOF: its closed peer shows as ENOTCONN. [VERIFY] on iOS.
int lx_peer_gone(int s) {
	struct sockaddr_storage a;
	socklen_t n = sizeof a;
	return getpeername(s, (struct sockaddr *)&a, &n) != 0;
}

// -> the end to install, or -errno
static long sigfd_new(uint64_t mask) {
	static int next = 1;
	pthread_mutex_lock(&lock);
	for (int k = 0; k < NSIGFD; k++)
		if (sigfds[k].w > 0 && lx_peer_gone(sigfds[k].w)) { close(sigfds[k].w); sigfds[k].w = 0; }
	int i = 0, one = 1, sv[2];
	while (i < NSIGFD && sigfds[i].w > 0) i++;
	if (i == NSIGFD || socketpair(AF_UNIX, SOCK_DGRAM, 0, sv)) { pthread_mutex_unlock(&lock); return -24; }
	setsockopt(sv[1], SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
	fcntl(sv[1], F_SETFL, O_NONBLOCK);
	fcntl(sv[1], F_SETFD, FD_CLOEXEC);
	sigfds[i] = (struct sigfd){next++, sv[1], mask};
	tag(sv[0], sigfds[i].id, TAG_SIGNAL);
	watch(&sigfds[i]);
	pthread_mutex_unlock(&lock);
	return sv[0];
}

static struct sigfd *sigfd_of(int host) {  // caller holds lock
	int id = id_of(host, TAG_SIGNAL);
	for (int i = 0; id > 0 && i < NSIGFD; i++) if (sigfds[i].w > 0 && sigfds[i].id == id) return &sigfds[i];
	return NULL;
}

static long signalfd_(int g, const uint64_t *mask, int flags) {
	uint64_t m = *mask;
	if (g >= 0) {  // update the mask of an existing one
		pthread_mutex_lock(&lock);
		struct sigfd *s = sigfd_of(lx_fd_host(g));
		if (s) s->mask = m, watch(s);
		pthread_mutex_unlock(&lock);
		return s ? g : -22;
	}
	long h = sigfd_new(m);
	if (h < 0) return h;
	if (flags & 04000) fcntl((int)h, F_SETFL, O_NONBLOCK);
	return lx_fd_install((int)h, 0, -1, (flags & 02000000) != 0, LX_DEV_SIGNALFD);
}

int lx_signalfd_save(struct lx_sfsave *out, int max) {  // by guest fd
	int n = 0;
	for (int g = 0; g < LX_MAXFD && n < max; g++) {
		if (lx_fd_tty(g) != LX_DEV_SIGNALFD) continue;
		pthread_mutex_lock(&lock);
		struct sigfd *s = sigfd_of(lx_fd_host(g));
		if (s) out[n++] = (struct lx_sfsave){.fd = g, .id = s->id, .mask = s->mask};
		pthread_mutex_unlock(&lock);
	}
	return n;
}

// A new process reads its own signals: replaces the inherited ends by ones of this process (one per instance).
void lx_signalfd_restore(const struct lx_sfsave *in, int n, const int16_t *fdfl) {
	for (int i = 0; i < n; i++) {
		int k = 0;
		while (in[k].id != in[i].id) k++;
		if (k < i) { lx_fd_dup(in[k].fd, 0, in[i].fd, fdfl[in[i].fd] & 1); continue; }
		int old = lx_fd_host(in[i].fd), fl = old < 0 ? -1 : fcntl(old, F_GETFL);
		long h = fl < 0 ? -9 : sigfd_new(in[i].mask);
		if (fl < 0) continue;  // close-on-exec, and this is an exec image
		if (h < 0) { LOG("[lxk] signalfd %d: %ld", in[i].fd, h); continue; }
		fcntl((int)h, F_SETFL, fl & O_NONBLOCK);
		lx_fd_install((int)h, 0, in[i].fd, fdfl[in[i].fd] & 1, LX_DEV_SIGNALFD);
	}
}

void lx_signalfd_recycle(void) {  // the last guest's
	for (int i = 0; i < NSIGFD; i++) if (sigfds[i].w > 0) close(sigfds[i].w), sigfds[i].w = 0;
	atomic_store(&watched, 0);
}

// read(signalfd): pending signals of the mask, a struct signalfd_siginfo each, taken from the reading thread
long lx_signalfd_read(int host, void *buf, size_t n) {
	if (n < 128) return -22;
	for (;;) {
		pthread_mutex_lock(&lock);
		struct sigfd *s = sigfd_of(host);
		uint64_t mask = s ? s->mask : 0;
		pthread_mutex_unlock(&lock);
		if (!s) return -22;
		size_t got = 0;
		struct lk_sinfo si;
		for (int sig; got + 128 <= n && (sig = lx_signal_take(mask, &si)); got += 128) {
			uint8_t *o = (uint8_t *)buf + got;
			memset(o, 0, 128);
			uint32_t v[2] = {(uint32_t)si.a, (uint32_t)(si.a >> 32)}, num = (uint32_t)sig, st = (uint32_t)si.b;
			memcpy(o, &num, 4);
			memcpy(o + 8, &si.code, 4);
			if (si.code == -2) {  // SI_TIMER: ssi_tid, ssi_overrun, ssi_int, ssi_ptr
				memcpy(o + 24, &v[0], 4); memcpy(o + 32, &v[1], 4); memcpy(o + 44, &st, 4); memcpy(o + 48, &si.b, 8);
			} else if (sig == 29 && si.code > 0 && si.code < 0x80) {  // SIGIO: ssi_band, ssi_fd
				memcpy(o + 28, &v[0], 4); memcpy(o + 20, &st, 4);
			} else {  // ssi_pid, ssi_uid, then SIGCHLD's ssi_status or the queued value
				memcpy(o + 12, &v[0], 4); memcpy(o + 16, &v[1], 4);
				if (sig == 17 && si.code > 0 && si.code < 0x80) memcpy(o + 40, &st, 4);
				else { memcpy(o + 44, &st, 4); memcpy(o + 48, &si.b, 8); }
			}
		}
		// nothing left: not readable any more. A signal that came meanwhile brought its own byte or shows here.
		if (!(lx_signal_pending() & mask)) drain(host);
		if (got) return (long)got;
		if (lx_signal_pending() & mask) continue;
		if (fcntl(host, F_GETFL) & O_NONBLOCK) return -11;
		long r = nap(host, 100);
		if (r) return r;
	}
}

// ---- inotify (instances and watches: in the server; reads: straight from the socket) ----
// An instance is a dgram socketpair (one datagram per struct inotify_event). A watch holds its file open O_EVTONLY
// on one kqueue; directories keep a listing, diffed when the directory changes to make IN_CREATE / IN_DELETE /
// IN_MOVED_FROM+TO (an inode that changed names, in any watched directory), and their files get descriptors of their
// own for IN_MODIFY / IN_ATTRIB. All pending changes are taken together under the lock, so a rename is seen whole.
// IN_CLOSE_WRITE is not a kqueue event: fd.c reports the close of a writable file (lx_inotify_closed). Without any
// watch that costs one message per such close and nothing else.
// shortcut: no IN_OPEN, IN_ACCESS, IN_CLOSE_NOWRITE (every open would have to be reported).
#define IN_MODIFY 0x2
#define IN_ATTRIB 0x4
#define IN_CLOSE_WRITE 0x8
#define IN_MOVED_FROM 0x40
#define IN_MOVED_TO 0x80
#define IN_CREATE 0x100
#define IN_DELETE 0x200
#define IN_DELETE_SELF 0x400
#define IN_MOVE_SELF 0x800
#define IN_Q_OVERFLOW 0x4000
#define IN_IGNORED 0x8000
#define IN_ONLYDIR 0x1000000
#define IN_DONT_FOLLOW 0x2000000
#define IN_MASK_CREATE 0x10000000
#define IN_MASK_ADD 0x20000000
#define IN_ISDIR 0x40000000
#define IN_ONESHOT 0x80000000u
#define NINO 128          // fs.inotify.max_user_instances
#define NWATCH 8192       // fs.inotify.max_user_watches
#define NCHILDFD 4096     // files in watched directories with a descriptor; the rest report changes at their close
#define NOTE_ALL (NOTE_WRITE | NOTE_EXTEND | NOTE_ATTRIB | NOTE_DELETE | NOTE_RENAME | NOTE_LINK)
static struct ino_inst { int id, w, nextwd, over; } inos[NINO];
struct child { ino_t ino; int dir, fifo, fd, seen; off_t size; struct timespec mt; char name[256]; };
struct watch {
	int inst, wd, dir, fd; uint32_t mask; dev_t dev; ino_t ino; struct timespec mt;
	struct child *c; int nc;
	unsigned long pending;  // NOTE_* of the batch being worked on
};
static struct watch **watches;  // NWATCH slots, NULL = free
static int ik = -1, nwatches, nchildfd, nover, wtop;  // wtop: the slots from here on are free
static uint32_t cookie;
// A change in a large directory costs a listing of it, and every new file is two of them (made, closed). While one is
// being filled (an archive unpacked into a folder that a file manager shows) that must not take the server's time from
// everybody: after a costly look the next waits four times as long, and the closes meanwhile are kept for it.
static uint64_t in_rest;  // no look before this (mono ns)
static struct late { dev_t dev; ino_t ino; } *late;
static int nlate, caplate;

// -> 1 if delivered
static int in_send(struct ino_inst *i, int wd, uint32_t mask, uint32_t ck, const char *name) {
	struct { int32_t wd; uint32_t mask, cookie, len; char name[256 + 16]; } e = {wd, mask, ck, 0, {0}};
	if (name) { size_t n = strlen(name); e.len = (uint32_t)((n + 16) & ~15ul); memcpy(e.name, name, n); }
	return send(i->w, &e, 16 + e.len, 0) >= 0;
}
static void in_overflow(struct ino_inst *i) {  // tell, once there is room again
	if (i->over && in_send(i, -1, IN_Q_OVERFLOW, 0, NULL)) i->over = 0, nover--;
}
static void in_emit(struct watch *w, uint32_t mask, uint32_t ck, const char *name) {  // caller holds lock
	if (!(mask & (w->mask | IN_IGNORED)) || (w->mask & IN_IGNORED)) return;
	struct ino_inst *i = &inos[w->inst];
	in_overflow(i);
	if (!i->over && !in_send(i, w->wd, mask, ck, name) && (errno == ENOBUFS || errno == EAGAIN)) i->over = 1, nover++;
	if (w->mask & IN_ONESHOT && !(mask & IN_IGNORED)) {  // one event, then gone
		in_send(i, w->wd, IN_IGNORED, 0, NULL);
		w->mask = IN_IGNORED;  // nothing more; freed after the batch
	}
}

static int in_watch_fd(int fd, int wi) {
	struct kevent ev;
	EV_SET(&ev, fd, EVFILT_VNODE, EV_ADD | EV_CLEAR, NOTE_ALL, 0, (void *)(intptr_t)wi);
	return kevent(ik, &ev, 1, NULL, 0, NULL);
}

static void child_open(struct watch *w, int wi, struct child *c) {  // caller holds lock
	c->fd = -1;
	if (c->dir || c->fifo || !(w->mask & (IN_MODIFY | IN_ATTRIB)) || nchildfd >= NCHILDFD) return;  // (a FIFO would have a reader)
	int fd = openat(w->fd, c->name, O_EVTONLY | O_NONBLOCK | O_CLOEXEC | O_SYMLINK);
	if (fd < 0) return;
	if (in_watch_fd(fd, wi)) { close(fd); return; }
	c->fd = fd;
	nchildfd++;
}
static void child_close(struct child *c) { if (c->fd >= 0) { close(c->fd); c->fd = -1; nchildfd--; } }
static void child_look(int dirfd, struct child *c) {  // what a later close compares with
	struct stat st;
	if (fstatat(dirfd, c->name, &st, AT_SYMLINK_NOFOLLOW)) return;
	c->size = st.st_size;
	c->mt = st.st_mtimespec;
}

static void in_free(int wi) {  // caller holds lock
	struct watch *w = watches[wi];
	for (int i = 0; i < w->nc; i++) child_close(&w->c[i]);
	free(w->c);
	close(w->fd);
	free(w);
	watches[wi] = NULL;
	nwatches--;
	while (wtop && !watches[wtop - 1]) wtop--;
}
static void in_remove(int wi) { in_emit(watches[wi], IN_IGNORED, 0, NULL); in_free(wi); }

// The names in directory fd (none once it is deleted) -> count
static int scan(int dirfd, struct child **out) {
	int fd = openat(dirfd, ".", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	DIR *d = fd < 0 ? NULL : fdopendir(fd);
	*out = NULL;
	if (!d) { if (fd >= 0) close(fd); return 0; }
	int n = 0, cap = 0;
	struct child *c = NULL;
	struct dirent *de;
	while ((de = readdir(d))) {
		if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, "..")) continue;
		if (n == cap) c = realloc(c, (size_t)(cap = cap ? cap * 2 : 16) * sizeof *c);
		c[n] = (struct child){.ino = de->d_ino, .dir = de->d_type == DT_DIR, .fifo = de->d_type == DT_FIFO, .fd = -1};
		snprintf(c[n++].name, sizeof c->name, "%s", de->d_name);
	}
	closedir(d);
	*out = c;
	return n;
}

static int by_name_cmp(const void *a, const void *b) { return strcmp(((const struct child *)a)->name, ((const struct child *)b)->name); }

// What a batch found gone from and new in directories
struct delta { int wi, isdir, added, done; ino_t ino; char name[256]; };
struct deltas { struct delta *d; int n, cap; };
static void delta_add(struct deltas *l, int wi, int added, const struct child *c) {
	if (l->n == l->cap) l->d = realloc(l->d, (size_t)(l->cap = l->cap ? l->cap * 2 : 16) * sizeof *l->d);
	struct delta *d = &l->d[l->n++];
	*d = (struct delta){.wi = wi, .isdir = c->dir, .added = added, .ino = c->ino};
	memcpy(d->name, c->name, sizeof d->name);
}

static void rescan(int wi, struct deltas *l) {  // caller holds lock
	struct watch *w = watches[wi];
	struct stat st;
	if (!fstat(w->fd, &st)) w->mt = st.st_mtimespec;
	struct child *nc;
	int n = scan(w->fd, &nc);
	qsort(nc, (size_t)n, sizeof *nc, by_name_cmp);
	int i = 0, j = 0;
	while (i < w->nc || j < n) {  // both sorted by name
		int k = i == w->nc ? 1 : j == n ? -1 : strcmp(w->c[i].name, nc[j].name);
		if (!k && w->c[i].ino == nc[j].ino) {
			nc[j].fd = w->c[i].fd, nc[j].size = w->c[i].size, nc[j].mt = w->c[i].mt;
			w->c[i].fd = -1;
			i++, j++;
			continue;
		}
		if (k <= 0) { delta_add(l, wi, 0, &w->c[i]); child_close(&w->c[i]); i++; }
		if (k >= 0) {
			child_open(w, wi, &nc[j]);  // before IN_CREATE: a guest that writes right after seeing it must get IN_MODIFY
			child_look(w->fd, &nc[j]);
			delta_add(l, wi, 1, &nc[j]);
			j++;
		}
	}
	free(w->c);
	w->c = nc; w->nc = n;
}

static int has_name(const struct watch *w, const char *name) {
	struct child key;
	snprintf(key.name, sizeof key.name, "%s", name);
	return bsearch(&key, w->c, (size_t)w->nc, sizeof *w->c, by_name_cmp) != NULL;
}

// Removals and additions of the same inode are a move: one cookie, FROM then TO
static void in_report(struct deltas *l) {
	for (int i = 0; i < l->n; i++) {
		struct delta *d = &l->d[i];
		if (d->added || d->done) continue;
		uint32_t ck = 0;
		for (int j = 0; j < l->n && !ck; j++) if (l->d[j].added && !l->d[j].done && l->d[j].ino == d->ino) ck = ++cookie;
		if (ck) {
			for (int k = i; k < l->n; k++) {
				struct delta *e = &l->d[k];
				if (e->added || e->done || e->ino != d->ino || !watches[e->wi]) continue;
				in_emit(watches[e->wi], IN_MOVED_FROM | (e->isdir ? IN_ISDIR : 0), ck, e->name);
				e->done = 1;
			}
			for (int k = 0; k < l->n; k++) {
				struct delta *e = &l->d[k];
				if (!e->added || e->done || e->ino != d->ino || !watches[e->wi]) continue;
				in_emit(watches[e->wi], IN_MOVED_TO | (e->isdir ? IN_ISDIR : 0), ck, e->name);
				e->done = 1;
			}
		} else if (watches[d->wi] && !has_name(watches[d->wi], d->name)) {  // (a name taken over: Linux says nothing)
			in_emit(watches[d->wi], IN_DELETE | (d->isdir ? IN_ISDIR : 0), 0, d->name);
		}
	}
	for (int i = 0; i < l->n; i++) {
		struct delta *d = &l->d[i];
		if (!d->added || d->done || !watches[d->wi]) continue;
		in_emit(watches[d->wi], IN_CREATE | (d->isdir ? IN_ISDIR : 0), 0, d->name);
		struct child key;
		snprintf(key.name, sizeof key.name, "%s", d->name);
		struct watch *w = watches[d->wi];
		struct child *c = bsearch(&key, w->c, (size_t)w->nc, sizeof *w->c, by_name_cmp);
		if (c && !c->dir && c->size) in_emit(w, IN_MODIFY, 0, d->name);  // written before we looked
	}
}

// Takes every pending kqueue event and reports it. Caller holds lock.
static void in_process(void) {
	static const struct timespec zero;
	uint64_t t0 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
	struct kevent ev[64];
	struct deltas l = {0};
	int n;
	while (ik >= 0 && (n = kevent(ik, NULL, 0, ev, 64, &zero)) > 0) {
		for (int e = 0; e < n; e++) {
			int wi = (int)(intptr_t)ev[e].udata, fd = (int)ev[e].ident;
			struct watch *w = wi >= 0 && wi < NWATCH ? watches[wi] : NULL;
			if (!w) continue;
			if (fd == w->fd) { w->pending |= ev[e].fflags; continue; }
			for (int i = 0; i < w->nc; i++) {
				struct child *c = &w->c[i];
				if (c->fd != fd) continue;
				if (ev[e].fflags & (NOTE_WRITE | NOTE_EXTEND)) { in_emit(w, IN_MODIFY, 0, c->name); child_look(w->fd, c); }
				if (ev[e].fflags & NOTE_ATTRIB) in_emit(w, IN_ATTRIB, 0, c->name);
				break;
			}
		}
		if (n < 64) break;
	}
	int gone = 0;
	for (int i = 0; i < wtop; i++) {
		struct watch *w = watches[i];
		if (!w || !w->pending || !w->dir) continue;
		if (w->pending & (NOTE_WRITE | NOTE_LINK | NOTE_DELETE)) rescan(i, &l);
	}
	for (int i = 0; i < l.n; i++) gone |= !l.d[i].added;
	for (int i = 0; gone && i < wtop; i++) {  // something left: a directory it may have gone to, not yet looked at
		struct watch *w = watches[i];
		struct stat st;
		if (!w || !w->dir || w->pending & (NOTE_WRITE | NOTE_LINK | NOTE_DELETE) || fstat(w->fd, &st)) continue;
		if (st.st_mtimespec.tv_sec != w->mt.tv_sec || st.st_mtimespec.tv_nsec != w->mt.tv_nsec) rescan(i, &l);
	}
	in_report(&l);
	free(l.d);
	for (int i = 0; i < wtop; i++) {
		struct watch *w = watches[i];
		if (!w) continue;
		unsigned long fl = w->pending;
		w->pending = 0;
		uint32_t isdir = w->dir ? IN_ISDIR : 0;
		struct stat st;
		if (!w->dir && (fl & (NOTE_WRITE | NOTE_EXTEND))) in_emit(w, IN_MODIFY, 0, NULL);
		if (fl & NOTE_ATTRIB) in_emit(w, IN_ATTRIB | isdir, 0, NULL);
		if (fl & NOTE_RENAME) in_emit(w, IN_MOVE_SELF | isdir, 0, NULL);
		if ((fl & NOTE_DELETE) && (fstat(w->fd, &st) || w->dir || !st.st_nlink)) {
			in_emit(w, IN_DELETE_SELF | isdir, 0, NULL);
			if (!(w->mask & IN_IGNORED)) { in_remove(i); continue; }
		}
		if (w->mask & IN_IGNORED) in_free(i);  // IN_ONESHOT
	}
	uint64_t t = clock_gettime_nsec_np(CLOCK_UPTIME_RAW), took = t - t0;
	if (took > 500000) in_rest = t + (took < 50000000 ? took * 4 : 200000000);
}
static void in_wrote(dev_t dev, ino_t ino);
static void in_late(void) {  // the closes kept, after a look
	for (int i = 0; i < nlate; i++) in_wrote(late[i].dev, late[i].ino);
	nlate = 0;
}

static void *in_main(void *arg) {
	(void)arg;
	for (;;) {
		struct pollfd p = {.fd = ik, .events = POLLIN};
		int v = poll(&p, 1, __atomic_load_n(&nover, __ATOMIC_RELAXED) ? 10 : -1);
		if (v > 0) usleep(1000);  // the other half of a rename, a burst of writes
		pthread_mutex_lock(&lock);
		for (uint64_t now; v > 0 && (now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW)) < in_rest;) {
			useconds_t us = (useconds_t)((in_rest - now) / 1000) + 1;
			pthread_mutex_unlock(&lock);
			usleep(us);
			pthread_mutex_lock(&lock);
		}
		if (v > 0) {
			in_process();
			in_late();
		}
		for (int i = 0; i < NINO; i++) if (inos[i].w > 0) in_overflow(&inos[i]);
		pthread_mutex_unlock(&lock);
	}
	return NULL;
}

// A writable file was closed. Caller holds lock.
static void in_closed(dev_t dev, ino_t ino) {
	if (!nwatches) return;
	if (clock_gettime_nsec_np(CLOCK_UPTIME_RAW) < in_rest) {  // for in_main, which the write or the new name wakes
		if (nlate == caplate) {
			struct late *n = realloc(late, (size_t)(caplate + 256) * sizeof *n);
			if (!n) return;
			late = n, caplate += 256;
		}
		late[nlate++] = (struct late){dev, ino};
		struct kevent wake;  // ... or not (opened for writing and closed as it was)
		EV_SET(&wake, 1, EVFILT_USER, EV_ADD | EV_ONESHOT, NOTE_TRIGGER, 0, (void *)(intptr_t)-1);
		kevent(ik, &wake, 1, NULL, 0, NULL);
		return;
	}
	in_process();  // what was written comes before its close
	in_late();
	in_wrote(dev, ino);
}
static void in_wrote(dev_t dev, ino_t ino) {
	for (int i = 0; i < wtop; i++) {
		struct watch *w = watches[i];
		if (!w || w->dev != dev) continue;
		if (w->ino == ino && !w->dir) in_emit(w, IN_CLOSE_WRITE, 0, NULL);
		for (int k = 0; w->dir && k < w->nc; k++) {
			struct child *c = &w->c[k];
			if (c->ino != ino) continue;
			if (c->fd < 0) {  // no descriptor of its own: did it change?
				off_t size = c->size;
				struct timespec mt = c->mt;
				child_look(w->fd, c);
				if (c->size != size || c->mt.tv_nsec != mt.tv_nsec || c->mt.tv_sec != mt.tv_sec) in_emit(w, IN_MODIFY, 0, c->name);
			}
			in_emit(w, IN_CLOSE_WRITE, 0, c->name);
		}
		if (w->mask & IN_IGNORED) in_free(i);
	}
}

static int inst_of(int id) {  // caller holds lock
	for (int i = 0; i < NINO; i++) if (inos[i].w > 0 && inos[i].id == id) return i;
	return -1;
}

static void inotify_gc(void) {  // instances nothing holds any more; caller holds lock
	for (int i = 0; i < NINO; i++) {
		if (inos[i].w <= 0 || !lx_peer_gone(inos[i].w)) continue;
		for (int j = 0; j < wtop; j++) if (watches[j] && watches[j]->inst == i) in_free(j);
		close(inos[i].w);
		if (inos[i].over) nover--;
		inos[i] = (struct ino_inst){0};
	}
}

static long inotify_new(int *fd_out) {  // caller holds lock
	int sv[2], one = 1, big = 512 << 10, i = 0;
	inotify_gc();
	while (i < NINO && inos[i].w > 0) i++;
	if (i == NINO) return -24;
	if (ik < 0) {
		struct rlimit rl;  // every watch is a descriptor of this process
		if (!getrlimit(RLIMIT_NOFILE, &rl) && rl.rlim_cur < NWATCH + NCHILDFD) {
			rl.rlim_cur = rl.rlim_max < 10240 ? rl.rlim_max : 10240;
			setrlimit(RLIMIT_NOFILE, &rl);
		}
		watches = calloc(NWATCH, sizeof *watches);
		pthread_t th;
		pthread_attr_t at;
		pthread_attr_init(&at);
		pthread_attr_setdetachstate(&at, PTHREAD_CREATE_DETACHED);
		if (watches && (ik = kqueue()) >= 0) pthread_create(&th, &at, in_main, NULL);
		pthread_attr_destroy(&at);
		if (ik < 0) return -12;
	}
	if (socketpair(AF_UNIX, SOCK_DGRAM, 0, sv)) return -24;
	setsockopt(sv[1], SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
	setsockopt(sv[1], SOL_SOCKET, SO_SNDBUF, &big, sizeof big);
	setsockopt(sv[0], SOL_SOCKET, SO_RCVBUF, &big, sizeof big);
	fcntl(sv[1], F_SETFL, O_NONBLOCK);
	fcntl(sv[0], F_SETFD, FD_CLOEXEC);
	fcntl(sv[1], F_SETFD, FD_CLOEXEC);
	int id = next_id++;
	tag(sv[0], id, TAG_INOTIFY);
	inos[i] = (struct ino_inst){id, sv[1], 0, 0};
	*fd_out = sv[0];
	return 0;
}

// hp: the host path, resolved and checked by the caller
static long inotify_add_(int id, const char *hp, uint32_t mask) {  // caller holds lock
	int in = inst_of(id), free_ = -1;
	if (in < 0) return -22;
	int fd = open(hp, O_EVTONLY | O_NONBLOCK | O_CLOEXEC | (mask & IN_DONT_FOLLOW ? O_SYMLINK : 0));  // (nonblocking: FIFOs)
	if (fd < 0) return lx_err(errno);
	struct stat st;
	if (fstat(fd, &st)) { close(fd); return -5; }
	for (int pass = 0; pass < 2 && free_ < 0; pass++) {
		if (pass) inotify_gc();
		for (int i = 0; i < wtop; i++) {
			struct watch *w = watches[i];
			if (!w) { if (free_ < 0) free_ = i; continue; }
			if (w->inst != in || w->dev != st.st_dev || w->ino != st.st_ino) continue;
			close(fd);
			if (mask & IN_MASK_CREATE) return -17;
			w->mask = (mask & IN_MASK_ADD ? w->mask : 0) | (mask & (0xfff | IN_ONESHOT));
			return w->wd;
		}
		if (free_ < 0 && wtop < NWATCH) free_ = wtop;
	}
	struct watch *w = free_ < 0 ? NULL : calloc(1, sizeof *w);
	if (!w) { close(fd); return -28; }  // ENOSPC: out of watches, as Linux at max_user_watches
	*w = (struct watch){.inst = in, .dir = S_ISDIR(st.st_mode), .fd = fd, .mask = mask & (0xfff | IN_ONESHOT),
	                    .dev = st.st_dev, .ino = st.st_ino, .mt = st.st_mtimespec};
	if (in_watch_fd(fd, free_)) { long e = lx_err(errno); close(fd); free(w); return e == -24 ? -28 : e; }
	watches[free_] = w;
	nwatches++;
	if (free_ >= wtop) wtop = free_ + 1;
	if (w->dir) {
		w->nc = scan(fd, &w->c);
		qsort(w->c, (size_t)w->nc, sizeof *w->c, by_name_cmp);
		for (int j = 0; j < w->nc; j++) child_open(w, free_, &w->c[j]), child_look(fd, &w->c[j]);
	}
	return w->wd = ++inos[in].nextwd;
}

static long inotify_rm_(int id, int wd) {  // caller holds lock
	int in = inst_of(id);
	for (int i = 0; in >= 0 && i < wtop; i++)
		if (watches[i] && watches[i]->inst == in && watches[i]->wd == wd) { in_remove(i); return 0; }
	return -22;
}

// K_EVENTS, in the server
long lx_events_server(struct lx_ipc *q, int fd_in, int *fd_out) {
	long r = -22;
	char path[1024];
	struct mqinfo wake = {0};
	if (q->op == EV_MQNOTIFY) {  // asked outside the lock: the kernel's own comes before this one (signal delivery)
		pthread_mutex_lock(&lock);
		struct obj *o = obj_by(q->id);
		int pid = o ? o->notify_pid : 0;
		pthread_mutex_unlock(&lock);
		q->b = pid && lk_getpgid(pid) < 0 ? pid : 0;
	}
	pthread_mutex_lock(&lock);
	switch (q->op) {
	case EV_NEW: r = q->a == TAG_INOTIFY ? inotify_new(fd_out) : obj_new((int)q->a, (uint64_t)q->b, (int)q->c, fd_out); break;
	case EV_ADDWATCH: {  // the path comes in a file
		ssize_t k = pread(fd_in, path, sizeof path - 1, 0);
		if (k > 0) { path[k] = 0; r = inotify_add_(q->id, path, (uint32_t)q->a); }
		break;
	}
	case EV_RMWATCH: r = inotify_rm_(q->id, (int)q->a); break;
	case EV_CLOSEW: in_closed((dev_t)q->a, (ino_t)q->b); r = 0; break;
	case EV_MQOPEN: case EV_MQUNLINK: {
		char name[257] = {0};
		if (pread(fd_in, name, 256, 0) > 0) r = q->op == EV_MQOPEN ? mq_open_(q, name, fd_out) : mq_unlink_(q->uid, name);
		break;
	}
	case EV_MQSEND: case EV_MQRECV: case EV_MQNOTIFY: case EV_MQATTR: r = mq_op(q, fd_in, fd_out, &wake); break;
	default: r = obj_op(q, fd_in);
	}
	pthread_mutex_unlock(&lock);
	if (wake.pid && wake.sig) {  // mq_notify: SI_MESGQ from the sender, with the registered value
		struct lk_sinfo si = {.code = -3, .a = wake.prio | (uint64_t)wake.uid << 32, .b = (uint64_t)wake.value};
		lk_sigqueue((int)wake.pid, (int)wake.sig, &si);
	}
	return r;
}

static long inotify_add_call(int host, const char *gpath, uint32_t mask) {
	char hp[1024];
	struct stat st;
	// IN_EXCL_UNLINK needs nothing: an unlinked file is no longer watched through its directory
	long e = mask & IN_DONT_FOLLOW ? lx_path_nofollow(-100, gpath, hp, sizeof hp) : lx_path(-100, gpath, hp, sizeof hp);
	if (e) return e;
	if (mask & IN_DONT_FOLLOW ? lstat(hp, &st) : stat(hp, &st)) return lx_err(errno);
	if (!S_ISLNK(st.st_mode) && (e = lx_may_path(hp, 4))) return e;
	if ((mask & IN_ONLYDIR) && !S_ISDIR(st.st_mode)) return -20;
	if ((mask & IN_MASK_ADD) && (mask & IN_MASK_CREATE)) return -22;
	int id = id_of(host, TAG_INOTIFY);
	if (!(mask & 0xfff) || id < 0) return -22;
	int fd = lx_proc_tmp();
	if (fd < 0) return fd;
	struct lx_ipc q = {.op = EV_ADDWATCH, .id = id, .a = mask};
	e = pwrite(fd, hp, strlen(hp), 0) == (ssize_t)strlen(hp) ? lk_events(&q, fd, NULL) : -28;
	close(fd);
	return e;
}

// The last descriptor of a writable regular file is going (fd.c, its lock held): tell the watches
void lx_inotify_closed(int host) {
	struct stat st;
	int fl = fcntl(host, F_GETFL);
	if (fl < 0 || (fl & O_ACCMODE) == O_RDONLY || fstat(host, &st) || !S_ISREG(st.st_mode) || !st.st_nlink) return;
	struct lx_ipc q = {.op = EV_CLOSEW, .a = (int64_t)st.st_dev, .b = (int64_t)st.st_ino};
	lk_events_post(&q);
}

// read(inotify): whole events, as many as fit; EINVAL if the first one does not.
long lx_inotify_read(int host, void *buf, size_t n) {
	char e[16 + 256 + 16];
	for (size_t got = 0;;) {
		ssize_t k = recv(host, e, sizeof e, MSG_PEEK | (got ? MSG_DONTWAIT : 0));  // the first blocks unless O_NONBLOCK
		if (k <= 0) return got ? (long)got : k ? lx_err(errno) : 0;
		if ((size_t)k > n - got) return got ? (long)got : -22;
		k = recv(host, (char *)buf + got, n - got, MSG_DONTWAIT);
		if (k > 0) got += (size_t)k;  // (else another thread took it)
		else if (k < 0 && errno == EFAULT) return got ? (long)got : -14;
	}
}

// ---- O_ASYNC (SIGIO) ----
// The owner, signal and flag belong to the open file: an entry here that dups of the fd point to. The process that
// set them watches its fd with a kqueue on one thread and sends the signals; nothing exists until one asks.
// shortcut: the watching process's copy only: once it has closed the file (or exited), others that share it get no
// signals, unless they are the owner (fork and exec images of the owner watch for themselves).
enum { OWN_TID, OWN_PID, OWN_PGRP };
#define NAIO 32
static struct aio { int on, type, pid, sig, skip; } aios[NAIO];  // skip: bytes there when watching began, -1: none
static int akq = -1;
static pthread_mutex_t aiolock = PTHREAD_MUTEX_INITIALIZER;

static struct aio *aio_of(int g) { int i = g >= 0 && g < LX_MAXFD ? lx_files[g].aio : 0; return i ? &aios[i - 1] : NULL; }

static struct aio *aio_new(int g) {
	struct aio *a = aio_of(g);
	if (a) return a;
	for (int i = 0; i < NAIO; i++) {
		int used = 0;
		for (int f = 0; f < LX_MAXFD && !used; f++) used = lx_files[f].host >= 0 && lx_files[f].aio == i + 1;
		if (used) continue;
		aios[i] = (struct aio){.skip = -1, .type = OWN_PID};
		lx_files[g].aio = i + 1;
		return &aios[i];
	}
	return NULL;  // shortcut: 32 such files per process
}

static void aio_send(struct aio a, int fd, int code, int band) {
	int sig = a.sig ? a.sig : 29;  // SIGIO; only with F_SETSIG does the siginfo name the fd
	struct lk_sinfo si = {.code = a.sig ? code : 0x80, .a = a.sig ? (uint32_t)band : 0, .b = a.sig ? (uint32_t)fd : 0};
	struct lx_thread *t = a.type == OWN_TID ? lx_find_thread(a.pid) : NULL;
	if (t) lx_signal_send(t, sig, &si);
	else if (a.type != OWN_PGRP && a.pid == lx_pid) lx_signal_send(NULL, sig, &si);
	else lk_sigqueue(a.type == OWN_PGRP ? -a.pid : a.pid, sig, &si);
}

static void *aio_main(void *arg) {
	(void)arg;
	for (;;) {
		struct kevent ev;
		if (kevent(akq, NULL, 0, &ev, 1, NULL) < 1) continue;
		int i = (int)(intptr_t)ev.udata, fd = -1;
		for (int f = 0; f < LX_MAXFD && fd < 0; f++)
			if (lx_files[f].host == (int)ev.ident && lx_files[f].aio == i + 1) fd = f;
		if (fd < 0) continue;
		pthread_mutex_lock(&aiolock);
		struct aio a = aios[i];
		if (ev.filter == EVFILT_READ) aios[i].skip = -1;
		pthread_mutex_unlock(&aiolock);
		if (!a.on || !a.pid) continue;
		if (ev.filter == EVFILT_WRITE) aio_send(a, fd, 2 /* POLL_OUT */, 0x304);
		else if (ev.flags & EV_EOF) aio_send(a, fd, 6 /* POLL_HUP */, 0x18);
		else if (a.skip < 0 || ev.data > a.skip) aio_send(a, fd, 1 /* POLL_IN */, 0x41);
	}
	return NULL;
}

// Watches guest fd g for input, if its entry wants signals.
static void aio_arm(int g) {
	struct aio *a = aio_of(g);
	int h = lx_fd_host(g);
	if (!a || h < 0 || !a->on || !a->pid) return;
	pthread_mutex_lock(&aiolock);
	if (akq < 0 && (akq = kqueue()) >= 0) {
		pthread_t th;
		pthread_attr_t at;
		pthread_attr_init(&at);
		pthread_attr_setdetachstate(&at, PTHREAD_CREATE_DETACHED);
		if (pthread_create(&th, &at, aio_main, NULL)) close(akq), akq = -1;
		pthread_attr_destroy(&at);
	}
	int n = 0;
	a->skip = ioctl(h, FIONREAD, &n) || !n ? -1 : n;  // what is there already is no news
	struct kevent ev;
	EV_SET(&ev, h, EVFILT_READ, EV_ADD | EV_CLEAR, 0, 0, (void *)(intptr_t)(a - aios));
	kevent(akq, &ev, 1, NULL, 0, NULL);
	pthread_mutex_unlock(&aiolock);
}

static void aio_disarm(int g) {
	int i = lx_files[g].aio;
	for (int f = 0; akq >= 0 && i && f < LX_MAXFD; f++) {
		if (lx_files[f].host < 0 || lx_files[f].aio != i) continue;
		struct kevent ev;
		EV_SET(&ev, lx_files[f].host, EVFILT_READ, EV_DELETE, 0, 0, NULL);
		kevent(akq, &ev, 1, NULL, 0, NULL);
		EV_SET(&ev, lx_files[f].host, EVFILT_WRITE, EV_DELETE, 0, 0, NULL);
		kevent(akq, &ev, 1, NULL, 0, NULL);
	}
}

void lx_aio_full(int g) {
	struct aio *a = aio_of(g);
	if (!a || akq < 0 || !a->on || !a->pid) return;
	struct kevent ev;
	EV_SET(&ev, lx_fd_host(g), EVFILT_WRITE, EV_ADD | EV_ONESHOT, 0, 0, (void *)(intptr_t)(a - aios));
	kevent(akq, &ev, 1, NULL, 0, NULL);
}

void lx_aio_closing(struct lx_file *f) {  // its knotes go with the fd; watch a dup of it instead
	int g = (int)(f - lx_files), i = f->aio;
	for (int k = 0; k < LX_MAXFD; k++)
		if (k != g && lx_files[k].host >= 0 && lx_files[k].aio == i) { aio_arm(k); return; }
}

int lx_aio_on(int g) { struct aio *a = aio_of(g); return a && a->on; }

long lx_aio_set(int g, int on) {
	struct stat st;
	int h = lx_fd_host(g);
	if (h < 0) return -9;
	if (fstat(h, &st) || !(S_ISSOCK(st.st_mode) || S_ISFIFO(st.st_mode))) return -25;
	struct aio *a = on ? aio_new(g) : aio_of(g);
	if (!a) return on ? -12 : 0;
	if (a->on == !!on) return 0;
	a->on = !!on;
	if (on) aio_arm(g);
	else aio_disarm(g);
	return 0;
}

static long aio_owner(int g, int type, int pid) {
	if (pid && type != OWN_PGRP && !lx_find_thread(pid) && lk_getpgid(pid) < 0) return -3;
	struct aio *a = aio_new(g);
	if (!a) return -12;
	pthread_mutex_lock(&aiolock);
	int had = a->pid;
	a->type = type, a->pid = pid;
	pthread_mutex_unlock(&aiolock);
	if (!had) aio_arm(g);
	return 0;
}

long lx_aio_fcntl(int g, int cmd, uint64_t arg) {
	struct aio *a = aio_of(g);
	switch (cmd) {
	case 8: {  // F_SETOWN: a pid, or -pgrp
		int v = (int)arg;
		if (v == INT32_MIN) return -22;
		return aio_owner(g, v < 0 ? OWN_PGRP : OWN_PID, v < 0 ? -v : v);
	}
	case 9: return !a ? 0 : a->type == OWN_PGRP ? -a->pid : a->pid;  // F_GETOWN
	case 10: {  // F_SETSIG
		if (arg > 64) return -22;
		if (!(a = aio_new(g))) return -12;
		a->sig = (int)arg;
		return 0;
	}
	case 11: return a ? a->sig : 0;
	case 15: case 16: {  // F_SETOWN_EX, F_GETOWN_EX: struct f_owner_ex {type, pid}
		int32_t *o = (int32_t *)arg;
		if (!o) return -14;
		if (cmd == 16) { o[0] = a ? a->type : OWN_TID; o[1] = a ? a->pid : 0; return 0; }
		if (o[0] < OWN_TID || o[0] > OWN_PGRP || o[1] < 0) return -22;
		return aio_owner(g, o[0], o[1]);
	}
	}
	return -22;
}

int lx_aio_save(struct lx_aiosave *out, int max) {
	int n = 0;
	for (int g = 0; g < LX_MAXFD && n < max; g++) {
		struct aio *a = lx_fd_host(g) >= 0 ? aio_of(g) : NULL;
		if (a) out[n++] = (struct lx_aiosave){g, lx_files[g].aio, a->type, a->pid, a->sig, a->on};
	}
	return n;
}

// A new process: it keeps what F_GETOWN and F_GETFL show, and watches only the files it owns itself.
void lx_aio_restore(const struct lx_aiosave *in, int n) {
	// a reused host process keeps the kqueue and its thread: the last guest's knotes went with its fds
	memset(aios, 0, sizeof aios);
	for (int i = 0; i < n; i++) {
		if (lx_fd_host(in[i].fd) < 0 || in[i].id < 1 || in[i].id > NAIO) continue;
		lx_files[in[i].fd].aio = in[i].id;
		aios[in[i].id - 1] = (struct aio){in[i].on, in[i].type, in[i].pid, in[i].sig, -1};
		if (in[i].pid == lx_pid && in[i].type != OWN_PGRP) aio_arm(in[i].fd);
	}
}

// ---- message queues: the caller's side ----
static int mq_fd(int g, int *acc, int *nb) {  // -> host fd, or -EBADF
	int ty = lx_fd_tty(g) - LX_DEV_MQ, h = lx_fd_host(g);
	if (h < 0 || ty < 0 || ty > 5) return -9;
	*acc = ty % 3, *nb = ty / 3;
	return h;
}

// A request with `n` bytes passed in a file
static long mq_call(struct lx_ipc *q, const void *data, size_t n, int *fd_out) {
	int fd = lx_proc_tmp();
	if (fd < 0) return fd;
	long e = !n || pwrite(fd, data, n, 0) == (ssize_t)n ? lk_events(q, fd, fd_out) : errno == EFAULT ? -14 : -28;
	close(fd);
	return e;
}

static long mq_name(const char *name) {  // as the kernel takes it (libc strips the leading slash)
	if (!name) return -14;
	if (!*name) return -2;
	if (strnlen(name, 256) > 255) return -36;
	return strchr(name, '/') ? -13 : 0;
}

// Waits until the request can be made again: 0, or what ends the wait
static long mq_wait(int h, int ms, const struct timespec *abs) {
	if (abs) {
		if (abs->tv_nsec < 0 || abs->tv_nsec >= 1000000000 || abs->tv_sec < 0) return -22;
		struct timespec now;
		clock_gettime(CLOCK_REALTIME, &now);
		if (now.tv_sec > abs->tv_sec || (now.tv_sec == abs->tv_sec && now.tv_nsec >= abs->tv_nsec)) return -110;
	}
	return nap(h, ms);
}

// An fd of a queue is closed: the process's notification goes with any of them
void lx_mq_closed(int h) {
	struct mqinfo in = {.pid = (uint32_t)lx_getpid()};
	struct lx_ipc q = {.op = EV_MQNOTIFY, .id = id_of(h, TAG_MQ)};
	memcpy(q.d, &in, sizeof in);
	lk_events(&q, -1, NULL);
}

static long sys_mq(long nr, struct lx_regs *r) {
	int acc, nb, h;
	switch (nr) {
	case 180: case 181: {  // mq_open(name, oflag, mode, attr), mq_unlink(name)
		const char *name = (const char *)A(0);
		long e = mq_name(name);
		if (e) return e;
		struct lx_ipc q = {.op = nr == 180 ? EV_MQOPEN : EV_MQUNLINK, .uid = lx_cred.u[1], .gid = lx_cred.g[1]};
		int fd = -1, oflag = (int)A(1);
		if (nr == 180) {
			q.a = oflag, q.b = A(2), q.c = (oflag & 0100) && A(3);
			if (q.c) {
				struct mqinfo in = {((const int64_t *)A(3))[1], ((const int64_t *)A(3))[2], 0, 0, 0, 0, 0, 0};
				memcpy(q.d, &in, sizeof in);
			}
			if ((oflag & 3) == 3) return -22;
		}
		e = mq_call(&q, name, strlen(name) + 1, &fd);
		if (e || nr == 181) return e;
		return lx_fd_install(fd, 0, -1, 1, LX_DEV_MQ + (oflag & 3) + 3 * !!(oflag & 04000));
	}
	case 182: {  // mq_timedsend(fd, msg, len, prio, abs_timeout)
		if ((h = mq_fd((int)A(0), &acc, &nb)) < 0 || !acc) return -9;
		if (A(3) >= 32768) return -22;
		if (A(2) > 1 << 24) return -90;
		for (;;) {
			struct mqinfo in = {.pid = (uint32_t)lx_getpid()};
			struct lx_ipc q = {.op = EV_MQSEND, .id = id_of(h, TAG_MQ), .a = (int64_t)A(3), .b = (int64_t)A(2), .uid = lx_cred.u[0]};
			memcpy(q.d, &in, sizeof in);
			long e = mq_call(&q, (const void *)A(1), A(2), NULL);
			if (e != -11 || nb) return e;
			if ((e = mq_wait(-1, 10, (const struct timespec *)A(4)))) return e;
		}
	}
	case 183: {  // mq_timedreceive(fd, buf, len, &prio, abs_timeout)
		if ((h = mq_fd((int)A(0), &acc, &nb)) < 0 || acc == 1) return -9;
		for (;;) {
			struct lx_ipc q = {.op = EV_MQRECV, .id = id_of(h, TAG_MQ), .a = A(2) > 1 << 24 ? 1 << 24 : (int64_t)A(2), .b = !nb};
			int fd = -1;
			long e = lk_events(&q, h, &fd);
			if (!e) {
				struct mqinfo in;
				memcpy(&in, q.d, sizeof in);
				if (in.cur && pread(fd, (void *)A(1), (size_t)in.cur, 0) != (ssize_t)in.cur) e = -14;
				close(fd);
				if (e) return e;
				if (A(3)) *(uint32_t *)A(3) = in.prio;
				return (long)in.cur;
			}
			if (e != -11 || nb) return e;
			if ((e = mq_wait(h, 50, (const struct timespec *)A(4)))) {
				q.b = 2;
				lk_events(&q, h, NULL);
				return e;
			}
		}
	}
	case 184: {  // mq_notify(fd, sigevent: value @0, signo @8, notify @12)
		if ((h = mq_fd((int)A(0), &acc, &nb)) < 0) return -9;
		const uint8_t *ev = (const uint8_t *)A(1);
		struct mqinfo in = {.pid = (uint32_t)lx_getpid()};
		int notify = 0;
		if (ev) {
			memcpy(&in.value, ev, 8);
			memcpy(&in.sig, ev + 8, 4);
			memcpy(&notify, ev + 12, 4);
			if (notify != 0 && notify != 1) return -22;  // SIGEV_SIGNAL, NONE
			if (notify == 0 && (in.sig < 0 || in.sig > 64)) return -22;  // 0: registered, but nothing is sent
			if (notify == 1) in.sig = 0;
		}
		struct lx_ipc q = {.op = EV_MQNOTIFY, .id = id_of(h, TAG_MQ), .c = ev != NULL};
		memcpy(q.d, &in, sizeof in);
		return lk_events(&q, -1, NULL);
	}
	case 185: {  // mq_getsetattr(fd, new, old): struct mq_attr {flags, maxmsg, msgsize, curmsgs, 4 reserved}
		if ((h = mq_fd((int)A(0), &acc, &nb)) < 0) return -9;
		const int64_t *nw = (const int64_t *)A(1);
		if (nw && nw[0] & ~04000ll) return -22;
		struct lx_ipc q = {.op = EV_MQATTR, .id = id_of(h, TAG_MQ)};
		long e = lk_events(&q, -1, NULL);
		if (e) return e;
		struct mqinfo in;
		memcpy(&in, q.d, sizeof in);
		if (A(2)) {
			int64_t *o = (int64_t *)A(2);
			memset(o, 0, 64);
			o[0] = nb ? 04000 : 0, o[1] = in.maxmsg, o[2] = in.msgsize, o[3] = in.cur;
		}
		if (nw) lx_files[A(0)].tty = LX_DEV_MQ + acc + 3 * !!(nw[0] & 04000);  // shortcut: not its dups'
		return 0;
	}
	}
	return -38;
}

// ---- syscalls ----
long sys_events(long nr, struct lx_regs *r, int *handled) {
	*handled = 1;
	if (nr >= 180 && nr <= 185) return sys_mq(nr, r);
	switch (nr) {
	case 20: {  // epoll_create1
		if (A(0) & ~02000000ul) return -22;
		int kq = kqueue();
		if (kq < 0) return lx_err(errno);
		return lx_fd_install(kq, 0, -1, (A(0) & 02000000) != 0, LX_DEV_EPOLL);
	}
	case 21: {  // epoll_ctl(epfd, op, fd, event)
		int kq = lx_fd_host((int)A(0)), h = lx_fd_host((int)A(2));
		if (kq < 0 || h < 0) return -9;
		if (lx_fd_tty((int)A(0)) != LX_DEV_EPOLL || A(0) == A(2) || A(1) < 1 || A(1) > 3) return -22;
		if (A(1) != 2 && !A(3)) return -14;
		return epoll_ctl_((int)A(0), (int)A(1), (int)A(2), (const struct l_epoll_event *)A(3));
	}
	case 22: case 441: {  // epoll_pwait(epfd, events, max, timeout ms, sigmask, size), epoll_pwait2 (timespec timeout)
		int kq = lx_fd_host((int)A(0));
		if (kq < 0) return -9;
		if (lx_fd_tty((int)A(0)) != LX_DEV_EPOLL || (int)A(2) <= 0) return -22;
		struct timespec ts, *tp = NULL;
		if (nr == 22 && (int)A(3) >= 0) { ts = (struct timespec){(int)A(3) / 1000, (long)((int)A(3) % 1000) * 1000000}; tp = &ts; }
		if (nr == 441 && A(3)) {
			ts = *(const struct timespec *)A(3); tp = &ts;
			if (ts.tv_sec < 0 || ts.tv_nsec < 0 || ts.tv_nsec >= 1000000000) return -22;
		}
		const uint64_t *mask = (const uint64_t *)A(4);
		long v = lx_sigmask_begin(mask, A(5));
		if (!v) v = epoll_wait_((int)A(0), (struct l_epoll_event *)A(1), (int)A(2), tp);
		return lx_sigmask_end(mask, v);
	}
	case 19: {  // eventfd2(initval, flags): EFD_SEMAPHORE 1, EFD_NONBLOCK, EFD_CLOEXEC
		if (A(1) & ~(1ul | 04000 | 02000000)) return -22;
		return ev_new(TAG_EVENT, (uint32_t)A(0), A(1) & 1, (int)A(1), LX_DEV_EVENTFD);
	}
	case 85:  // timerfd_create(clockid, flags)
		if (A(1) & ~(04000ul | 02000000) || A(0) > 9 || !(1 << A(0) & 0x383)) return -22;  // REALTIME, MONOTONIC, BOOTTIME, the ALARM ones
		return ev_new(TAG_TIMER, (uint32_t)A(0), 0, (int)A(1), LX_DEV_TIMERFD);
	case 86: {  // timerfd_settime(fd, flags, new, old)
		int h = lx_fd_host((int)A(0));
		if (h < 0) return -9;
		return timerfd_settime_(h, (int)A(1), (const struct l_itimerspec *)A(2), (struct l_itimerspec *)A(3));
	}
	case 87: {  // timerfd_gettime
		int h = lx_fd_host((int)A(0));
		if (h < 0) return -9;
		struct lx_ipc q = {.op = EV_GETTIME, .id = id_of(h, TAG_TIMER)};
		long v = lk_events(&q, h, NULL);
		if (!v) put_times((struct l_itimerspec *)A(1), q.d);
		return v;
	}
	case 74: if (A(2) != 8 || A(3) & ~02004000ull) return -22; return signalfd_((int)A(0), (const uint64_t *)A(1), (int)A(3));  // signalfd4(fd, mask, size, flags)
	case 279: {  // memfd_create(name, flags): an unlinked file, its seals in an attribute
		// CLOEXEC 1, ALLOW_SEALING 2, NOEXEC_SEAL 8, EXEC 0x10 (not both). shortcut: no huge pages (HUGETLB 4)
		if ((A(1) & ~0x1bull) || (A(1) & 0x18) == 0x18) return -22;
		if (!A(0)) return -14;
		if (strnlen((const char *)A(0), 250) == 250) return -22;
		int fd = lx_proc_tmp();
		if (fd < 0) return fd;
		uint32_t seals = (A(1) & 2 ? 0 : 1) | (A(1) & 8 ? 0x20 : 0);  // F_SEAL_SEAL unless ALLOW_SEALING; EXEC
		fchmod(fd, 0600);  // a new file is 0444, and setting an attribute wants write access
		if (fsetxattr(fd, LX_SEALS, &seals, sizeof seals, 0, 0)) LOG("[lxk] memfd: no seals (errno %d)", errno);
		fchmod(fd, A(1) & 8 ? 0666 : 0777);  // as fstat shows it on Linux
		return lx_fd_install(fd, 0, -1, (A(1) & 1) != 0, 0);
	}
	case 223: {  // fadvise64(fd, off, len, advice): advice only
		struct stat st;
		int h = lx_fd_host((int)A(0));
		if (h < 0 || lx_fd_is_path(h)) return -9;
		if (!fstat(h, &st) && S_ISFIFO(st.st_mode)) return -29;  // ESPIPE
		return A(3) > 5 || (int64_t)A(2) < 0 ? -22 : 0;
	}
	case 26:  // inotify_init1(flags)
		if (A(0) & ~(04000ul | 02000000)) return -22;
		return ev_new(TAG_INOTIFY, 0, 0, (int)A(0), LX_DEV_INOTIFY);
	case 27: {  // inotify_add_watch(fd, path, mask)
		int h = lx_fd_host((int)A(0));
		if (h < 0) return -9;
		return inotify_add_call(h, (const char *)A(1), (uint32_t)A(2));
	}
	case 28: {  // inotify_rm_watch(fd, wd)
		int h = lx_fd_host((int)A(0));
		if (h < 0) return -9;
		struct lx_ipc q = {.op = EV_RMWATCH, .id = id_of(h, TAG_INOTIFY), .a = (int32_t)A(1)};
		return lk_events(&q, -1, NULL);
	}
	}
	*handled = 0;
	return 0;
}
