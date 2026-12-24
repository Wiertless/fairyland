// Processes: fork into a fresh host process (cfg->spawn: posix_spawn on macOS, an extension process on iOS),
// wait4, exit status. fork writes an image file: lxk state + mapping records + the contents of private readable
// memory (only pages that would not read as zero: see write_mem); the child maps that data copy-on-write at the same
// addresses (no eager copy), maps code from the same signed wrappers and shared memory from the same files (their
// fds travel in slots of the fd table that no guest fd uses), and resumes at the fork syscall's return with x0 = 0.
// Exit status goes over a pipe to the kernel server, which keeps the process tree (kernel.c).
#include "lxk.h"
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/event.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define PG 0x4000ull
#define MAGIC 0x31676d696b786cull  // "lxkimg1"

_Atomic int lx_ppid = 1;
int lx_xsig = 17;  // lxk.h

#define NEPS 4096  // shortcut: registrations past this many are lost in a fork child
struct img_hdr {
	uint64_t magic, arena_lo, arena_hi;
	int32_t ppid, nvma, umask_, nfd, ss_flags, exec, pid, nice_;  // exec: no memory; start `exe` with the argv/envp blob
	uint64_t blocked, tp, x18, ss_sp, ss_size;
	char cwd[1024], exe[1024], execfn[1024], jail[1024];
	char comm[16];                 // fork from a thread with its own name: the child's
	int32_t xsig;                  // fork: clone's exit signal
	uint64_t settid, cleartid;     // fork: CLONE_CHILD_SETTID / CLEARTID addresses
	int16_t fdfl[LX_MAXFD];  // tty * 2 + cloexec (lx_file.tty: -63..LX_DEV_DRM)
	uint8_t acts[LX_SIGACTS_SIZE];
	uint8_t regs[784];       // struct lx_regs + q0-q31, as at the fork syscall
	int32_t neps, pad_;            // entries of eps
	struct lx_cred cred;
	struct lx_sched sched;
	struct lx_rlim rlim[LX_RLIM_N];
	int32_t strace, tries;      // tries: processes that had no room for this fork's arena (lxk_image_place)
	uint64_t secoff, seclen;    // seccomp filters (seccomp.c), after everything else
	int32_t seccomp, pad5_;
	int32_t timing, pad2_;
	uint64_t t_fork, t_image;   // lx_now
	int32_t naio, pad4_;
	struct lx_aiosave aio[LX_NAIOSAVE];
	int32_t nsfd, pad3_;
	struct lx_sfsave sfd[64];   // signalfds: the new process makes its own
	// fork: epoll fds and their entries (kqueues cannot be passed). Last, as only the used ones are written and read
	struct lx_epsave eps[NEPS];
};
struct img_vma { uint64_t start, end, off, sigoff, data; int32_t prot, kind, pathlen, slot, shm, nowrite, wipe; };  // slot: in fds

static int write_all(int fd, const void *p, size_t n, off_t off) {
	const uint8_t *b = p;
	while (n) {
		ssize_t k = pwrite(fd, b, n, off);
		if (k <= 0) return -1;
		b += k; n -= (size_t)k; off += k;
	}
	return 0;
}

static int read_all(int fd, void *p, size_t n, off_t off) {
	uint8_t *b = p;
	while (n) {
		ssize_t k = pread(fd, b, n, off);
		if (k <= 0) return -1;
		b += k; n -= (size_t)k; off += k;
	}
	return 0;
}

// Writes a private range's pages to img at data, skipping those that read as zero in the child anyway (left as
// holes: the child maps the image privately, holes read as zero): a page the guest never touched (mincore: not
// resident, not compressed) and, for memory mapped from this process's own fork image, not data in that file
// either. A sparse heap or a thread stack costs what was touched, not its size.
// [VERIFY] on iOS: mincore reports compressed anonymous pages (MINCORE_PAGED_OUT), APFS keeps holes (SEEK_DATA).
// A run of guest memory into the fork image. Pages the host can't read (EFAULT: e.g. a file mapping past its
// file's end, which faults on Linux too) are left as holes, read as zero by the child, instead of failing the fork.
static int write_run(int img, const struct lx_vma *m, uint64_t a, uint64_t n, off_t off) {
	if (!write_all(img, (const void *)a, n, off)) return 0;
	if (errno != EFAULT) { LOG("[lxk] fork: image write %s+%#llx: %s", m->path ? m->path : "(anon)", (unsigned long long)(a - m->start), strerror(errno)); return -1; }
	uint64_t hp = (uint64_t)getpagesize(), bad = 0;
	for (uint64_t o = 0; o < n; o += hp)
		if (write_all(img, (const void *)(a + o), hp, off + (off_t)o)) {
			if (errno != EFAULT) return -1;
			bad++;
		}
	LOG("[lxk] fork: %llu unreadable page(s) in %s left as zero", (unsigned long long)bad, m->path ? m->path : "(anon)");
	return 0;
}

