// System V shared memory, semaphores and message queues. All live in the kernel server (the root process), which
// every guest process reaches: a segment is an unlinked file whose fd an shmat gets; attach counts and SEM_UNDO
// adjustments are per guest pid, dropped when the server forgets the process. A blocked semop, msgsnd or msgrcv never
// blocks the server: the caller sends a socket, the server writes to it when the object changes, and the caller tries
// again. Message texts travel in a file. For ipcs, the index of the *_STAT commands is the id.
// shortcut: no MSG_COPY (ENOSYS, as a kernel without checkpoint/restore).
#include "lxk.h"
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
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
#define IPC_INFO_ 3
enum { MSG_STAT_ = 11, MSG_INFO_, MSG_STAT_ANY_ };
enum { SHM_LOCK_ = 11, SHM_UNLOCK_, SHM_STAT_, SHM_INFO_, SHM_STAT_ANY_ };
enum { SEM_STAT_ = 18, SEM_INFO_, SEM_STAT_ANY_ };
#define MSG_NOERROR_ 010000
#define MSG_EXCEPT_ 020000
#define MSG_COPY_ 040000
#define MSGMAX 8192
#define MSGMNB 16384
#define MSGMNI 32000
#define SHMMAX (1ull << 34)
#define SHMMNI 4096
#define SEMMNI 32000
#define SEMOPM 500
#define MSG_WAIT_ (-1000)  // server -> caller: nothing yet (no errno has this value)
enum { GETPID_ = 11, GETVAL_, GETALL_, GETNCNT_, GETZCNT_, SETVAL_, SETALL_ };
#define SHM_RDONLY_ 010000
#define SHM_RND_ 020000
#define SHM_REMAP_ 040000
#define SEMVMX 32767
#define SEMMSL 1024
#define NSOPS 32  // operations that travel in the request; more come down the caller's socket

enum { OP_SHMGET, OP_SHMFD, OP_SHMCOUNT, OP_SHMFORK, OP_SHMCTL, OP_SEMGET, OP_SEMOP, OP_SEMCANCEL, OP_SEMCTL,
       OP_MSGGET, OP_MSGSND, OP_MSGRCV, OP_MSGWAIT, OP_MSGCTL, OP_PROC };

struct sop { uint16_t num; int16_t op, flg; };  // struct sembuf
_Static_assert(NSOPS * sizeof(struct sop) <= sizeof ((struct lx_ipc *)0)->d, "ops");

// struct ipc64_perm, shmid64_ds, semid64_ds (asm-generic, 64-bit)
struct l_perm { int32_t key; uint32_t uid, gid, cuid, cgid, mode; uint16_t seq, pad; uint32_t pad2; uint64_t unused[2]; };
struct l_shmid { struct l_perm perm; uint64_t segsz; int64_t atime, dtime, ctime; int32_t cpid, lpid; uint64_t nattch, unused[2]; };
struct l_semid { struct l_perm perm; int64_t otime, ctime; uint64_t nsems, unused[2]; };
struct l_msqid { struct l_perm perm; int64_t stime, rtime, ctime; uint64_t cbytes, qnum, qbytes; int32_t lspid, lrpid; uint64_t unused[2]; };
struct l_shminfo { uint64_t shmmax, shmmin, shmmni, shmseg, shmall, unused[4]; };
struct l_shm_info { int32_t used_ids, pad; uint64_t tot, rss, swp, attempts, successes; };
struct l_seminfo { int32_t map, mni, mns, mnu, msl, opm, ume, usz, vmx, aem; };
struct l_msginfo { int32_t pool, map, max, mnb, mni, ssz, tql; uint16_t seg, pad; };
_Static_assert(sizeof(struct l_perm) == 48 && sizeof(struct l_shmid) == 112 && sizeof(struct l_semid) == 88, "abi");
_Static_assert(sizeof(struct l_msqid) == 120 && sizeof(struct l_shminfo) == 72 && sizeof(struct l_shm_info) == 48 &&
               sizeof(struct l_seminfo) == 40 && sizeof(struct l_msginfo) == 32, "abi");

