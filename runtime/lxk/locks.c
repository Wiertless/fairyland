// POSIX record locks (fcntl F_GETLK, F_SETLK, F_SETLKW), held by the kernel server per guest pid and file. Not the
// host's: Darwin drops a process's locks on a file when it closes any fd of it, and lxk closes copies of the guest's
// fds at every fork and vfork, so a daemon lost its lock file's lock by starting a child. Open file description locks
// and flock belong to the open file on both systems and stay the host's.
// shortcut: record locks and OFD locks do not see each other (on Linux they conflict).
#include "lxk.h"
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

enum { RD, WR, UN };  // Linux's l_type
enum { OP_GET, OP_SET, OP_WAIT, OP_CANCEL, OP_CLOSED };
struct l_flock { int16_t type, whence; int32_t pad; int64_t start, len; int32_t pid, pad2; };
struct file { int64_t dev; uint64_t ino; };

// ---- server ----
struct plk { struct file f; int pid, type; int64_t start, end; struct plk *next; };  // end: inclusive
struct waiter { struct file f; int pid, tid, on, s; struct waiter *next; };           // on: a pid in the way
static struct plk *held;
static struct waiter *waiting;
static pthread_mutex_t pl = PTHREAD_MUTEX_INITIALIZER;  // taken after kernel.c's sl, never before it

static int same(const struct file *a, const struct file *b) { return a->ino == b->ino && a->dev == b->dev; }

static int add(const struct file *f, int pid, int type, int64_t start, int64_t end) {
	struct plk *p = malloc(sizeof *p);
	if (!p) return -1;
	*p = (struct plk){*f, pid, type, start, end, held};
	held = p;
	return 0;
}

static const struct plk *conflict(const struct file *f, int pid, int type, int64_t start, int64_t end) {
	const struct plk *hit = NULL;
	for (const struct plk *p = held; p; p = p->next)
		if (p->pid != pid && same(&p->f, f) && p->start <= end && p->end >= start && (type == WR || p->type == WR) &&
		    (!hit || p->start < hit->start)) hit = p;
	return hit;
}

// Takes [start, end] of f away from pid's locks. shortcut: out of memory for a split loses the upper part.
static int cut(const struct file *f, int pid, int64_t start, int64_t end) {
	int n = 0;
	for (struct plk **pp = &held; *pp;) {
		struct plk *p = *pp;
		if (p->pid != pid || !same(&p->f, f) || p->start > end || p->end < start) { pp = &p->next; continue; }
		n++;
		if (p->start < start && p->end > end) { add(f, pid, p->type, end + 1, p->end); p->end = start - 1; }
		else if (p->start < start) p->end = start - 1;
		else if (p->end > end) p->start = end + 1;
		else { *pp = p->next; free(p); continue; }
		pp = &p->next;
	}
	return n;
}

// Grows [*start, *end] over pid's locks of the same type that touch it, and removes those (F_GETLK shows one range).
static void join(const struct file *f, int pid, int type, int64_t *start, int64_t *end) {
	for (struct plk **pp = &held; *pp;) {
		struct plk *p = *pp;
		int below = p->end == *start - 1, above = *end != INT64_MAX && p->start == *end + 1;
		if (p->pid != pid || p->type != type || !same(&p->f, f) || !(below || above)) { pp = &p->next; continue; }
		if (below) *start = p->start; else *end = p->end;
		*pp = p->next;
		free(p);
	}
}

static void drop_waiter(struct waiter **pp) {
	struct waiter *w = *pp;
	*pp = w->next;
	close(w->s);
	free(w);
}
static void wake(const struct file *f) {  // they try again
	for (struct waiter **pp = &waiting; *pp;)
		if (same(&(*pp)->f, f)) { (void)!send((*pp)->s, "", 1, MSG_DONTWAIT); drop_waiter(pp); }
		else pp = &(*pp)->next;
}
static void cancel(int pid, int tid) {
	for (struct waiter **pp = &waiting; *pp;)
		if ((*pp)->pid == pid && (!tid || (*pp)->tid == tid)) drop_waiter(pp);
		else pp = &(*pp)->next;
}

