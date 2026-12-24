// Processes: fork, vfork and execve into another host process, wait4, exit status. The new process starts from an image:
// lxk's state, and for a fork the mapping records. The kernel server hands it over with the descriptors (kernel.c, "host
// processes"). A fork's memory goes through a file, only the pages that would not read as zero (collect); the child maps
// them copy-on-write at the same addresses, code from the same signed wrappers and shared memory from the same files
// (whose descriptors travel in slots of the fd table that no guest fd uses), and resumes at the fork syscall's return
// with x0 = 0.
#include "lxk.h"
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include <time.h>
#include <unistd.h>

#define PG 0x4000ull
#define MAGIC 0x31676d696b786cull  // "lxkimg1"

_Atomic int lx_ppid = 1;
int lx_xsig = 17;  // lxk.h

#define NEPS 4096  // shortcut: registrations past this many are lost in a fork child
struct part { uint64_t off, n; };  // of an image: where, and how many
// The image of a new guest process, in one piece: this, then its parts
struct img_hdr {
	uint64_t magic, arena_lo, arena_hi;
	int32_t ppid, umask_, ss_flags, exec, pid, nice_;  // exec: no memory; start `exe` with args
	uint64_t blocked, tp, x18, ss_sp, ss_size;
	char cwd[1024], exe[1024], execfn[1024], jail[1024];
	char comm[16];               // fork from a thread with its own name: the child's
	int32_t xsig, strace;        // xsig: clone's exit signal
	uint64_t settid, cleartid;   // fork: CLONE_CHILD_SETTID / CLEARTID addresses
	uint64_t fds[LX_MAXFD / 64];  // bit i: the guest's fd i is among the descriptors, which are in this order
	int16_t fdfl[LX_MAXFD];      // tty * 2 + cloexec (lx_file.tty: -63..LX_DEV_DRM)
	uint8_t acts[LX_SIGACTS_SIZE];
	uint8_t regs[784];           // struct lx_regs + q0-q31, as at the fork syscall
	struct lx_cred cred;
	struct lx_sched sched;
	struct lx_rlim rlim[LX_RLIM_N];
	int32_t seccomp, timing;
	uint64_t t_fork, t_image;    // lx_now
	int32_t naio, nsfd;
	struct lx_aiosave aio[LX_NAIOSAVE];
	struct lx_sfsave sfd[64];    // signalfds: the new process makes its own
	// args: int32 argc and envc, then the strings. runs: the memory (struct lx_run) in the first descriptor. eps: epoll
	// fds and their entries (kqueues cannot be passed). sec: seccomp filters
	struct part args, vmas, runs, eps, sec;
};
struct img_vma { uint64_t start, end, off, sigoff, path; int32_t prot, kind, slot, shm, nowrite, wipe; };  // path: where in the image. slot: of its file

struct buf { uint8_t *p; size_t n, cap; int bad; };
static uint64_t put(struct buf *b, const void *p, size_t n, size_t align) {  // appends; -> where
	size_t at = (b->n + align - 1) & ~(align - 1);
	if (at + n > b->cap && !b->bad) {
		size_t cap = (at + n) * 2 + (32 << 10);
		void *q = realloc(b->p, cap);
		if (q) b->p = q, b->cap = cap; else b->bad = 1;
	}
	if (b->bad) return 0;
	memset(b->p + b->n, 0, at - b->n);
	memcpy(b->p + at, p, n);
	b->n = at + n;
	return at;
}

// The pages of private mapping m that a fork child does not find by itself, as runs that will lie in the memory file one
// after the other (*end: where its end is now): not those that read as zero in it anyway, a page the guest never touched
// (mincore: not resident, not compressed) and, for a fork child's own memory, did not come from the parent either. So a
// sparse heap or a thread stack costs what was touched, not its size.
// [VERIFY] on iOS: mincore reports compressed anonymous pages (MINCORE_PAGED_OUT).
static void collect(struct buf *b, const struct lx_vma *m, uint64_t *end, int *from) {
	uint64_t len = m->end - m->start, hp = (uint64_t)getpagesize(), np = len / hp;
	unsigned char few[256], *need = np <= sizeof few ? few : malloc(np);
	if (!need || !m->sparse || len % hp || mincore((void *)m->start, len, (void *)need)) {
		if (need != few) free(need);
		put(b, &(struct lx_run){m->start, m->end, *end}, sizeof(struct lx_run), 8);
		*end += len;
		return;
	}
	for (uint64_t p = 0; p < np; p++) need[p] &= 0x7f;  // Darwin's MINCORE_ANONYMOUS (0x80) is set on untouched pages too
	if (m->sparse == LX_SPARSE_IMG) {
		int i = *from;
		while (i < lx_img_nruns && lx_img_runs[i].end <= m->start) i++;
		for (*from = i; i < lx_img_nruns && lx_img_runs[i].start < m->end; i++) {
			uint64_t s = lx_img_runs[i].start > m->start ? lx_img_runs[i].start : m->start, e = lx_img_runs[i].end < m->end ? lx_img_runs[i].end : m->end;
			memset(need + (s - m->start) / hp, 1, (e - s) / hp);
		}
	}
	for (uint64_t i = 0, j; i < np; i = j) {
		for (j = i; j < np && !need[j] == !need[i]; j++) {}
		if (!need[i]) continue;
		put(b, &(struct lx_run){m->start + i * hp, m->start + j * hp, *end}, sizeof(struct lx_run), 8);
		*end += (j - i) * hp;
	}
	if (need != few) free(need);
}

