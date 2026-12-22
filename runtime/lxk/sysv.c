// System V shared memory and semaphores. Both live in the kernel server (the root process), which every guest
// process reaches: a segment is an unlinked file whose fd an shmat gets; attach counts and SEM_UNDO adjustments are
// per guest pid, dropped when the server forgets the process. A blocked semop never blocks the server: the caller
// sends a socket, the server writes to it when the set changes, and the caller tries again.
// shortcut: no message queues (msgget: ENOSYS), no *_INFO / *_STAT_ANY commands (ipcs), at most 32 operations in one
// semop (E2BIG; Linux 500), SHM_RDONLY is not enforced against a later mprotect.
#include "lxk.h"
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#define PG 0x4000ull
#define IPC_CREAT_ 01000
#define IPC_EXCL_ 02000
#define IPC_NOWAIT_ 04000
#define SEM_UNDO_ 010000
#define IPC_RMID_ 0
#define IPC_SET_ 1
#define IPC_STAT_ 2
enum { GETPID_ = 11, GETVAL_, GETALL_, GETNCNT_, GETZCNT_, SETVAL_, SETALL_ };
#define SHM_RDONLY_ 010000
#define SHM_RND_ 020000
#define SHM_REMAP_ 040000
#define SEMVMX 32767
#define SEMMSL 1024
#define NSOPS 32

enum { OP_SHMGET, OP_SHMFD, OP_SHMCOUNT, OP_SHMFORK, OP_SHMCTL, OP_SEMGET, OP_SEMOP, OP_SEMCANCEL, OP_SEMCTL };

struct sop { uint16_t num; int16_t op, flg; };  // struct sembuf
_Static_assert(NSOPS * sizeof(struct sop) <= sizeof ((struct lx_ipc *)0)->d, "ops");

// struct ipc64_perm, shmid64_ds, semid64_ds (asm-generic, 64-bit)
struct l_perm { int32_t key; uint32_t uid, gid, cuid, cgid, mode; uint16_t seq, pad; uint32_t pad2; uint64_t unused[2]; };
struct l_shmid { struct l_perm perm; uint64_t segsz; int64_t atime, dtime, ctime; int32_t cpid, lpid; uint64_t nattch, unused[2]; };
struct l_semid { struct l_perm perm; int64_t otime, ctime; uint64_t nsems, unused[2]; };
_Static_assert(sizeof(struct l_perm) == 48 && sizeof(struct l_shmid) == 112 && sizeof(struct l_semid) == 88, "abi");

// ---- server ----
struct ipcobj { int id, removed; struct l_perm perm; int64_t ctime; };
struct shmseg { struct ipcobj i; int fd; uint64_t size; int32_t cpid, lpid; int64_t atime, dtime; struct shmseg *next; };
struct semset { struct ipcobj i; int nsems; int64_t otime; struct { int val, pid; } *s; struct semset *next; };
struct att { int pid, id, n; struct att *next; };
struct undo { int pid, id; struct undo *next; short adj[]; };
struct waiter { int pid, tid, id, num, zero, fd; struct waiter *next; };
static struct shmseg *shms;
static struct semset *sems;
static struct att *atts;
static struct undo *undos;
static struct waiter *waiters;
static int next_id;
static pthread_mutex_t sl = PTHREAD_MUTEX_INITIALIZER;

static int64_t now_s(void) { return (int64_t)time(NULL); }

// want: 4 read, 2 write / alter
static int allowed(const struct l_perm *p, const struct lx_ipc *q, int want) {
	if (!q->uid || !want) return 1;
	int m = q->uid == p->uid || q->uid == p->cuid ? (int)p->mode >> 6 : q->gid == p->gid || q->gid == p->cgid ? (int)p->mode >> 3 : (int)p->mode;
	return !(want & ~m & 7);
}
static int owner(const struct l_perm *p, const struct lx_ipc *q) { return !q->uid || q->uid == p->uid || q->uid == p->cuid; }

static struct shmseg *shm_id(int id) { struct shmseg *s = shms; while (s && s->i.id != id) s = s->next; return s; }
static struct semset *sem_id(int id) { struct semset *s = sems; while (s && s->i.id != id) s = s->next; return s; }