// Would pid waiting for `on` close a circle?
static int deadlock(int pid, int on) {
	for (int hops = 0; hops < 64; hops++) {
		const struct waiter *w = waiting;
		while (w && w->pid != on) w = w->next;
		if (!w) return 0;
		if ((on = w->on) == pid) return 1;
	}
	return 0;
}

// id: tid; a, b: the range; c: type; d: struct file, out for OP_GET: {start, end, pid, type}
long lx_plk_server(int caller, struct lx_ipc *q, int fd_in) {
	struct file f;
	memcpy(&f, q->d, sizeof f);
	int type = (int)q->c;
	long r = 0;
	pthread_mutex_lock(&pl);
	switch (q->op) {
	case OP_GET: {
		const struct plk *p = conflict(&f, caller, type, q->a, q->b);
		int64_t o[4] = {0, 0, 0, UN};
		if (p) o[0] = p->start, o[1] = p->end, o[2] = p->pid, o[3] = p->type;
		memcpy(q->d, o, sizeof o);
		break;
	}
	case OP_SET: case OP_WAIT: {
		cancel(caller, q->id);
		const struct plk *p = type == UN ? NULL : conflict(&f, caller, type, q->a, q->b);
		if (p && q->op == OP_WAIT) {
			struct waiter *w;
			if (deadlock(caller, p->pid)) r = -35;  // EDEADLK
			else if (!(w = malloc(sizeof *w))) r = -37;
			else {
				*w = (struct waiter){f, caller, q->id, p->pid, fcntl(fd_in, F_DUPFD_CLOEXEC, 3), waiting};
				if (w->s < 0) { free(w); r = -37; }
				else waiting = w, r = 1;
			}
		} else if (p) r = -11;
		else {
			int n = cut(&f, caller, q->a, q->b);
			int64_t s = q->a, e = q->b;
			if (type != UN) join(&f, caller, type, &s, &e);
			if (type != UN && add(&f, caller, type, s, e)) r = -37;  // ENOLCK
			if (n) wake(&f);  // unlocked, or a write lock became a read lock
		}
		break;
	}
	case OP_CANCEL: cancel(caller, q->id); break;
	case OP_CLOSED: if (cut(&f, caller, 0, INT64_MAX)) wake(&f); break;
	default: r = -22;
	}
	pthread_mutex_unlock(&pl);
	return r;
}

void lx_plk_exit(int pid) {  // process gone (kernel.c holds sl)
	pthread_mutex_lock(&pl);
	cancel(pid, 0);
	for (struct plk **pp = &held; *pp;) {
		struct plk *p = *pp;
		if (p->pid != pid) { pp = &p->next; continue; }
		struct file f = p->f;
		cut(&f, pid, 0, INT64_MAX);
		wake(&f);
		pp = &held;  // the list changed
	}
	pthread_mutex_unlock(&pl);
}

// ---- the caller's side ----
// This host process's guest took a lock: closing fds matters.
// shortcut: a vfork child that locks and then execs starts in a new host process, which does not know
static _Atomic int have;
void lx_plk_recycle(void) { atomic_store(&have, 0); }

static int file_of(int host, struct file *f) {
	struct stat st;
	if (fstat(host, &st)) return -1;
	*f = (struct file){(int64_t)st.st_dev, st.st_ino};
	return 0;
}

void lx_plk_closed(int host) {  // the guest closes an fd: all its process's locks on that file go
	struct lx_ipc q = {.op = OP_CLOSED};
	struct file f;
	if (!atomic_load(&have) || file_of(host, &f)) return;
	memcpy(q.d, &f, sizeof f);
	lk_plk(&q, -1);
}