// ---- server ----
struct ipcobj { int id, removed; struct l_perm perm; int64_t ctime; };
struct shmseg { struct ipcobj i; int fd; uint64_t size; int32_t cpid, lpid; int64_t atime, dtime; struct shmseg *next; };
struct semset { struct ipcobj i; int nsems; int64_t otime; struct { int val, pid; } *s; struct semset *next; };
struct att { int pid, id, n; struct att *next; };
struct undo { int pid, id; struct undo *next; short adj[]; };
struct waiter { int pid, tid, id, num, zero, fd; struct waiter *next; };  // num -1: of a message queue
struct msgm { struct msgm *next; int64_t type; uint32_t len; char text[]; };
struct msgq { struct ipcobj i; struct msgm *first; uint64_t cbytes, qnum, qbytes; int32_t lspid, lrpid; int64_t stime, rtime;
              struct msgq *next; };
static struct msgq *msgs;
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

static struct msgq *msg_id(int id) { struct msgq *s = msgs; while (s && s->i.id != id) s = s->next; return s; }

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
	static struct sop many[SEMOPM];  // under sl
	const struct sop *o = (const struct sop *)q->d;
	if (n > NSOPS) {
		if (recv(fd, many, (size_t)n * sizeof *many, MSG_DONTWAIT) != (ssize_t)((size_t)n * sizeof *many)) return -12;
		o = many;
	}
	int want = 4;
	for (int i = 0; i < n; i++) {
		if (o[i].num >= s->nsems) return -27;  // EFBIG
		if (o[i].op) want = 2;
	}
	if (!allowed(&s->i.perm, q, want)) return -13;
	int val[SEMOPM], adj[SEMOPM];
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

static struct l_semid sem_stat(const struct semset *s) {
	return (struct l_semid){.perm = s->i.perm, .otime = s->otime, .ctime = s->i.ctime, .nsems = (uint64_t)s->nsems};
}