// Writes them. Pages the host cannot read (EFAULT: e.g. a file mapping past its file's end, which faults on Linux too)
// are zero in the child, instead of failing the fork.
static int write_runs(int fd, const struct lx_run *r, size_t n) {
	struct iovec v[256];
	uint64_t hp = (uint64_t)getpagesize(), bad = 0;
	for (size_t i = 0, k; i < n; i += k) {
		uint64_t sum = 0;
		for (k = 0; k < 256 && i + k < n && (!k || sum + r[i + k].end - r[i + k].start < 1u << 30); k++) {
			v[k] = (struct iovec){(void *)r[i + k].start, r[i + k].end - r[i + k].start};
			sum += v[k].iov_len;
		}
		if (sum < 1u << 30 && pwritev(fd, v, (int)k, (off_t)r[i].off) == (ssize_t)sum) continue;
		for (size_t q = i; q < i + k; q++)
			for (uint64_t a = r[q].start, off = r[q].off; a < r[q].end; a += hp, off += hp) {
				if (pwrite(fd, (void *)a, hp, (off_t)off) == (ssize_t)hp) continue;
				static const char zero[0x4000];
				if (errno != EFAULT || pwrite(fd, zero, hp, (off_t)off) != (ssize_t)hp) { LOG("[lxk] fork: memory: %s", strerror(errno)); return -1; }
				bad++;
			}
	}
	if (bad) LOG("[lxk] fork: %llu unreadable page(s) left as zero", (unsigned long long)bad);
	return 0;
}

// Killed by a signal that dumps core, with a RLIMIT_CORE that allows one: 0x80. shortcut: said, but no file is written
static int core_bit(int sig) {
	const uint64_t dumps = 1ull << 3 | 1ull << 4 | 1ull << 5 | 1ull << 6 | 1ull << 7 | 1ull << 8 | 1ull << 11 | 1ull << 24 | 1ull << 25 | 1ull << 31;
	return sig < 32 && dumps >> sig & 1 && lx_rlim_cur(4) ? 0x80 : 0;
}

int lx_wait_status(int status) {
	return status <= -1000 ? ((-1000 - status) & 0x7f) | core_bit((-1000 - status) & 0x7f) : status < 0 ? (127 << 8) : (status & 0xff) << 8;
}

// ---- wait4 (the children are the kernel server's) ----
static _Atomic unsigned chld_gen;  // bumped by every child event
static pthread_mutex_t cl = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t cc = PTHREAD_COND_INITIALIZER;

void lx_child_event(int pid, int code, int status, int xsig) {  // from the server (root process: with its lock held)
	pthread_mutex_lock(&cl);
	atomic_fetch_add(&chld_gen, 1);  // before the signal: a waiter that sees SIGCHLD also sees this
	pthread_cond_broadcast(&cc);
	pthread_mutex_unlock(&cl);
	int sig = code >= 4 ? 17 : xsig;  // stops (a tracee's too) and continues are always SIGCHLD
	if (sig >= 1 && sig <= 64 && (code <= 3 || !lx_signal_nocldstop())) {
		struct lk_sinfo si = {.code = code, .a = (uint32_t)pid, .b = (uint32_t)status};  // si_pid, si_status
		lx_signal_send(NULL, sig, &si);
	}
	// SA_NOCLDWAIT / SIG_IGN: no zombie (the server does this itself for the root's children)
	if (code <= 3 && xsig == 17 && !lk_is_server() && lx_signal_nocldwait()) lk_reap(pid);
}

// options: Linux's; exited children only count with WEXITED (4), stops with WUNTRACED (2), continues with
// WCONTINUED (8).
static long wait4_(int pid, int32_t *wstatus, int options, void *rusage, uint32_t *uid) {
	struct lx_thread *t = lx_self();
	for (;;) {
		unsigned gen = atomic_load(&chld_gen);
		int sig = lx_signal_deliverable(t);  // before asking: a child or ECHILD goes first
		struct lk_wstat w;
		long r = lk_wait(pid, options, lx_signal_nocldwait(), &w);
		if (r > 0) {
			if (!(options & 0x1000000)) lx_cpu_reaped(w.cpu);  // WNOWAIT
			if (wstatus) *wstatus = w.ws;
			if (uid) *uid = w.uid;
			lx_rusage_put(rusage, w.cpu, NULL);
			if (rusage) ((uint64_t *)rusage)[4] = w.cpu[2];  // ru_maxrss
		}
		if (r || (options & 1)) return r;  // or WNOHANG
		if (sig) return -4;  // EINTR: pending before the server said there is nothing to report
		// sleep until a child event or a signal; the second is only a backstop
		for (int i = 0; i < 50 && atomic_load(&chld_gen) == gen && !lx_signal_deliverable(t); i++) {
			struct timespec ts;
			clock_gettime(CLOCK_REALTIME, &ts);
			ts.tv_nsec += 20 * 1000000;
			if (ts.tv_nsec >= 1000000000) { ts.tv_sec++; ts.tv_nsec -= 1000000000; }
			pthread_mutex_lock(&cl);
			if (atomic_load(&chld_gen) == gen) pthread_cond_timedwait(&cc, &cl, &ts);
			pthread_mutex_unlock(&cl);
		}
	}
}