static void ipc_init(struct ipcobj *i, int key, int flags, const struct lx_ipc *q) {
	i->id = next_id++;
	i->perm = (struct l_perm){.key = key, .uid = q->uid, .cuid = q->uid, .gid = q->gid, .cgid = q->gid, .mode = (uint32_t)flags & 0777};
	i->ctime = now_s();
}

// shmget / semget on an existing key: -errno or the id
static long found(const struct ipcobj *i, int flags, const struct lx_ipc *q) {
	if ((flags & (IPC_CREAT_ | IPC_EXCL_)) == (IPC_CREAT_ | IPC_EXCL_)) return -17;
	return allowed(&i->perm, q, (flags >> 6 | flags >> 3 | flags) & 7) ? i->id : -13;
}

static long nattch(int id) {
	long n = 0;
	for (struct att *a = atts; a; a = a->next) if (a->id == id) n += a->n;
	return n;
}

static void shm_reap(void) {  // removed segments nothing is attached to
	for (struct shmseg **p = &shms; *p;) {
		struct shmseg *s = *p;
		if (s->i.removed && !nattch(s->i.id)) { *p = s->next; close(s->fd); free(s); }
		else p = &s->next;
	}
}

static void set_count(int pid, int id, int n) {
	struct att **p = &atts;
	while (*p && ((*p)->pid != pid || (*p)->id != id)) p = &(*p)->next;
	struct att *a = *p;
	int old = a ? a->n : 0;
	if (!n) { if (a) { *p = a->next; free(a); } }
	else if (a) a->n = n;
	else if ((a = malloc(sizeof *a))) { *a = (struct att){pid, id, n, atts}; atts = a; }
	struct shmseg *s = shm_id(id);
	if (s && n != old) { s->lpid = pid; *(n > old ? &s->atime : &s->dtime) = now_s(); }
}

static void wake(int id) {  // every waiter of set id tries again
	for (struct waiter **p = &waiters; *p;) {
		struct waiter *w = *p;
		if (w->id != id) { p = &w->next; continue; }
		(void)!send(w->fd, "x", 1, MSG_DONTWAIT);
		*p = w->next;
		close(w->fd);
		free(w);
	}
}

static void cancel(int pid, int tid) {  // tid 0: every waiter of pid
	for (struct waiter **p = &waiters; *p;) {
		struct waiter *w = *p;
		if (w->pid != pid || (tid && w->tid != tid)) { p = &w->next; continue; }
		*p = w->next;
		close(w->fd);
		free(w);
	}
}

static struct undo *undo_of(int pid, const struct semset *s) {
	for (struct undo *u = undos; u; u = u->next) if (u->pid == pid && u->id == s->i.id) return u;
	struct undo *u = calloc(1, sizeof *u + sizeof *u->adj * (size_t)s->nsems);
	if (u) { u->pid = pid; u->id = s->i.id; u->next = undos; undos = u; }
	return u;
}

static void forget_undos(int id, int num) {  // SETVAL / SETALL (num -1) / removal (num -2)
	for (struct undo **p = &undos; *p;) {
		struct undo *u = *p;
		if (u->id != id) { p = &u->next; continue; }
		if (num == -2) { *p = u->next; free(u); continue; }
		struct semset *s = sem_id(id);
		for (int i = 0; s && i < s->nsems; i++) if (num < 0 || i == num) u->adj[i] = 0;
		p = &u->next;
	}
}

void lx_sysv_exit(int pid) {
	pthread_mutex_lock(&sl);
	cancel(pid, 0);
	for (struct att *a = atts; a;) {
		struct att *n = a->next;
		if (a->pid == pid) set_count(pid, a->id, 0);
		a = n;
	}
	shm_reap();
	for (struct undo **p = &undos; *p;) {
		struct undo *u = *p;
		if (u->pid != pid) { p = &u->next; continue; }
		struct semset *s = sem_id(u->id);
		for (int i = 0; s && i < s->nsems; i++) {
			if (!u->adj[i]) continue;
			int v = s->s[i].val + u->adj[i];
			s->s[i].val = v < 0 ? 0 : v > SEMVMX ? SEMVMX : v;
			s->s[i].pid = pid;
			s->otime = now_s();
		}
		if (s) wake(s->i.id);
		*p = u->next;
		free(u);
	}
	pthread_mutex_unlock(&sl);
}