static long semctl_(int pid, struct lx_ipc *q, int fd) {  // a: semnum, b: cmd, c: value
	int num = (int)q->a, cmd = (int)q->b;
	if (cmd == IPC_INFO_ || cmd == SEM_INFO_) {
		struct l_seminfo d = {.map = SEMMNI, .mni = SEMMNI, .mns = SEMMNI * SEMMSL, .mnu = SEMMNI * SEMMSL, .msl = SEMMSL,
		                      .opm = SEMOPM, .ume = SEMOPM, .usz = 20, .vmx = SEMVMX, .aem = SEMVMX};
		int max = 0, used = 0, total = 0;
		for (struct semset *s = sems; s; s = s->next) { max = s->i.id > max ? s->i.id : max; used++; total += s->nsems; }
		if (cmd == SEM_INFO_) d.usz = used, d.aem = total;
		memcpy(q->d, &d, sizeof d);
		return max;
	}
	struct semset *s = sem_id(q->id);
	if (!s) return -22;
	if (cmd == SEM_STAT_ || cmd == SEM_STAT_ANY_) {
		if (cmd == SEM_STAT_ && !allowed(&s->i.perm, q, 4)) return -13;
		struct l_semid d = sem_stat(s);
		memcpy(q->d, &d, sizeof d);
		return s->i.id;
	}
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
		struct l_semid d = sem_stat(s);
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

static struct l_shmid shm_stat(const struct shmseg *s) {
	struct l_shmid d = {.perm = s->i.perm, .segsz = s->size, .atime = s->atime, .dtime = s->dtime, .ctime = s->i.ctime,
	                    .cpid = s->cpid, .lpid = s->lpid, .nattch = (uint64_t)nattch(s->i.id)};
	if (s->i.removed) d.perm.mode |= 01000;  // SHM_DEST
	return d;
}

static struct l_msqid msg_stat(const struct msgq *m) {
	return (struct l_msqid){.perm = m->i.perm, .stime = m->stime, .rtime = m->rtime, .ctime = m->i.ctime,
	                        .cbytes = m->cbytes, .qnum = m->qnum, .qbytes = m->qbytes, .lspid = m->lspid, .lrpid = m->lrpid};
}

static long msgsnd_(int caller, struct lx_ipc *q, int fd) {  // a: size, b: type, c: flags
	struct msgq *m = msg_id(q->id);
	uint64_t n = (uint64_t)q->a;
	if (!m || n > MSGMAX) return -22;
	if (!allowed(&m->i.perm, q, 2)) return -13;
	if (m->cbytes + n > m->qbytes || m->qnum + 1 > m->qbytes) return q->c & IPC_NOWAIT_ ? -11 : MSG_WAIT_;
	struct msgm *x = malloc(sizeof *x + n);
	if (x) *x = (struct msgm){.type = q->b, .len = (uint32_t)n};  // before the text: the struct's padding overlaps it
	if (!x || pread(fd, x->text, n, 0) != (ssize_t)n) { free(x); return -12; }
	struct msgm **at = &m->first;
	while (*at) at = &(*at)->next;
	*at = x;
	m->cbytes += n;
	m->qnum++;
	m->lspid = caller;
	m->stime = now_s();
	wake(q->id);
	return 0;
}

// a: room, b: msgtyp (out: the message's type), c: flags; the text goes to fd. -> its length
static long msgrcv_(int caller, struct lx_ipc *q, int fd) {
	struct msgq *m = msg_id(q->id);
	if (!m) return -22;
	if (!allowed(&m->i.perm, q, 4)) return -13;
	int64_t typ = q->b;
	struct msgm **pick = NULL;
	for (struct msgm **p = &m->first; *p; p = &(*p)->next) {
		int64_t t = (*p)->type;
		if (typ < 0) {  // the first of the lowest type up to -typ
			if ((uint64_t)t <= -(uint64_t)typ && (!pick || t < (*pick)->type)) pick = p;
		} else if (!typ || (q->c & MSG_EXCEPT_ ? t != typ : t == typ)) {
			pick = p;
			break;
		}
	}
	if (!pick) return q->c & IPC_NOWAIT_ ? -42 : MSG_WAIT_;  // ENOMSG
	struct msgm *x = *pick;
	uint64_t room = (uint64_t)q->a, n = x->len < room ? x->len : room;
	if (x->len > room && !(q->c & MSG_NOERROR_)) return -7;  // E2BIG
	if (pwrite(fd, x->text, n, 0) != (ssize_t)n) return -12;
	q->b = x->type;
	*pick = x->next;
	m->cbytes -= x->len;
	m->qnum--;
	m->lrpid = caller;
	m->rtime = now_s();
	free(x);
	wake(q->id);
	return (long)n;
}

static long msgctl_(struct lx_ipc *q) {  // a: cmd
	int cmd = (int)q->a;
	if (cmd == IPC_INFO_ || cmd == MSG_INFO_) {
		struct l_msginfo d = {.pool = MSGMNI * MSGMNB / 1024, .map = MSGMNB, .max = MSGMAX, .mnb = MSGMNB, .mni = MSGMNI,
		                      .ssz = 16, .tql = MSGMNB, .seg = 0xffff};
		int max = 0, used = 0, hdrs = 0, bytes = 0;
		for (struct msgq *m = msgs; m; m = m->next) {
			max = m->i.id > max ? m->i.id : max;
			used++; hdrs += (int)m->qnum; bytes += (int)m->cbytes;
		}
		if (cmd == MSG_INFO_) d.pool = used, d.map = hdrs, d.tql = bytes;
		memcpy(q->d, &d, sizeof d);
		return max;
	}
	struct msgq *m = msg_id(q->id);
	if (!m) return -22;
	if (cmd == IPC_STAT_ || cmd == MSG_STAT_ || cmd == MSG_STAT_ANY_) {
		if (cmd != MSG_STAT_ANY_ && !allowed(&m->i.perm, q, 4)) return -13;
		struct l_msqid d = msg_stat(m);
		memcpy(q->d, &d, sizeof d);
		return cmd == IPC_STAT_ ? 0 : m->i.id;
	}
	if (cmd != IPC_SET_ && cmd != IPC_RMID_) return -22;
	if (!owner(&m->i.perm, q)) return -1;
	if (cmd == IPC_SET_) {
		const struct l_msqid *d = (const void *)q->d;
		if (d->qbytes > MSGMNB && q->uid) return -1;  // only root raises it
		m->i.perm.uid = d->perm.uid; m->i.perm.gid = d->perm.gid;
		m->i.perm.mode = d->perm.mode & 0777;
		m->qbytes = d->qbytes;
		m->i.ctime = now_s();
		wake(q->id);
		return 0;
	}
	for (struct msgq **p = &msgs; *p; p = &(*p)->next) if (*p == m) { *p = m->next; break; }
	while (m->first) { struct msgm *x = m->first; m->first = x->next; free(x); }
	free(m);
	wake(q->id);  // they find it gone: EIDRM
	return 0;
}

// /proc/sysvipc/{shm,sem,msg}, written to fd
static long proc_text(int which, int fd) {
	int d = fcntl(fd, F_DUPFD_CLOEXEC, 3);
	FILE *f = d < 0 ? NULL : fdopen(d, "w");
	if (!f) { if (d >= 0) close(d); return -12; }
#define PERM(p) (p).uid, (p).gid, (p).cuid, (p).cgid
	if (which == 0) {
		fputs("       key      shmid perms                  size  cpid  lpid nattch   uid   gid  cuid  cgid      atime      dtime"
		      "      ctime                   rss                  swap\n", f);
		for (struct shmseg *s = shms; s; s = s->next) {
			struct l_shmid x = shm_stat(s);
			fprintf(f, "%10d %10d  %4o %21llu %5d %5d  %5llu %5u %5u %5u %5u %10lld %10lld %10lld %21llu %21llu\n", x.perm.key,
			        s->i.id, x.perm.mode, (unsigned long long)x.segsz, x.cpid, x.lpid, (unsigned long long)x.nattch, PERM(x.perm),
			        (long long)x.atime, (long long)x.dtime, (long long)x.ctime, 0ull, 0ull);
		}
	} else if (which == 1) {
		fputs("       key      semid perms      nsems   uid   gid  cuid  cgid      otime      ctime\n", f);
		for (struct semset *s = sems; s; s = s->next)
			fprintf(f, "%10d %10d  %4o %10d %5u %5u %5u %5u %10lld %10lld\n", s->i.perm.key, s->i.id, s->i.perm.mode, s->nsems,
			        PERM(s->i.perm), (long long)s->otime, (long long)s->i.ctime);
	} else {
		fputs("       key      msqid perms      cbytes       qnum lspid lrpid   uid   gid  cuid  cgid      stime      rtime"
		      "      ctime\n", f);
		for (struct msgq *m = msgs; m; m = m->next)
			fprintf(f, "%10d %10d  %4o  %10llu %10llu %5d %5d %5u %5u %5u %5u %10lld %10lld %10lld\n", m->i.perm.key, m->i.id,
			        m->i.perm.mode, (unsigned long long)m->cbytes, (unsigned long long)m->qnum, m->lspid, m->lrpid,
			        PERM(m->i.perm), (long long)m->stime, (long long)m->rtime, (long long)m->i.ctime);
	}
#undef PERM
	return fclose(f) ? -28 : 0;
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
		if (!size || size > SHMMAX) return -22;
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
		if (q->a == IPC_INFO_ || q->a == SHM_INFO_) {
			int max = 0, used = 0;
			uint64_t pages = 0;
			for (struct shmseg *s = shms; s; s = s->next) {
				max = s->i.id > max ? s->i.id : max;
				used++;
				pages += (s->size + PG - 1) / PG;
			}
			if (q->a == IPC_INFO_) {
				struct l_shminfo d = {.shmmax = SHMMAX, .shmmin = 1, .shmmni = SHMMNI, .shmseg = SHMMNI, .shmall = SHMMAX / PG};
				memcpy(q->d, &d, sizeof d);
			} else {
				struct l_shm_info d = {.used_ids = used, .tot = pages, .rss = pages};
				memcpy(q->d, &d, sizeof d);
			}
			return max;
		}
		struct shmseg *s = shm_id(q->id);
		if (!s) return -22;
		if (q->a == IPC_STAT_ || q->a == SHM_STAT_ || q->a == SHM_STAT_ANY_) {
			if (q->a != SHM_STAT_ANY_ && !allowed(&s->i.perm, q, 4)) return -13;
			struct l_shmid d = shm_stat(s);
			memcpy(q->d, &d, sizeof d);
			return q->a == IPC_STAT_ ? 0 : s->i.id;
		}
		if (q->a == SHM_LOCK_ || q->a == SHM_UNLOCK_) return 0;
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
	case OP_MSGGET: {  // a: key, c: flags
		int key = (int)q->a, flags = (int)q->c, n = 0;
		if (key)
			for (struct msgq *m = msgs; m; m = m->next)
				if (m->i.perm.key == key) return found(&m->i, flags, q);
		if (key && !(flags & IPC_CREAT_)) return -2;
		for (struct msgq *m = msgs; m; m = m->next) n++;
		if (n >= MSGMNI) return -28;
		struct msgq *m = calloc(1, sizeof *m);
		if (!m) return -12;
		ipc_init(&m->i, key, flags, q);
		m->qbytes = MSGMNB;
		m->next = msgs;
		msgs = m;
		return m->i.id;
	}
	case OP_MSGSND: return msgsnd_(caller, q, fd_in);
	case OP_MSGRCV: return msgrcv_(caller, q, fd_in);
	case OP_MSGWAIT: {  // a: tid; tell fd_in when the queue changes
		cancel(caller, (int)q->a);
		if (!msg_id(q->id)) return -22;
		struct waiter *w = malloc(sizeof *w);
		int d = w ? fcntl(fd_in, F_DUPFD_CLOEXEC, 3) : -1;
		if (d < 0) { free(w); return -12; }
		*w = (struct waiter){caller, (int)q->a, q->id, -1, 0, d, waiters};
		waiters = w;
		return 0;
	}
	case OP_MSGCTL: return msgctl_(q);
	case OP_PROC: return proc_text((int)q->a, fd_in);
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

// The socket a blocked caller waits on
static long wait_socket(int sv[2]) {
	if (socketpair(AF_UNIX, SOCK_DGRAM, 0, sv)) return lx_err(errno);
	int one = 1;
	setsockopt(sv[1], SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
	int sz = 16384;  // Darwin's default datagram is 2 KB: 500 semaphore operations take 3 [VERIFY] on iOS
	setsockopt(sv[0], SOL_SOCKET, SO_SNDBUF, &sz, sizeof sz);
	setsockopt(sv[1], SOL_SOCKET, SO_RCVBUF, &sz, sizeof sz);
	fcntl(sv[0], F_SETFD, FD_CLOEXEC);
	fcntl(sv[1], F_SETFD, FD_CLOEXEC);
	return 0;
}

// msgsnd, msgrcv: sends req (with the text's file) until it need not wait. Registers for a change first and then tries
// once more, so none is missed.
static long msg_call(struct lx_ipc *req, int fd) {
	struct lx_thread *t = lx_self();
	int sv[2] = {-1, -1}, armed = 0, waited = 0;
	long r;
	for (;;) {
		struct lx_ipc q = *req;
		r = ask(&q, fd, NULL);
		if (r != MSG_WAIT_) {
			if (r == -22 && waited) r = -43;  // EIDRM
			else *req = q;
			break;
		}
		if (atomic_load(&lx_exiting) || lx_signal_deliverable(t)) { r = -4; break; }
		if (!armed) {
			if (sv[0] < 0 && (r = wait_socket(sv))) break;
			struct lx_ipc w = {.op = OP_MSGWAIT, .id = req->id, .a = t->tid};
			if ((r = ask(&w, sv[1], NULL))) { if (r == -22) r = -43; break; }
			armed = waited = 1;
			continue;
		}
		struct pollfd p = {.fd = sv[0], .events = POLLIN};  // in slices, as semop
		char c;
		if (poll(&p, 1, 50) > 0 && recv(sv[0], &c, 1, MSG_DONTWAIT) == 1) armed = 0;
	}
	if (armed) {
		struct lx_ipc q = {.op = OP_SEMCANCEL, .a = t->tid};
		ask(&q, -1, NULL);
	}
	if (sv[0] >= 0) { close(sv[0]); close(sv[1]); }
	return r;
}

static long msgsnd_call(int id, const void *msg, uint64_t n, int flags) {
	if (id < 0 || n > MSGMAX) return -22;
	if (!msg) return -14;
	int64_t type = *(const int64_t *)msg;
	if (type < 1) return -22;
	int fd = lx_proc_tmp();
	if (fd < 0) return fd;
	struct lx_ipc q = {.op = OP_MSGSND, .id = id, .a = (int64_t)n, .b = type, .c = flags};
	long r = pwrite(fd, (const char *)msg + 8, n, 0) == (ssize_t)n ? msg_call(&q, fd) : -14;
	close(fd);
	return r;
}

static long msgrcv_call(int id, void *msg, uint64_t room, int64_t type, int flags) {
	if (id < 0 || (int64_t)room < 0) return -22;
	if (flags & MSG_COPY_) return -38;
	if (!msg) return -14;
	int fd = lx_proc_tmp();
	if (fd < 0) return fd;
	struct lx_ipc q = {.op = OP_MSGRCV, .id = id, .a = (int64_t)room, .b = type, .c = flags};
	long r = msg_call(&q, fd);
	if (r >= 0 && (lx_copy(msg, &q.b, 8) || pread(fd, (char *)msg + 8, (size_t)r, 0) != r)) r = -14;
	close(fd);
	return r;
}

static long msgctl_call(int id, int cmd, void *buf) {
	cmd &= ~0x100;  // IPC_64
	struct lx_ipc q = {.op = OP_MSGCTL, .id = id, .a = cmd};
	if (cmd == IPC_SET_) memcpy(q.d, buf, sizeof(struct l_msqid));
	long r = ask(&q, -1, NULL);
	if (r >= 0 && (cmd == IPC_STAT_ || cmd == MSG_STAT_ || cmd == MSG_STAT_ANY_)) memcpy(buf, q.d, sizeof(struct l_msqid));
	if (r >= 0 && (cmd == IPC_INFO_ || cmd == MSG_INFO_)) memcpy(buf, q.d, sizeof(struct l_msginfo));
	return r;
}

int lx_sysv_proc(const char *name, FILE *f) {
	static const char *const t[] = {"shm", "sem", "msg"};
	int k = 0;
	while (k < 3 && strcmp(name, t[k])) k++;
	if (k == 3) return 0;
	int fd = lx_proc_tmp();
	if (fd < 0) return 1;  // an empty file
	struct lx_ipc q = {.op = OP_PROC, .a = k};
	char b[4096];
	ssize_t n;
	if (!ask(&q, fd, NULL))
		for (off_t at = 0; (n = pread(fd, b, sizeof b, at)) > 0; at += n) fwrite(b, 1, (size_t)n, f);
	close(fd);
	return 1;
}

static long semop_call(int id, const struct sop *gops, size_t n, const struct timespec *timeout) {
	if (!n || id < 0) return -22;
	if (n > SEMOPM) return -7;  // E2BIG
	struct sop ops[SEMOPM];
	if (lx_copy(ops, gops, n * sizeof *ops)) return -14;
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
		if (sv[0] < 0 && (r = wait_socket(sv))) return r;
		if (n <= NSOPS) memcpy(q.d, ops, n * sizeof *ops);
		else {
			char old[sizeof(struct sop) * SEMOPM];
			while (recv(sv[1], old, sizeof old, MSG_DONTWAIT) > 0) {}  // ones the server never read (the set was gone)
			if (send(sv[0], ops, n * sizeof *ops, 0) != (ssize_t)(n * sizeof *ops)) { r = -12; break; }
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
	if (cmd == IPC_INFO_ || cmd == SEM_INFO_ || cmd == SEM_STAT_ || cmd == SEM_STAT_ANY_) {
		long r = ask(&q, -1, NULL);
		if (r >= 0) memcpy((void *)arg, q.d, cmd == IPC_INFO_ || cmd == SEM_INFO_ ? sizeof(struct l_seminfo) : sizeof(struct l_semid));
		return r;
	}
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
	case 186: {  // msgget(key, flags)
		struct lx_ipc q = {.op = OP_MSGGET, .a = (int32_t)a[0], .c = (int32_t)a[1]};
		return ask(&q, -1, NULL);
	}
	case 187: return msgctl_call((int)a[0], (int)a[1], (void *)a[2]);
	case 188: return msgrcv_call((int)a[0], (void *)a[1], a[2], (int64_t)a[3], (int)a[4]);  // msgrcv(id, msg, size, type, flags)
	case 189: return msgsnd_call((int)a[0], (const void *)a[1], a[2], (int)a[3]);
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
		if (v >= 0 && (cmd == IPC_STAT_ || cmd == SHM_STAT_ || cmd == SHM_STAT_ANY_)) memcpy((void *)a[2], q.d, sizeof(struct l_shmid));
		if (v >= 0 && cmd == IPC_INFO_) memcpy((void *)a[2], q.d, sizeof(struct l_shminfo));
		if (v >= 0 && cmd == SHM_INFO_) memcpy((void *)a[2], q.d, sizeof(struct l_shm_info));
		return v;
	}
	case 196: return shmat_((int)a[0], a[1], (int)a[2]);
	case 197: return a[0] & (PG - 1) ? -22 : lx_vm_shmdt(a[0]);
	}
	*handled = 0;
	return 0;
}