// ---- fork / exec images (parent side) ----
// Starts process gpid from an image of this one. r: fork (memory, through file mem, and registers); else exec of
// path/argv/envp. Uses the current fd table (exec: without O_CLOEXEC fds), cwd, signal actions, mask. c: fork's clone.
// Returns the child's pid or -errno.
static long spawn_image(struct lx_regs *r, int mem, const char *path, const char *execfn, char *const argv[], char *const envp[],
                        int gpid, const struct lx_clone *c) {
	uint64_t t0 = lx_now();
	struct lx_thread *t = lx_self();
	struct lx_file *f = lx_files;
	struct img_hdr *h = calloc(1, sizeof *h);
	if (!h) return -12;
	struct buf b = {0}, runs = {0};
	put(&b, h, sizeof *h, 16);
	uint64_t flags = c ? c->flags : 0;
	h->magic = MAGIC;
	h->exec = !r;
	h->arena_lo = lx_arena_lo;
	h->arena_hi = lx_arena_hi;
	// exec from a vfork child keeps its parent; CLONE_PARENT: the new process is this one's sibling
	h->ppid = r && !(flags & 0x8000) ? lx_getpid() : lx_getppid();
	h->pid = gpid;
	mode_t um = umask(0);
	umask(um);
	h->umask_ = (int32_t)um;
	h->nice_ = lx_nice_get();
	h->blocked = t->blocked;
	h->tp = t->tp;
	h->x18 = t->x18;
	h->cred = lx_cred;
	h->sched = t->sched;
	memcpy(h->rlim, lx_rlimits(), sizeof h->rlim);
	h->strace = lx_strace;
	h->ss_sp = t->ss_sp; h->ss_size = t->ss_size; h->ss_flags = t->ss_flags;
	h->xsig = !r ? 17 : flags & 0x8000 ? lx_xsig : c->xsig;  // CLONE_PARENT: the caller's own exit signal
	if (flags & 0x1000000) h->settid = c->ctid;    // CLONE_CHILD_SETTID
	if (flags & 0x200000) h->cleartid = c->ctid;   // CLONE_CHILD_CLEARTID
	if (r && t != lx_main_thread && !t->vfork) memcpy(h->comm, t->comm, sizeof h->comm);
	snprintf(h->execfn, sizeof h->execfn, "%s", execfn ? execfn : "");
	snprintf(h->cwd, sizeof h->cwd, "%s", lx_fs_cwd());
	snprintf(h->jail, sizeof h->jail, "%s", lx_fs_jail());
	extern char lx_exe_path[];
	snprintf(h->exe, sizeof h->exe, "%s", r ? lx_exe_path : path);
	lx_signal_save(h->acts);
	if (flags & 0x100000000ull) lx_signal_clear_handlers(h->acts);  // CLONE_CLEAR_SIGHAND
	if (r) {
		// Child resumes at the svc stub's `ldp x16, x30, [sp], #push`: the stub's push is still below the guest sp.
		struct lx_regs *cr = (struct lx_regs *)h->regs;
		memcpy(h->regs, r, sizeof h->regs);
		cr->x[0] = 0;
		cr->sp = r->sp - lx_stub_push(r);
		if (c->stack) {  // the stub pops the guest's x16, x30 first: put them on the new stack (before the copy)
			uint64_t *top = (uint64_t *)(c->stack - lx_stub_push(r));
			top[0] = r->x[16];
			top[1] = r->x[30];
			cr->sp = (uint64_t)top;
		}
	}
	int hfd[LX_MAXFD], own[LX_MAXFD], out[LX_MAXFD + 1], nout = 0, eps = 0, sfds = 0, aio = 0, dups = lx_fd_fork(own);
	for (int i = 0; i < LX_MAXFD; i++) {
		hfd[i] = -1;
		if (own[i] < 0 || (!r && f[i].cloexec)) continue;
		h->fdfl[i] = (int16_t)(f[i].tty * 2 + (f[i].cloexec ? 1 : 0));
		// epoll fds are kqueues, which XNU will not pass to another process: a fork child makes them again from eps
		// (dbus-daemon --fork polls the epoll fd it made before forking)
		if (f[i].tty == LX_DEV_EPOLL) { eps = r != NULL; continue; }
		sfds |= f[i].tty == LX_DEV_SIGNALFD, aio |= f[i].aio;
		hfd[i] = own[i];
	}
	if (eps) {
		struct lx_epsave *e = calloc(NEPS, sizeof *e);
		if (e) h->eps.n = (uint64_t)lx_epoll_save(e, NEPS), h->eps.off = put(&b, e, h->eps.n * sizeof *e, 8);
		free(e);
	}
	if (sfds) h->nsfd = lx_signalfd_save(h->sfd, 64);
	if (aio) h->naio = lx_aio_save(h->aio, LX_NAIOSAVE);
	// one slot per distinct shared file (and access mode): records split by mprotect or munmap share it
	struct { dev_t dev; ino_t ino; int acc, slot; } sh[256];
	int nsh = 0, slot = 0, e = 0, from = 0;
	uint64_t end = 0;
	long rc = -12;
	if (r) lx_vm_lock(1);
	struct img_vma *v = calloc((size_t)(r ? lx_nvma : 0) + 1, sizeof *v);
	int nv = 0;
	for (int k = 0, i; v && k < (r ? lx_nvma : 0); k++) {
		const struct lx_vma *m = &lx_vmas[k];
		if (m->kind == LX_VMA_DEAD) continue;  // former code is unusable only where it was
		i = nv++;
		v[i] = (struct img_vma){.start = m->start, .end = m->end, .off = (uint64_t)m->off, .sigoff = m->sigoff,
		                        .prot = m->prot, .kind = m->kind, .shm = m->shm, .nowrite = m->nowrite, .wipe = m->wipe};
		if (m->path) v[i].path = put(&b, m->path, strlen(m->path) + 1, 1);
		if (m->kind == LX_VMA_ANON && (m->prot & PROT_READ) && !m->wipe) collect(&runs, m, &end, &from);
		if (m->kind != LX_VMA_SHARED) continue;
		struct stat st;
		int acc = fcntl(m->fd, F_GETFL) & O_ACCMODE, q = 0;
		if (fstat(m->fd, &st)) { b.bad = 1; break; }
		while (q < nsh && (sh[q].dev != st.st_dev || sh[q].ino != st.st_ino || sh[q].acc != acc)) q++;
		if (q == nsh) {
			while (slot < LX_MAXFD && own[slot] >= 0) slot++;
			if (slot == LX_MAXFD || nsh == 256) { LOG("[lxk] fork: too many shared mappings and fds"); b.bad = 1; break; }
			hfd[slot] = m->fd;
			sh[nsh].dev = st.st_dev; sh[nsh].ino = st.st_ino; sh[nsh].acc = acc; sh[nsh++].slot = slot++;
		}
		v[i].slot = sh[q].slot;
	}
	if (r) lx_vm_lock(0);
	if (!v || runs.bad || b.bad) b.bad = 1;
	else if (r) {
		h->vmas = (struct part){put(&b, v, sizeof *v * (size_t)nv, 8), (uint64_t)nv};
		h->runs = (struct part){put(&b, runs.p ? runs.p : (void *)v, runs.n, 8), runs.n / sizeof(struct lx_run)};
		if (h->runs.n) out[nout++] = mem, e = write_runs(mem, (struct lx_run *)(void *)runs.p, h->runs.n);
	} else {
		int32_t n[2] = {0, 0};
		while (argv && argv[n[0]]) n[0]++;
		while (envp && envp[n[1]]) n[1]++;
		h->args.off = put(&b, n, sizeof n, 8);
		for (int k = 0; k < n[0] + n[1]; k++) {
			const char *str = k < n[0] ? argv[k] : envp[k - n[0]];
			put(&b, str, strlen(str) + 1, 1);
		}
		h->args.n = b.n - h->args.off;
	}
	for (int i = 0; i < LX_MAXFD; i++) if (hfd[i] >= 0) h->fds[i / 64] |= 1ull << i % 64, out[nout++] = hfd[i];
	size_t secl;
	void *sec = lx_seccomp_save(t, &secl);
	h->seccomp = t->seccomp;
	if (secl && sec) h->sec = (struct part){put(&b, sec, secl, 8), secl};
	b.bad |= secl && !sec;
	free(sec);
	h->timing = lx_timing;
	h->t_fork = t0;
	uint64_t t1 = h->t_image = lx_now();
	rc = b.bad ? -12 : e ? -28 : 0;  // ENOSPC
	if (!rc) memcpy(b.p, h, sizeof *h), rc = lk_spawn(gpid, h->exec, h->xsig, b.p, b.n, out, nout);
	if (lx_timing)
		LOG("[lxk t] parent of %d (%s): image %u us (%zu KiB, %llu KiB of memory in %zu runs), spawn %u us", gpid, r ? "fork" : "exec",
		    lx_us(t0, t1), b.n >> 10, (unsigned long long)end >> 10, runs.n / sizeof(struct lx_run), lx_us(t1, lx_now()));
	for (int i = 0; dups && i < LX_MAXFD; i++) if (own[i] >= 0) close(own[i]);
	free(h), free(v), free(b.p), free(runs.p);
	return rc ? rc : gpid;
}