static int write_mem(int img, const struct lx_vma *m, uint64_t data) {
	uint64_t len = m->end - m->start, hp = (uint64_t)getpagesize(), np = len / hp;
	unsigned char *need = m->sparse && !(len % hp) ? malloc(np) : NULL;
	if (!need || mincore((void *)m->start, len, (void *)need)) { free(need); return write_run(img, m, m->start, len, (off_t)data); }
	for (uint64_t p = 0; p < np; p++) need[p] &= 0x7f;  // Darwin's MINCORE_ANONYMOUS (0x80) is set on untouched pages too
	if (m->sparse == LX_SPARSE_IMG) {
		off_t e = (off_t)(m->off + (int64_t)len);
		for (off_t o = (off_t)m->off; o < e;) {
			off_t d = lseek(lx_img_fd, o, SEEK_DATA), hole;
			if (d < 0 && errno == ENXIO) break;  // no data past o
			if (d < 0) d = o, hole = e;          // no SEEK_DATA here: all data
			else if (d >= e) break;
			else if ((hole = lseek(lx_img_fd, d, SEEK_HOLE)) < 0 || hole > e) hole = e;
			for (uint64_t p = (uint64_t)(d - m->off) / hp; p < np && p * hp < (uint64_t)(hole - m->off); p++) need[p] = 1;
			o = hole;
		}
	}
	int r = 0;
	for (uint64_t i = 0, j; i < np && !r; i = j) {
		for (j = i; j < np && !need[j] == !need[i]; j++) {}
		if (need[i]) r = write_run(img, m, m->start + i * hp, (j - i) * hp, (off_t)(data + i * hp));
	}
	free(need);
	return r;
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
// Writes an image to a new unlinked file and starts a process from it. r: fork (memory + registers); else exec of
// path/argv/envp. Uses the current fd table (exec: without O_CLOEXEC fds), cwd, signal actions, mask. flags, ctid:
// fork's clone. Returns the child's pid or -errno.
static long spawn_image(struct lx_regs *r, const char *path, const char *execfn, char *const argv[], char *const envp[],
                        int gpid, const struct lx_clone *c) {
	const struct lxk_config *cfg = lxk_cfg;
	if (!cfg->spawn) return -38;
	uint64_t t0 = lx_now();
	struct lx_thread *t = lx_self();
	static _Atomic int seq;
	char tmp[1200];
	snprintf(tmp, sizeof tmp, "%s/img.%d.%d", cfg->cache, getpid(), atomic_fetch_add(&seq, 1));
	int img = open(tmp, O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
	if (img < 0) return lx_err(errno);
	unlink(tmp);

	int nv = r ? lx_nvma : 0;
	struct img_hdr *h = calloc(1, sizeof *h);
	struct img_vma *v = calloc((size_t)nv + 1, sizeof *v);
	if (!h || !v) { free(h); free(v); close(img); return -12; }
	h->magic = MAGIC;
	h->exec = !r;
	h->arena_lo = lx_arena_lo;
	h->arena_hi = lx_arena_hi;
	uint64_t flags = c ? c->flags : 0;
	// exec from a vfork child keeps its parent; CLONE_PARENT: the new process is this one's sibling
	h->ppid = r && !(flags & 0x8000) ? lx_getpid() : lx_getppid();
	h->pid = gpid;
	h->nvma = nv;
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
	int hfd[LX_MAXFD];
	struct timespec z = {0, 0};
	for (int i = 0; i < LX_MAXFD; i++) {
		hfd[i] = !r && lx_files[i].host >= 0 && lx_files[i].cloexec ? -1 : lx_fd_host(i);
		// epoll fds are kqueues, which XNU will not pass to another process (posix_spawn dup2 -> EBADF): a fork
		// child rebuilds them from h->eps (dbus-daemon --fork polls the epoll fd it made before forking)
		if (hfd[i] >= 0 && kevent(hfd[i], NULL, 0, NULL, 0, &z) == 0) {
			hfd[i] = -1;
			h->fdfl[i] = (int16_t)(lx_files[i].tty * 2 + (lx_files[i].cloexec ? 1 : 0));
		}
		if (hfd[i] >= 0) {
			h->nfd = i + 1;
			h->fdfl[i] = (int16_t)(lx_files[i].tty * 2 + (lx_files[i].cloexec ? 1 : 0));
		}
	}
	if (r) h->neps = lx_epoll_save(h->eps, NEPS);
	h->nsfd = lx_signalfd_save(h->sfd, 64);
	h->naio = lx_aio_save(h->aio, LX_NAIOSAVE);
	// one slot per distinct shared file (and access mode): records split by mprotect or munmap share it
	struct { dev_t dev; ino_t ino; int acc, slot; } sh[256];
	int nsh = 0, slot = 0;
	for (int i = 0; i < nv; i++) {
		if (lx_vmas[i].kind != LX_VMA_SHARED) continue;
		struct stat st;
		int fd = lx_vmas[i].fd, acc = fcntl(fd, F_GETFL) & O_ACCMODE, k = 0;
		if (fstat(fd, &st)) goto toomany;
		while (k < nsh && (sh[k].dev != st.st_dev || sh[k].ino != st.st_ino || sh[k].acc != acc)) k++;
		if (k == nsh) {
			while (slot < LX_MAXFD && (lx_fd_host(slot) >= 0)) slot++;
			if (slot == LX_MAXFD || nsh == 256) goto toomany;
			hfd[slot] = fd;
			if (slot >= h->nfd) h->nfd = slot + 1;
			sh[nsh].dev = st.st_dev; sh[nsh].ino = st.st_ino; sh[nsh].acc = acc; sh[nsh++].slot = slot++;
		}
		v[i].slot = sh[k].slot;
	}
	int e = 0;
	uint64_t off = sizeof *h + sizeof *v * (uint64_t)nv;
	if (!r) {  // argv/envp blob: int32 argc, envc, then NUL-terminated strings
		int32_t n[2] = {0, 0};
		while (argv && argv[n[0]]) n[0]++;
		while (envp && envp[n[1]]) n[1]++;
		e = write_all(img, n, sizeof n, (off_t)off);
		off += sizeof n;
		for (int k = 0; k < n[0] + n[1] && !e; k++) {
			const char *str = k < n[0] ? argv[k] : envp[k - n[0]];
			e = write_all(img, str, strlen(str) + 1, (off_t)off);
			off += strlen(str) + 1;
		}
	}
	// fork: vma table, paths, then 16K-aligned data
	uint64_t data = off;
	for (int i = 0; i < nv; i++) if (lx_vmas[i].path) data += strlen(lx_vmas[i].path) + 1;
	data = (data + PG - 1) & ~(PG - 1);
	for (int i = 0; i < nv && !e; i++) {
		const struct lx_vma *m = &lx_vmas[i];
		v[i] = (struct img_vma){.start = m->start, .end = m->end, .off = (uint64_t)m->off, .sigoff = m->sigoff,
		                        .prot = m->prot, .kind = m->kind, .slot = v[i].slot, .shm = m->shm,
		                        .nowrite = m->nowrite, .wipe = m->wipe};
		if (m->path) {
			v[i].pathlen = (int32_t)strlen(m->path) + 1;
			e = write_all(img, m->path, (size_t)v[i].pathlen, (off_t)off);
			off += (uint64_t)v[i].pathlen;
		}
		if (m->kind == LX_VMA_ANON && (m->prot & PROT_READ) && !m->wipe) {
			v[i].data = data;
			e = e || write_mem(img, m, data);
			data += m->end - m->start;
		}
	}
	if (r) e = e || ftruncate(img, (off_t)data);  // trailing holes: mapped by the child, so inside the file
	size_t secl;
	void *sec = lx_seccomp_save(t, &secl);
	h->seccomp = t->seccomp;
	if (secl) h->secoff = data, h->seclen = secl, e = e || !sec || write_all(img, sec, secl, (off_t)data);
	free(sec);
	h->timing = lx_timing;
	h->t_fork = t0;
	uint64_t t1 = h->t_image = lx_now(), imgsz = 0;
	struct stat ist;
	if (lx_timing && !fstat(img, &ist)) imgsz = (uint64_t)ist.st_blocks * 512 / 1024;
	e = e || write_all(img, h, offsetof(struct img_hdr, eps) + (size_t)h->neps * sizeof *h->eps, 0) || (nv && write_all(img, v, sizeof *v * (size_t)nv, sizeof *h));
	int nfd = h->nfd, xsig = h->xsig;
	free(h);
	free(v);
	if (e) { close(img); return -28; }  // ENOSPC

	int sp[2];
	if (pipe(sp)) { int er = errno; close(img); return lx_err(er); }
	fcntl(sp[0], F_SETFD, FD_CLOEXEC);
	fcntl(sp[1], F_SETFD, FD_CLOEXEC);
	lk_pending(gpid, !r);
	int kfd = lk_newconn();
	int hp = kfd < 0 ? -24 : cfg->spawn(cfg, img, hfd, nfd, sp[1], kfd);
	if (kfd >= 0) close(kfd);
	close(sp[1]);
	close(img);
	uint64_t t2 = lx_now();
	if (hp >= 0) lk_watch(gpid, xsig, sp[0]);
	close(sp[0]);
	if (lx_timing)
		LOG("[lxk t] parent of %d (%s): image %u us (%llu KiB on disk), spawn %u us, watch %u us", gpid, r ? "fork" : "exec",
		    lx_us(t0, t1), (unsigned long long)imgsz, lx_us(t1, t2), lx_us(t2, lx_now()));
	return hp < 0 ? hp : gpid;
toomany:
	LOG("[lxk] fork: too many shared mappings and fds");
	free(h);
	free(v);
	close(img);
	return -12;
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
	int pid = lk_alloc_pid(0, (flags & 0x8000) != 0), ph = -1;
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
	if (!e) e = spawn_image(r, NULL, NULL, NULL, NULL, pid, c);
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
	long pid = spawn_image(NULL, path, execfn, argv, envp, ((struct vsave *)t->vfork)->pid, NULL);
	if (pid < 0) { lx_signal_load(acts); return pid; }
	vfork_finish(t, (int)pid, 0, 0);
}

void lx_vfork_exit(struct lx_thread *t, int status) {
	vfork_finish(t, ((struct vsave *)t->vfork)->pid, 1, lx_wait_status(status));
}

// ---- fork / exec images (child side) ----
// The filters a new process starts with. -1: it must not run
static int seccomp_restore(int img, const struct img_hdr *h, struct lx_thread *t) {
	t->seccomp = (uint8_t)h->seccomp;
	if (!h->seclen) return 0;
	void *b = malloc(h->seclen);
	int e = !b || read_all(img, b, h->seclen, (off_t)h->secoff) || lx_seccomp_load(t, b, h->seclen) ? -1 : 0;
	free(b);
	return e;
}
uint64_t lx_t_fork, lx_t_image;

static void common_restore(const struct img_hdr *h, const int *fds, int nfds, struct lx_thread *t) {
	static const int none[3] = {-1, -1, -1};
	lx_fd_init(none, 0);
	for (int i = 0; i < nfds && i < LX_MAXFD; i++)
		if (fds[i] >= 0) lx_fd_install(fds[i], 0, i, h->fdfl[i] & 1, (h->fdfl[i] - (h->fdfl[i] & 1)) / 2);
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
	lx_timing |= h->timing;
}

// Exec image: returns 1 with regs->sp / regs->pad = initial sp / entry.
static int exec_restore(int img, struct img_hdr *h, const int *fds, int nfds, struct lx_thread *t, void *regs) {
	int32_t n[2];
	struct stat st;
	char *blob = NULL, **vec = NULL;
	int r = -1;
	if (fstat(img, &st) || read_all(img, n, sizeof n, sizeof *h)) goto out;
	size_t bl = (size_t)st.st_size - sizeof *h - sizeof n;
	blob = malloc(bl + 1);
	vec = calloc((size_t)n[0] + (size_t)n[1] + 2, sizeof *vec);
	if (!blob || !vec || read_all(img, blob, bl, (off_t)(sizeof *h + sizeof n))) goto out;
	blob[bl] = 0;
	char *p = blob;
	for (int k = 0, j = 0; k < n[0] + n[1]; k++, j++) {
		if (k == n[0]) j++;  // NULL between argv and envp
		vec[j] = p;
		p += strlen(p) + 1;
	}
	if (lx_vm_init(0, 0)) goto out;
	lx_vm_reset(0, 0);
	common_restore(h, fds, nfds, t);
	if (seccomp_restore(img, h, t)) goto out;
	struct lx_regs *rr = regs;
	uint64_t entry, sp;
	int e = lx_load(h->exe, h->execfn, vec, vec + n[0] + 1, &entry, &sp);
	if (e) { LOG("[lxk] exec %s: %d", h->exe, e); goto out; }
	rr->sp = sp;
	rr->pad = entry;
	r = 1;
out:
	free(blob);
	free(vec);
	free(h);
	return r;
}

static struct img_hdr *read_hdr(int img) {  // NULL: no image
	struct img_hdr *h = malloc(sizeof *h);
	size_t n = offsetof(struct img_hdr, eps);
	if (h && !read_all(img, h, n, 0) && h->magic == MAGIC && h->neps >= 0 && h->neps <= NEPS &&
	    !read_all(img, h->eps, (size_t)h->neps * sizeof *h->eps, (off_t)n)) return h;
	free(h);
	return NULL;
}

int lxk_image_is_exec(int img) {
	struct img_hdr *h = read_hdr(img);
	int r = h && h->exec;
	free(h);
	return r;
}

// For a new process (iOS): can it take this image? Reserves the arena a fork needs. 0: something of the host's is in
// the way here, another process has another layout. After some tries 1, so that the fork fails instead of going round.
int lxk_image_place(int img) {
	struct img_hdr *h = read_hdr(img);
	if (!h) return 1;  // the restore reports it
	int ok = h->exec || !lx_vm_init(h->arena_lo, h->arena_hi - h->arena_lo);
	if (!ok) {
		LOG("[lxk] arena %#llx not available here (try %d)", (unsigned long long)h->arena_lo, h->tries + 1);
		ok = ++h->tries >= 8;
		write_all(img, &h->tries, sizeof h->tries, offsetof(struct img_hdr, tries));
	}
	free(h);
	return ok;
}

int lxk_image_fits(int img) {
	struct img_hdr *h = read_hdr(img);
	if (!h) return 0;
	int ok = h->exec || (lx_arena_lo == h->arena_lo && lx_arena_hi == h->arena_hi);
	struct img_vma *v = ok && !h->exec ? calloc((size_t)h->nvma + 1, sizeof *v) : NULL;
	if (v && read_all(img, v, sizeof *v * (size_t)h->nvma, sizeof *h)) ok = 0;
	uint64_t off = sizeof *h + sizeof *v * (uint64_t)h->nvma;
	for (int i = 0; v && ok && i < h->nvma; i++) {
		char path[1200] = "", own[1200];
		if (v[i].pathlen) {
			if (v[i].pathlen > (int)sizeof path || read_all(img, path, (size_t)v[i].pathlen, (off_t)off)) { ok = 0; break; }
			off += (uint64_t)v[i].pathlen;
		}
		if (v[i].kind == LX_VMA_DEAD) continue;
		uint64_t ino = 0;
		if (v[i].kind == LX_VMA_EXEC) {
			int w = lx_exec_open(path, own);
			struct stat st;
			if (w >= 0 && !fstat(w, &st)) ino = (uint64_t)st.st_ino;
			if (w >= 0) close(w);
		}
		ok = lx_vm_fits(v[i].start, v[i].end, v[i].kind, own, (int64_t)v[i].off, ino);
	}
	free(v);
	free(h);
	return ok;
}

int lx_fork_restore(int img, const int *fds, int nfds, struct lx_thread *t, void *regs) {
	struct img_hdr *h = read_hdr(img);
	if (!h) { LOG("[lxk] fork image: bad header"); return -1; }
	lx_timing = h->timing;  // the load of an exec image is timed too
	lx_t_fork = h->t_fork;
	lx_t_image = h->t_image;
	if (h->exec) return exec_restore(img, h, fds, nfds, t, regs);
	if (lx_vm_init(h->arena_lo, h->arena_hi - h->arena_lo)) {
		LOG("[lxk] fork child: arena %#llx not available", (unsigned long long)h->arena_lo);
		free(h);
		return -1;
	}
	lx_vm_reset(0, 0);
	struct img_vma *v = calloc((size_t)h->nvma + 1, sizeof *v);
	if (!v || read_all(img, v, sizeof *v * (size_t)h->nvma, sizeof *h)) { free(v); free(h); return -1; }
	uint64_t off = sizeof *h + sizeof *v * (uint64_t)h->nvma;
	int e = 0, gfd[LX_MAXFD];  // the guest's fds: fds without the shared memory slots
	for (int i = 0; i < LX_MAXFD; i++) gfd[i] = i < nfds ? fds[i] : -1;
	for (int i = 0; i < h->nvma && !e; i++) {
		char path[1200] = "";
		if (v[i].pathlen) {
			if (v[i].pathlen > (int)sizeof path || read_all(img, path, (size_t)v[i].pathlen, (off_t)off)) { e = -1; break; }
			off += (uint64_t)v[i].pathlen;
		}
		uint64_t len = v[i].end - v[i].start;
		long a;
		switch (v[i].kind) {
		case LX_VMA_EXEC: {
			char own[1200];
			int w = lx_exec_open(path, own);
			if (w < 0 || (w = lx_wrapper_register(w, own, v[i].sigoff)) < 0) { LOG("[lxk] fork child: %s", path); e = -1; break; }
			snprintf(path, sizeof path, "%s", own);
			a = lx_vm_map(v[i].start, len, v[i].prot, 0, w, (int64_t)v[i].off, 1, LX_VMA_EXEC, path);
			close(w);
			if (a < 0) e = -1;
			break;
		}
		case LX_VMA_DEAD: lx_vm_add_dead(v[i].start, v[i].end); break;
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
		default:
			if (v[i].data) a = lx_vm_map(v[i].start, len, v[i].prot, 0, img, (int64_t)v[i].data, 1, LX_VMA_ANON, NULL);
			else a = lx_vm_map(v[i].start, len, v[i].prot, 0, -1, 0, 1, LX_VMA_ANON, NULL);
			if (a < 0) e = -1;
			else {
				struct lx_vma *m = (struct lx_vma *)lx_vm_find((uint64_t)a);
				if (v[i].data) m->sparse = LX_SPARSE_IMG;
				m->wipe = v[i].wipe;
			}
		}
	}
	for (int i = 0; i < h->nvma; i++) {  // the records hold their own dups
		int k = v[i].slot;
		if (v[i].kind == LX_VMA_SHARED && k < nfds && gfd[k] >= 0) { close(gfd[k]); gfd[k] = -1; }
	}
	free(v);
	if (e) { free(h); LOG("[lxk] fork child: mapping failed"); return -1; }
	lx_img_fd = fcntl(img, F_DUPFD_CLOEXEC, 3);  // this process's forks skip its holes (write_mem)
	if (lx_img_fd < 0) for (int i = 0; i < lx_nvma; i++) if (lx_vmas[i].sparse == LX_SPARSE_IMG) lx_vmas[i].sparse = 0;

	common_restore(h, gfd, nfds, t);
	if (seccomp_restore(img, h, t)) { free(h); LOG("[lxk] fork child: seccomp filters lost"); return -1; }
	lx_epoll_restore(h->eps, h->neps, h->fdfl);
	t->tp = h->tp;
	t->x18 = h->x18;
	memcpy(t->comm, h->comm, sizeof t->comm);
	if (h->settid && lx_vm_prot(h->settid) > 0 && lx_vm_prot(h->settid) & 2) *(int32_t *)h->settid = h->pid;
	t->clear_child_tid = h->cleartid;
	t->ss_sp = h->ss_sp; t->ss_size = h->ss_size; t->ss_flags = h->ss_flags;
	memcpy(regs, h->regs, sizeof h->regs);
	free(h);
	return 0;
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