// All operations or none. -> 0, -errno, or 1: the caller must wait (registered with a dup of its socket fd)
static long semop_(int pid, struct lx_ipc *q, int fd) {
	struct semset *s = sem_id(q->id);
	int n = (int)q->b, tid = (int)q->a;
	cancel(pid, tid);
	if (!s) return -22;
	const struct sop *o = (const struct sop *)q->d;
	int want = 4;
	for (int i = 0; i < n; i++) {
		if (o[i].num >= s->nsems) return -27;  // EFBIG
		if (o[i].op) want = 2;
	}
	if (!allowed(&s->i.perm, q, want)) return -13;
	int val[NSOPS], adj[NSOPS];
	struct undo *u = NULL;
	for (int i = 0; i < n; i++)
		if ((o[i].flg & SEM_UNDO_) && !u && !(u = undo_of(pid, s))) return -12;
	for (int i = 0; i < n; i++) {
		int v = s->s[o[i].num].val, a = u ? u->adj[o[i].num] : 0;
		for (int k = 0; k < i; k++) if (o[k].num == o[i].num) v = val[k], a = adj[k];
		if (o[i].op ? v + o[i].op < 0 : v != 0) {
			if (o[i].flg & IPC_NOWAIT_) return -11;
			struct waiter *w = malloc(sizeof *w);
			int d = w ? fcntl(fd, F_DUPFD_CLOEXEC, 3) : -1;
			if (d < 0) { free(w); return -12; }
			*w = (struct waiter){pid, tid, q->id, o[i].num, !o[i].op, d, waiters};
			waiters = w;
			return 1;
		}
		val[i] = v + o[i].op;
		adj[i] = o[i].flg & SEM_UNDO_ ? a - o[i].op : a;
		if (val[i] > SEMVMX || adj[i] > SEMVMX || adj[i] < -SEMVMX - 1) return -34;  // ERANGE
	}
	int changed = 0;
	for (int i = 0; i < n; i++) {
		changed |= o[i].op != 0;
		s->s[o[i].num].val = val[i];
		s->s[o[i].num].pid = pid;
		if (u) u->adj[o[i].num] = (short)adj[i];
	}
	s->otime = now_s();
	if (changed) wake(q->id);
	return 0;
}

static long semctl_(int pid, struct lx_ipc *q, int fd) {  // a: semnum, b: cmd, c: value
	struct semset *s = sem_id(q->id);
	int num = (int)q->a, cmd = (int)q->b;
	if (!s) return -22;
	if (cmd == IPC_RMID_ || cmd == IPC_SET_) {
		if (!owner(&s->i.perm, q)) return -1;
		if (cmd == IPC_SET_) {
			const struct l_semid *d = (const void *)q->d;
			s->i.perm.uid = d->perm.uid; s->i.perm.gid = d->perm.gid;
			s->i.perm.mode = d->perm.mode & 0777;
			s->i.ctime = now_s();
			return 0;
		}
		forget_undos(q->id, -2);
		for (struct semset **p = &sems; *p; p = &(*p)->next) if (*p == s) { *p = s->next; break; }
		free(s->s);
		free(s);
		wake(q->id);  // they find it gone: EIDRM
		return 0;
	}
	if (!allowed(&s->i.perm, q, cmd == SETVAL_ || cmd == SETALL_ ? 2 : 4)) return -13;
	if (cmd == IPC_STAT_) {
		struct l_semid d = {.perm = s->i.perm, .otime = s->otime, .ctime = s->i.ctime, .nsems = (uint64_t)s->nsems};
		memcpy(q->d, &d, sizeof d);
		return 0;
	}
	if (cmd == GETALL_ || cmd == SETALL_) {  // the values travel in a file
		uint16_t v[SEMMSL];
		size_t len = sizeof *v * (size_t)s->nsems;
		if (cmd == GETALL_) {
			for (int i = 0; i < s->nsems; i++) v[i] = (uint16_t)s->s[i].val;
			return pwrite(fd, v, len, 0) == (ssize_t)len ? s->nsems : -12;
		}
		if (pread(fd, v, len, 0) != (ssize_t)len) return -14;  // the caller read fewer values than the set has
		for (int i = 0; i < s->nsems; i++) if (v[i] > SEMVMX) return -34;
		for (int i = 0; i < s->nsems; i++) s->s[i].val = v[i], s->s[i].pid = pid;
		forget_undos(q->id, -1);
		s->i.ctime = now_s();
		wake(q->id);
		return 0;
	}
	if (num < 0 || num >= s->nsems) return -22;
	long n = 0;
	switch (cmd) {
	case GETVAL_: return s->s[num].val;
	case GETPID_: return s->s[num].pid;
	case GETNCNT_: case GETZCNT_:
		for (struct waiter *w = waiters; w; w = w->next) n += w->id == q->id && w->num == num && w->zero == (cmd == GETZCNT_);
		return n;
	case SETVAL_:
		if (q->c < 0 || q->c > SEMVMX) return -34;
		s->s[num].val = (int)q->c;
		s->s[num].pid = pid;
		forget_undos(q->id, num);
		s->i.ctime = now_s();
		wake(q->id);
		return 0;
	}
	return -22;
}