// The pidfd of a process being made (CLONE_PIDFD), installed for the parent only. -> 0 / -errno
static long give_pidfd(int pid, uint64_t at) {
	int h = -1;
	long e = lk_pidfd(pid, &h);
	if (e) return e;
	long g = lx_fd_install(h, 0, -1, 1, LX_DEV_PIDFD);
	if (g < 0) return g;
	int32_t n = (int32_t)g;
	if (!lx_copy((void *)at, &n, sizeof n)) return 0;
	lx_fd_close(n);
	return -14;
}

long lx_fork(struct lx_regs *r, const struct lx_clone *c) {
	uint64_t flags = c->flags;
	int32_t none = -1, g;
	if (flags & 0x1000 && lx_copy((void *)c->pidfd, &none, sizeof none)) return -14;
	if (flags & 0x1000 && !lx_fd_room(1)) return -24;  // CLONE_PIDFD
	int mem = -1, pid = lk_alloc_fork((flags & 0x8000) != 0, &mem), ph = -1;
	if (pid < 0) return pid;
	long e = 0;
	struct lx_thread *t = lx_self();
	int ev = flags & 0x4000 ? 2 : c->xsig == 17 ? 1 : 3, followed = 0;  // PTRACE_EVENT_VFORK, FORK, CLONE
	if (t->pt) {  // the server knows the child is traced before it starts
		struct lx_pt *cp = lx_pt_child(t, pid, ev);
		followed = cp != NULL;
		lx_pt_free(cp);
	}
	if (flags & 0x1000) e = lk_pidfd(pid, &ph);  // before the child runs; installed after the copy: the parent's only
	if (!e && lx_vm_has_shm()) lx_sysv_fork(pid);  // counted before fork returns, as on Linux
	if (!e) e = spawn_image(r, mem, NULL, NULL, NULL, NULL, pid, c);
	if (mem >= 0) close(mem);
	if (e < 0) {
		LOG("[lxk] fork failed: %ld", e);
		if (ph >= 0) close(ph);
		lk_exit(pid);
		return e;
	}
	if (ph >= 0) g = (int32_t)lx_fd_install(ph, 0, -1, 1, LX_DEV_PIDFD), lx_copy((void *)c->pidfd, &g, sizeof g);
	if (flags & 0x100000) lx_copy((void *)c->ptid, &pid, 4);  // CLONE_PARENT_SETTID: after the copy, the parent's only
	if (followed) lx_pt_forked(t, r, ev, pid);
	return e;
}