static long wait_for(struct lx_ipc *q) {
	struct lx_thread *t = lx_self();
	int sv[2], one = 1;
	if (socketpair(AF_UNIX, SOCK_DGRAM, 0, sv)) return -37;
	setsockopt(sv[1], SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
	fcntl(sv[0], F_SETFD, FD_CLOEXEC);
	fcntl(sv[1], F_SETFD, FD_CLOEXEC);
	long r;
	while ((r = lk_plk(q, sv[1])) == 1) {
		for (;;) {  // in slices, so that a signal sent just before poll is not missed
			if (atomic_load(&lx_exiting) || lx_signal_deliverable(t)) { r = -4; break; }
			struct pollfd p = {.fd = sv[0], .events = POLLIN};
			char c;
			if (poll(&p, 1, 50) > 0 && recv(sv[0], &c, 1, MSG_DONTWAIT) == 1) break;
		}
		if (r == 1) continue;
		q->op = OP_CANCEL;
		lk_plk(q, -1);
		break;
	}
	close(sv[0]);
	close(sv[1]);
	return r;
}

// fcntl cmd 5 F_GETLK, 6 F_SETLK, 7 F_SETLKW, 36-38 the same for open file descriptions
long lx_fcntl_lock(int host, int cmd, void *arg) {
	struct l_flock *l = arg;
	struct stat st;
	if (host < 0) return -9;
	if (!arg) return -14;
	if (l->type < RD || l->type > UN || l->whence < 0 || l->whence > 2) return -22;
	if (cmd >= 36) {
		static const short to_d[3] = {F_RDLCK, F_WRLCK, F_UNLCK};
		static const int cmds[3] = {F_OFD_GETLK, F_OFD_SETLK, F_OFD_SETLKW};
		if (l->pid) return -22;
		struct flock d = {.l_start = l->start, .l_len = l->len, .l_type = to_d[l->type], .l_whence = l->whence};
		if (fcntl(host, cmds[cmd - 36], &d)) return lx_err(errno);
		if (cmd == 36) {
			l->type = d.l_type == F_RDLCK ? RD : d.l_type == F_WRLCK ? WR : UN;
			if (l->type != UN) l->whence = d.l_whence, l->start = d.l_start, l->len = d.l_len, l->pid = -1;
		}
		return 0;
	}
	if (fstat(host, &st)) return lx_err(errno);
	int64_t s = l->start, e;
	off_t cur = l->whence == 1 ? lseek(host, 0, SEEK_CUR) : 0;
	if (__builtin_add_overflow(s, l->whence == 1 ? (cur < 0 ? 0 : cur) : l->whence == 2 ? st.st_size : 0, &s)) return -75;
	if (l->len > 0) { if (__builtin_add_overflow(s, l->len - 1, &e)) return -75; }
	else if (l->len < 0) e = s - 1, s += l->len;
	else e = INT64_MAX;
	if (s < 0 || (l->len < 0 && e < 0)) return -22;
	int mode = fcntl(host, F_GETFL) & O_ACCMODE;
	if (cmd != 5 && ((l->type == RD && mode == O_WRONLY) || (l->type == WR && mode == O_RDONLY))) return -9;
	struct lx_ipc q = {.op = cmd == 5 ? OP_GET : cmd == 7 ? OP_WAIT : OP_SET, .id = lx_self()->tid, .a = s, .b = e, .c = l->type};
	struct file f = {(int64_t)st.st_dev, st.st_ino};
	memcpy(q.d, &f, sizeof f);
	if (cmd == 5) {
		if (l->type == UN) return -22;
		long r = lk_plk(&q, -1);
		if (r) return r;
		int64_t o[4];
		memcpy(o, q.d, sizeof o);
		l->type = (int16_t)o[3];
		if (o[3] == UN) return 0;
		l->whence = 0;
		l->start = o[0];
		l->len = o[1] == INT64_MAX ? 0 : o[1] - o[0] + 1;
		l->pid = (int32_t)o[2];
		return 0;
	}
	if (l->type != UN) atomic_store(&have, 1);
	else if (!atomic_load(&have)) return 0;
	return cmd == 7 && l->type != UN ? wait_for(&q) : lk_plk(&q, -1);
}