static long serve_(int caller, struct lx_ipc *q, int fd_in, int *fd_out) {
	switch (q->op) {
	case OP_SHMGET: {  // a: key, b: size, c: flags
		int key = (int)q->a, flags = (int)q->c;
		uint64_t size = (uint64_t)q->b;
		if (key)
			for (struct shmseg *s = shms; s; s = s->next) {
				if (s->i.removed || s->i.perm.key != key) continue;
				return size > s->size ? -22 : found(&s->i, flags, q);
			}
		if (key && !(flags & IPC_CREAT_)) return -2;
		if (!size || size > 1ull << 34) return -22;
		int fd = lx_proc_tmp();
		if (fd < 0) return fd;
		struct shmseg *s = calloc(1, sizeof *s);
		if (!s || ftruncate(fd, (off_t)((size + PG - 1) & ~(PG - 1)))) { free(s); close(fd); return -12; }
		ipc_init(&s->i, key, flags, q);
		s->fd = fd; s->size = size; s->cpid = caller;
		s->next = shms;
		shms = s;
		return s->i.id;
	}
	case OP_SHMFD: {  // a: shmflg
		struct shmseg *s = shm_id(q->id);
		if (!s) return -22;
		if (!allowed(&s->i.perm, q, q->a & SHM_RDONLY_ ? 4 : 6)) return -13;
		q->b = (int64_t)s->size;
		return (*fd_out = fcntl(s->fd, F_DUPFD_CLOEXEC, 3)) < 0 ? -24 : 0;
	}
	case OP_SHMCOUNT: set_count(caller, q->id, (int)q->a); shm_reap(); return 0;
	case OP_SHMFORK:  // a: the child
		for (struct att *a = atts; a; a = a->next) if (a->pid == caller) set_count((int)q->a, a->id, a->n);
		return 0;
	case OP_SHMCTL: {  // a: cmd
		struct shmseg *s = shm_id(q->id);
		if (!s) return -22;
		if (q->a == IPC_STAT_) {
			if (!allowed(&s->i.perm, q, 4)) return -13;
			struct l_shmid d = {.perm = s->i.perm, .segsz = s->size, .atime = s->atime, .dtime = s->dtime, .ctime = s->i.ctime,
			                    .cpid = s->cpid, .lpid = s->lpid, .nattch = (uint64_t)nattch(q->id)};
			if (s->i.removed) d.perm.mode |= 01000;  // SHM_DEST
			memcpy(q->d, &d, sizeof d);
			return 0;
		}
		if (q->a == 11 || q->a == 12) return 0;  // SHM_LOCK, SHM_UNLOCK
		if (q->a != IPC_SET_ && q->a != IPC_RMID_) return -22;
		if (!owner(&s->i.perm, q)) return -1;
		if (q->a == IPC_SET_) {
			const struct l_shmid *d = (const void *)q->d;
			s->i.perm.uid = d->perm.uid; s->i.perm.gid = d->perm.gid;
			s->i.perm.mode = d->perm.mode & 0777;
			s->i.ctime = now_s();
		} else {
			s->i.removed = 1;
			s->i.perm.key = 0;  // no longer found by key
			shm_reap();
		}
		return 0;
	}
	case OP_SEMGET: {  // a: key, b: nsems, c: flags
		int key = (int)q->a, n = (int)q->b, flags = (int)q->c;
		if (n < 0 || n > SEMMSL) return -22;
		if (key)
			for (struct semset *s = sems; s; s = s->next) {
				if (s->i.perm.key != key) continue;
				return n > s->nsems ? -22 : found(&s->i, flags, q);
			}
		if (key && !(flags & IPC_CREAT_)) return -2;
		if (!n) return -22;
		struct semset *s = calloc(1, sizeof *s);
		if (!s || !(s->s = calloc((size_t)n, sizeof *s->s))) { free(s); return -12; }
		ipc_init(&s->i, key, flags, q);
		s->nsems = n;
		s->next = sems;
		sems = s;
		return s->i.id;
	}
	case OP_SEMOP: return semop_(caller, q, fd_in);
	case OP_SEMCANCEL: cancel(caller, (int)q->a); return 0;
	case OP_SEMCTL: return semctl_(caller, q, fd_in);
	}
	return -38;
}