// ---- vfork: the child runs on the parent's thread and memory until execve or exit ----
// Linux vfork without CLONE_FILES/CLONE_SIGHAND/CLONE_FS: the child gets its own copy of the fd table, signal
// actions and cwd. Only the calling thread is suspended: the parent's other threads keep running on the parent's
// state (Go's netpoller polls its epoll fd while the child closes it at exec), so the child's copies live in this
// save (struct lx_vview, found through t->vfork) and the process-wide ones are never touched.
struct vsave {
	struct lx_vview v;  // first: lx_vview() casts t->vfork
	uint8_t regs[784], child[784];
	mode_t um;
	uint64_t blocked;
	struct lx_sched sched;
	struct lx_filter *filter;
	uint8_t seccomp;
	struct lx_cred cred;  // the child's set*id and setgroups are its own (Go sets credentials in a vfork child)
	struct lx_pt *pt;  // the parent's tracing state (the child has its own, on the same thread)
	int pid;  // the child's guest pid, from the start (ash puts it in the job's process group before exec)
	int ppid;  // its getppid: the caller, or the caller's parent (CLONE_PARENT)
	struct vsave *prev;
	struct lx_thread hold;  // the parent's own pending signals, meanwhile
};

int lx_getpid(void) {
	struct lx_thread *t = lx_self();
	return t && t->vfork ? ((struct vsave *)t->vfork)->pid : lx_pid;
}

int lx_getppid(void) {
	struct lx_thread *t = lx_self();
	return t && t->vfork ? ((struct vsave *)t->vfork)->ppid : lx_ppid;
}

long lx_vfork(struct lx_regs *r, const struct lx_clone *cl) {
	struct lx_thread *t = lx_self();
	uint64_t newsp = cl->stack, flags = cl->flags;
	if (flags & 0x1000 && !lx_fd_room(1)) return -24;  // CLONE_PIDFD
	free(t->vfork_done);
	t->vfork_done = NULL;
	struct vsave *s = malloc(sizeof *s);
	if (!s) return -12;
	s->pid = lk_alloc_pid(2, (flags & 0x8000) != 0);  // caller = the parent (t->vfork not set yet)
	if (s->pid < 0) { long e = s->pid; free(s); return e; }
	memcpy(s->regs, r, sizeof s->regs);
	lx_fd_vfork_copy(s->v.files);  // from the caller's view (an outer vfork child's own, if nested)
	lx_signal_save(s->v.acts);
	if (flags & 0x100000000ull) lx_signal_clear_handlers(s->v.acts);  // CLONE_CLEAR_SIGHAND
	s->ppid = flags & 0x8000 ? lx_getppid() : lx_getpid();
	snprintf(s->v.cwd, sizeof s->v.cwd, "%s", lx_fs_cwd());
	snprintf(s->v.jail, sizeof s->v.jail, "%s", lx_fs_jail());
	memcpy(s->v.rl, lx_rlimits(), sizeof s->v.rl);
	s->um = umask(0);
	umask(s->um);
	s->blocked = t->blocked;
	s->sched = t->sched;
	s->filter = atomic_load(&t->filter), s->seccomp = t->seccomp;
	s->cred = lx_cred;  // shortcut: process-wide, the parent's other threads see the child's ids until it execs
	// after the child's table was copied: the pidfd is the parent's only
	if (flags & 0x1000) {
		long e = give_pidfd(s->pid, cl->pidfd);
		if (e) { lx_fd_vfork_drop(s->v.files); lk_exit(s->pid); free(s); return e; }
	}
	if (flags & 0x100000) lx_copy((void *)cl->ptid, &s->pid, 4);  // (Linux, too, does not mind a bad address here)
	struct lx_pt *cp = NULL;
	if (t->pt) {  // the parent's event stop comes before the child runs
		cp = lx_pt_child(t, s->pid, 2);
		if (cp) lx_pt_forked(t, r, 2, s->pid);
	}
	s->pt = t->pt;
	t->pt = cp;
	atomic_store(&s->hold.pending, 0);
	lx_signal_move(t, &s->hold);
	s->prev = t->vfork;
	t->vfork = s;
	struct lx_regs *c = (struct lx_regs *)s->child;
	memcpy(s->child, r, sizeof s->child);
	c->x[0] = 0;
	uint64_t *top = (uint64_t *)((newsp ? newsp : r->sp) - lx_stub_push(r));  // the stub pops guest x16/x30 first
	top[0] = r->x[16];
	top[1] = r->x[30];
	c->sp = (uint64_t)top;
	lx_pt_first_stop(t, c);
	t->in_sys = 0;
	lxk_resume_q(c);
}

// died: the child ended without exec, with Linux wait status ws
uint64_t lx_vfork_mask(const struct lx_thread *t) {
	const struct vsave *s = t->vfork;
	while (s && s->prev) s = s->prev;
	return s ? s->blocked : t->blocked;
}

static void vfork_finish(struct lx_thread *t, int pid, int died, int ws) __attribute__((noreturn));
static void vfork_finish(struct lx_thread *t, int pid, int died, int ws) {
	struct vsave *s = t->vfork;
	t->vfork = s->prev;
	lx_fd_vfork_drop(s->v.files);
	// shortcut: umask is the host's, process-wide: a child's umask() is seen by the parent's other threads until here
	umask(s->um);
	t->blocked = s->blocked;
	t->sched = s->sched;
	atomic_store(&t->filter, s->filter), t->seccomp = s->seccomp;
	lx_pt_free(t->pt);
	t->pt = s->pt;
	lx_cred = s->cred;
	if (died) lk_die(pid, ws);  // now: SIGCHLD must meet the parent's signal actions, not the child's
	struct lx_regs *p = (struct lx_regs *)s->regs;
	p->x[0] = (uint64_t)pid;
	uint64_t *top = (uint64_t *)(p->sp - lx_stub_push(p));  // the child ran on this stack: put the stub's push back
	top[0] = p->x[16];
	top[1] = p->x[30];
	p->sp = (uint64_t)top;
	if (t->pt) p->x[0] = (uint64_t)lx_pt_leave(t, p, pid);
	t->vfork_done = s;  // freed at the next vfork: lxk_resume_q still reads it
	lx_signal_thread_drop(t, 0);  // the child's
	lx_signal_move(&s->hold, t);
	uint64_t sp = p->sp;
	p->sp += lx_stub_push(p);
	lx_on_syscall_return(t, p, (long)p->x[0]);  // the signals that came meanwhile
	p->sp = sp;
	lxk_resume_q(p);
}

long lx_vfork_exec(struct lx_thread *t, const char *path, const char *execfn, char *const argv[], char *const envp[]) {
	// the child's own table and actions: handlers go; a failed exec leaves them (the child reports the error)
	uint8_t acts[LX_SIGACTS_SIZE];
	lx_signal_save(acts);
	lx_signal_exec();
	long pid = spawn_image(NULL, -1, path, execfn, argv, envp, ((struct vsave *)t->vfork)->pid, NULL);
	if (pid < 0) { lx_signal_load(acts); return pid; }
	vfork_finish(t, (int)pid, 0, 0);
}

void lx_vfork_exit(struct lx_thread *t, int status) {
	vfork_finish(t, ((struct vsave *)t->vfork)->pid, 1, lx_wait_status(status));
}

// ---- fork / exec images (child side) ----
uint64_t lx_t_fork, lx_t_image;