long lx_sysv_server(int caller, struct lx_ipc *q, int fd_in, int *fd_out) {
	pthread_mutex_lock(&sl);
	long r = serve_(caller, q, fd_in, fd_out);
	pthread_mutex_unlock(&sl);
	return r;
}

// ---- client ----
static long ask(struct lx_ipc *q, int fd_in, int *fd_out) {
	q->uid = lx_cred.u[1];  // effective
	q->gid = lx_cred.g[1];
	return lk_sysv(q, fd_in, fd_out);
}

void lx_sysv_count(int id, int n) {
	struct lx_ipc q = {.op = OP_SHMCOUNT, .id = id, .a = n};
	ask(&q, -1, NULL);
}

void lx_sysv_fork(int child) {
	struct lx_ipc q = {.op = OP_SHMFORK, .a = child};
	ask(&q, -1, NULL);
}

static long shmat_(int id, uint64_t addr, int flags) {
	int fixed = addr != 0;
	if (addr & (PG - 1)) {  // SHMLBA is the page size here
		if (!(flags & SHM_RND_)) return -22;
		addr &= ~(PG - 1);
	}
	if ((flags & SHM_REMAP_) && !addr) return -22;
	struct lx_ipc q = {.op = OP_SHMFD, .id = id, .a = flags};
	int fd = -1;
	long r = ask(&q, -1, &fd);
	if (r < 0) return r;
	if (fd < 0) return -24;
	uint64_t len = ((uint64_t)q.b + PG - 1) & ~(PG - 1);
	if (fixed && !(flags & SHM_REMAP_) && lx_vm_overlaps(addr, addr + len)) r = -22;
	else r = lx_vm_shmat(addr, len, PROT_READ | (flags & SHM_RDONLY_ ? 0 : PROT_WRITE), fd, fixed, id);
	close(fd);
	return r;
}