static void common_restore(const struct img_hdr *h, const int *gfd, struct lx_thread *t) {
	static const int none[3] = {-1, -1, -1};
	lx_fd_init(none, 0);
	for (int i = 0; i < LX_MAXFD; i++)
		if (gfd[i] >= 0) lx_fd_install(gfd[i], 0, i, h->fdfl[i] & 1, (h->fdfl[i] - (h->fdfl[i] & 1)) / 2);
	lx_fs_set_cwd(h->cwd);
	lx_fs_set_jail(h->jail);  // after the cwd: that is the path from the real root
	umask((mode_t)h->umask_);
	lx_nice_set(h->nice_);
	lx_signal_load(h->acts);
	lx_signalfd_restore(h->sfd, h->nsfd, h->fdfl);  // before epoll entries are made again
	extern char lx_exe_path[];
	snprintf(lx_exe_path, 1024, "%s", h->exe);
	lx_ppid = h->ppid;
	lx_pid = h->pid;
	t->tid = h->pid;
	t->blocked = h->blocked;
	t->sched = h->sched;
	lx_cred = h->cred;
	memcpy(lx_rlimits(), h->rlim, sizeof h->rlim);
	lx_cpu_limit();
	lx_xsig = h->xsig;
	lx_proc_forget();
	lx_aio_restore(h->aio, h->naio);  // after lx_pid: it watches what this process owns
	if (h->strace > lx_strace) lx_strace = h->strace;
}

// regs->sp / regs->pad = initial sp / entry
static int exec_restore(const struct img_hdr *h, const int *gfd, struct lx_thread *t, struct lx_regs *regs) {
	const uint8_t *b = (const uint8_t *)h;
	int32_t n[2];
	memcpy(n, b + h->args.off, sizeof n);
	char **vec = calloc((size_t)n[0] + (size_t)n[1] + 2, sizeof *vec), *p = (char *)b + h->args.off + sizeof n;
	if (!vec) return -1;
	for (int k = 0, j = 0; k < n[0] + n[1]; k++, j++) {
		if (k == n[0]) j++;  // NULL between argv and envp
		vec[j] = p;
		p += strlen(p) + 1;
	}
	common_restore(h, gfd, t);
	int e = lx_load(h->exe, h->execfn, vec, vec + n[0] + 1, &regs->pad, &regs->sp);
	if (e) LOG("[lxk] exec %s: %d", h->exe, e);
	free(vec);
	return e ? -1 : 0;
}

static int fork_restore(const struct img_hdr *h, int *gfd, int mem, struct lx_thread *t, void *regs) {
	const uint8_t *b = (const uint8_t *)h;
	const struct img_vma *v = (const void *)(b + h->vmas.off);
	const struct lx_run *r = (const void *)(b + h->runs.off);
	size_t nr = h->runs.n;
	int e = 0;
	for (size_t i = 0, k = 0; i < h->vmas.n && !e; i++) {
		uint64_t len = v[i].end - v[i].start;
		const char *path = (const char *)b + v[i].path;
		long a;
		switch (v[i].kind) {
		case LX_VMA_EXEC: {
			a = lx_vm_map(v[i].start, len, v[i].prot, 0, -1, (int64_t)v[i].off, 1, LX_VMA_EXEC, path);
			if (a == -11) {  // not there from an earlier guest
				char own[1200];
				int w = lx_wrapper_open(path, own, v[i].sigoff);
				a = w < 0 ? w : lx_vm_map(v[i].start, len, v[i].prot, 0, w, (int64_t)v[i].off, 1, LX_VMA_EXEC, own);
				if (w >= 0) close(w);
			}
			if (a < 0) LOG("[lxk] fork child: %s: %ld", path, a);
			if (a < 0) e = -1; else ((struct lx_vma *)lx_vm_find((uint64_t)a))->sigoff = v[i].sigoff;
			break;
		}
		case LX_VMA_SHARED:
			a = v[i].slot >= LX_MAXFD || gfd[v[i].slot] < 0  // never anonymous memory in its place
			        ? -9 : lx_vm_map(v[i].start, len, v[i].prot, 1, gfd[v[i].slot], (int64_t)v[i].off, 1, LX_VMA_SHARED, NULL);
			if (a < 0) e = -1;
			else {
				struct lx_vma *m = (struct lx_vma *)lx_vm_find((uint64_t)a);
				m->shm = v[i].shm;  // the server counted it at fork
				m->nowrite = v[i].nowrite;
			}
			break;
		default: {
			size_t k0 = k;
			while (k < nr && r[k].start < v[i].end) k++;
			if (lx_vm_map_image(v[i].start, len, v[i].prot, mem, r + k0, (int)(k - k0)) < 0) e = -1;
			else ((struct lx_vma *)lx_vm_find(v[i].start))->wipe = v[i].wipe;
		}
		}
	}
	for (size_t i = 0; i < h->vmas.n; i++) {  // the records hold their own dups
		int k = v[i].slot;
		if (v[i].kind == LX_VMA_SHARED && gfd[k] >= 0) { close(gfd[k]); gfd[k] = -1; }
	}
	struct lx_run *mine = malloc(nr * sizeof *mine + 1);
	if (mine) memcpy(mine, r, nr * sizeof *mine), lx_vm_set_runs(mine, (int)nr);
	if (e || !mine) { LOG("[lxk] fork child: mapping failed"); return -1; }
	common_restore(h, gfd, t);
	lx_epoll_restore((const void *)(b + h->eps.off), (int)h->eps.n, h->fdfl);
	t->tp = h->tp;
	t->x18 = h->x18;
	memcpy(t->comm, h->comm, sizeof t->comm);
	if (h->settid && lx_vm_prot(h->settid) > 0 && lx_vm_prot(h->settid) & 2) *(int32_t *)h->settid = h->pid;
	t->clear_child_tid = h->cleartid;
	t->ss_sp = h->ss_sp; t->ss_size = h->ss_size; t->ss_flags = h->ss_flags;
	memcpy(regs, h->regs, sizeof h->regs);
	return 0;
}