static long semop_call(int id, const struct sop *ops, size_t n, const struct timespec *timeout) {
	if (!n || id < 0) return -22;
	if (n > NSOPS) return -7;  // E2BIG
	if (!ops) return -14;
	struct timespec dl = {0}, now;
	if (timeout) {
		if (timeout->tv_sec < 0 || timeout->tv_nsec < 0 || timeout->tv_nsec >= 1000000000) return -22;
		clock_gettime(CLOCK_MONOTONIC, &dl);
		dl.tv_sec += timeout->tv_sec < 100000000 ? timeout->tv_sec : 100000000;
		dl.tv_nsec += timeout->tv_nsec;
		if (dl.tv_nsec >= 1000000000) dl.tv_sec++, dl.tv_nsec -= 1000000000;
	}
	struct lx_thread *t = lx_self();
	int sv[2] = {-1, -1}, waited = 0;
	long r;
	for (;;) {
		struct lx_ipc q = {.op = OP_SEMOP, .id = id, .a = t->tid, .b = (int64_t)n};
		memcpy(q.d, ops, n * sizeof *ops);
		if (sv[0] < 0) {
			if (socketpair(AF_UNIX, SOCK_DGRAM, 0, sv)) return lx_err(errno);
			int one = 1;
			setsockopt(sv[1], SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
			fcntl(sv[0], F_SETFD, FD_CLOEXEC);
			fcntl(sv[1], F_SETFD, FD_CLOEXEC);
		}
		r = ask(&q, sv[1], NULL);
		if (r == -22 && waited) r = -43;  // EIDRM
		if (r != 1) break;
		waited = 1;
		for (;;) {  // until the set changes; in slices, so that a signal sent just before poll is not missed
			if (atomic_load(&lx_exiting) || lx_signal_deliverable(t)) { r = -4; break; }
			int ms = 50;
			if (timeout) {
				clock_gettime(CLOCK_MONOTONIC, &now);
				long long left = (dl.tv_sec - now.tv_sec) * 1000000000LL + (dl.tv_nsec - now.tv_nsec);
				if (left <= 0) { r = -11; break; }
				if (left < 50000000) ms = (int)((left + 999999) / 1000000);
			}
			struct pollfd p = {.fd = sv[0], .events = POLLIN};
			char c;
			if (poll(&p, 1, ms) > 0 && recv(sv[0], &c, 1, MSG_DONTWAIT) == 1) break;
		}
		if (r != 1) break;
	}
	if (waited && r) {  // no longer waiting (GETNCNT)
		struct lx_ipc q = {.op = OP_SEMCANCEL, .a = t->tid};
		ask(&q, -1, NULL);
	}
	if (sv[0] >= 0) { close(sv[0]); close(sv[1]); }
	return r;
}

static long semctl_call(int id, int num, int cmd, uint64_t arg) {
	cmd &= ~0x100;  // IPC_64
	struct lx_ipc q = {.op = OP_SEMCTL, .id = id, .a = num, .b = cmd, .c = (int32_t)arg};
	if (cmd == IPC_SET_) memcpy(q.d, (const void *)arg, sizeof(struct l_semid));
	if (cmd != GETALL_ && cmd != SETALL_) {
		long r = ask(&q, -1, NULL);
		if (!r && cmd == IPC_STAT_) memcpy((void *)arg, q.d, sizeof(struct l_semid));
		return r;
	}
	// the set's size first, then the values through a file
	struct lx_ipc st = {.op = OP_SEMCTL, .id = id, .b = IPC_STAT_};
	long r = ask(&st, -1, NULL);
	if (r) return r;
	size_t len = 2 * (size_t)((const struct l_semid *)st.d)->nsems;
	if (!arg) return -14;
	int fd = lx_proc_tmp();
	if (fd < 0) return fd;
	if (cmd == SETALL_ && pwrite(fd, (const void *)arg, len, 0) != (ssize_t)len) r = -14;
	if (!r) r = ask(&q, fd, NULL);
	if (cmd == GETALL_ && r > 0) r = pread(fd, (void *)arg, len, 0) == (ssize_t)len ? 0 : -14;
	close(fd);
	return r;
}

long sys_sysv(long nr, struct lx_regs *r, int *handled) {
	uint64_t *a = r->x;
	*handled = 1;
	switch (nr) {
	case 190: {  // semget(key, nsems, flags)
		struct lx_ipc q = {.op = OP_SEMGET, .a = (int32_t)a[0], .b = (int32_t)a[1], .c = (int32_t)a[2]};
		return ask(&q, -1, NULL);
	}
	case 191: return semctl_call((int)a[0], (int)a[1], (int)a[2], a[3]);  // semctl(id, num, cmd, arg)
	case 192: return semop_call((int)a[0], (const struct sop *)a[1], a[2], (const struct timespec *)a[3]);  // semtimedop
	case 193: return semop_call((int)a[0], (const struct sop *)a[1], a[2], NULL);
	case 194: {  // shmget(key, size, flags)
		struct lx_ipc q = {.op = OP_SHMGET, .a = (int32_t)a[0], .b = (int64_t)a[1], .c = (int32_t)a[2]};
		return ask(&q, -1, NULL);
	}
	case 195: {  // shmctl(id, cmd, buf)
		int cmd = (int)a[1] & ~0x100;
		struct lx_ipc q = {.op = OP_SHMCTL, .id = (int)a[0], .a = cmd};
		if (cmd == IPC_SET_) memcpy(q.d, (const void *)a[2], sizeof(struct l_shmid));
		long v = ask(&q, -1, NULL);
		if (!v && cmd == IPC_STAT_) memcpy((void *)a[2], q.d, sizeof(struct l_shmid));
		return v;
	}
	case 196: return shmat_((int)a[0], a[1], (int)a[2]);
	case 197: return a[0] & (PG - 1) ? -22 : lx_vm_shmdt(a[0]);
	}
	*handled = 0;
	return 0;
}