int lx_image_restore(struct lx_job *j, struct lx_thread *t, void *regs) {
	const struct img_hdr *h = j->data;
	int gfd[LX_MAXFD], k = 0, mem = -1, e = -1;
	if (j->len >= sizeof *h && h->magic == MAGIC && h->arena_lo == lx_arena_lo && h->arena_hi == lx_arena_hi) {
		if (h->runs.n && j->nfd) mem = j->fds[k++];
		for (int i = 0; i < LX_MAXFD; i++) gfd[i] = h->fds[i / 64] >> i % 64 & 1 && k < j->nfd ? j->fds[k++] : -1;
		lx_timing = h->timing;  // the load of an exec image is timed too
		lx_t_fork = h->t_fork;
		lx_t_image = h->t_image;
		t->seccomp = (uint8_t)h->seccomp;  // the filters: without them it must not run
		e = h->sec.n ? lx_seccomp_load(t, (const uint8_t *)h + h->sec.off, h->sec.n) : 0;
		if (!e) e = h->exec ? exec_restore(h, gfd, t, regs) : fork_restore(h, gfd, mem, t, regs);
		if (!e) e = h->exec;
	} else LOG("[lxk] bad image");
	if (mem >= 0) close(mem);
	while (k < j->nfd) close(j->fds[k++]);
	free(j->fds), free(j->data);
	return e;
}

int lx_image_fits(const struct lx_job *j) {
	const struct img_hdr *h = j->data;
	if (j->len < sizeof *h || h->exec) return 1;  // (the restore reports a bad one)
	const struct img_vma *v = (const void *)((const uint8_t *)j->data + h->vmas.off);
	int ok = 1;
	for (size_t i = 0; ok && i < h->vmas.n; i++)
		ok = lx_vm_fits(v[i].start, v[i].end, v[i].kind, (const char *)j->data + v[i].path, (int64_t)v[i].off);
	return ok;
}

long sys_process(long nr, struct lx_regs *r, int *handled) {
	*handled = 1;
	switch (nr) {
	case 260:  // WNOHANG WUNTRACED WCONTINUED __WNOTHREAD __WALL __WCLONE
		if ((uint32_t)r->x[2] & ~0xe000000bu) return -22;
		return wait4_((int)r->x[0], (int32_t *)r->x[1], (int)r->x[2] | 4, (void *)r->x[3], NULL);
	case 95: {  // waitid(idtype, id, siginfo, options, rusage): P_ALL 0, P_PID 1, P_PGID 2, P_PIDFD 3
		int idt = (int)r->x[0], id = (int)r->x[1], opt = (int)r->x[3], ws = 0, nb = 0;
		uint8_t *si = (uint8_t *)r->x[2];
		if ((uint32_t)opt & ~0xe100000fu || !(opt & (2 | 4 | 8))) return -22;  // needs WSTOPPED, WEXITED or WCONTINUED
		if (idt < 0 || idt > 3) return -22;
		if (idt == 3) {
			nb = lx_fd_tty(id) == LX_DEV_PIDFD_NB && !(opt & 1);
			if ((id = lx_pidfd_pid(id)) < 0) return id;
			idt = 1;
		} else if (idt == 1 ? id <= 0 : idt == 2 && id < 0) return -22;
		int wp = idt == 1 ? id : idt == 2 ? (id > 0 ? -id : 0) : -1;
		uint32_t uid = 0;
		long pid = wait4_(wp, &ws, opt | nb, (void *)r->x[4], &uid);
		if (pid < 0) return pid;
		if (nb && !pid) return -11;  // EAGAIN: PIDFD_NONBLOCK
		if (si) {
			memset(si, 0, 128);
			if (pid > 0) {
				// CLD_CONTINUED, CLD_STOPPED, CLD_DUMPED, CLD_KILLED, CLD_EXITED
				int code = ws == 0xffff ? 6 : (ws & 0xff) == 0x7f ? 5 : ws & 0x7f ? ws & 0x80 ? 3 : 2 : 1;
				*(int32_t *)si = 17;                          // si_signo SIGCHLD
				*(int32_t *)(si + 8) = code;                  // si_code
				*(int32_t *)(si + 16) = (int32_t)pid;         // si_pid
				*(uint32_t *)(si + 20) = uid;                 // si_uid
				*(int32_t *)(si + 24) = code == 6 ? 18 : code == 2 || code == 3 ? ws & 0x7f : (ws >> 8) & 0xff;  // si_status
			}
		}
		return 0;
	}
	case 173: return lx_getppid();
	}
	*handled = 0;
	return 0;
}
