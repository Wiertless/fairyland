// Processes: fork into a fresh host process (cfg->spawn: posix_spawn on macOS, an extension process on iOS),
// wait4, exit status. fork writes an image file: lxk state + mapping records + the contents of private readable
// memory (only pages that would not read as zero: see write_mem); the child maps that data copy-on-write at the same
// addresses (no eager copy), maps code from the same signed wrappers and shared memory from the same files (their
// fds travel in slots of the fd table that no guest fd uses), and resumes at the fork syscall's return with x0 = 0.
// Exit status comes back over a pipe.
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

int lx_ppid = 1;
int lx_xsig = 17;  // lxk.h

struct img_hdr {
	uint64_t magic, arena_lo, arena_hi;
	int32_t ppid, nvma, umask_, nfd, ss_flags, exec, pid, nice_;  // exec: no memory; start `exe` with the argv/envp blob
	uint64_t blocked, tp, x18, ss_sp, ss_size;
	char cwd[1024], exe[1024], execfn[1024];
	char comm[16];                 // fork from a thread with its own name: the child's
	int32_t xsig;                  // fork: clone's exit signal
	uint64_t settid, cleartid;     // fork: CLONE_CHILD_SETTID / CLEARTID addresses
	int16_t fdfl[LX_MAXFD];  // tty * 2 + cloexec (lx_file.tty: -63..LX_DEV_DRM)
	uint8_t acts[LX_SIGACTS_SIZE];
	uint8_t regs[784];       // struct lx_regs + q0-q31, as at the fork syscall
	int32_t neps, pad_;
	struct lx_cred cred;
	int32_t strace, pad2_;
	struct lx_epsave eps[512];  // fork: epoll fds and their entries (kqueues cannot be passed)
	int32_t nsfd, pad3_;
	struct lx_sfsave sfd[64];   // signalfds: the new process makes its own
};
struct img_vma { uint64_t start, end, off, sigoff, data; int32_t prot, kind, pathlen, slot, shm, pad; };  // slot: in fds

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

int lx_wait_status(int status) {
	return status <= -1000 ? ((-1000 - status) & 0x7f) : status < 0 ? (127 << 8) : (status & 0xff) << 8;
}

// ---- children and wait4 ----
struct child { int pid, pgid, sfd, done, ws, xsig; uint64_t cpu[2]; struct child *next; };  // cpu: its lx_cpu_total, ns
static struct child *children;
static pthread_mutex_t cl = PTHREAD_MUTEX_INITIALIZER;
int lx_child_exists(int pid) {
	pthread_mutex_lock(&cl);
	struct child *c = children;
	while (c && c->pid != pid) c = c->next;
	pthread_mutex_unlock(&cl);
	return c != NULL;
}
int lx_children_pending(void) { pthread_mutex_lock(&cl); int n = children != NULL; pthread_mutex_unlock(&cl); return n; }
static pthread_cond_t cc = PTHREAD_COND_INITIALIZER;

static void *watch(void *p) {  // one per child: its status pipe gets {ws, xsig, cpu[2]} at exit, or EOF if it died
	struct child *c = p;
	struct { int32_t ws, xsig; uint64_t cpu[2]; } m = {0};
	ssize_t n = read(c->sfd, &m, sizeof m);
	int ws = n >= 4 ? m.ws : 9;  // host process gone without a status: SIGKILL
	close(c->sfd);
	pthread_mutex_lock(&cl);
	c->ws = ws;
	if (n == sizeof m) memcpy(c->cpu, m.cpu, sizeof c->cpu), c->xsig = m.xsig;  // an exec made it SIGCHLD
	c->done = 1;
	int pid = c->pid, xsig = c->xsig, reap = xsig == 17 && lx_signal_nocldwait();
	if (reap) {  // SA_NOCLDWAIT / SIG_IGN: no zombie; a wait4 blocked on it sees ECHILD
		for (struct child **pp = &children; *pp; pp = &(*pp)->next)
			if (*pp == c) { *pp = c->next; break; }
	}
	pthread_cond_broadcast(&cc);
	pthread_mutex_unlock(&cl);
	if (reap) { uint64_t cpu[2] = {c->cpu[0], c->cpu[1]}; free(c); lk_exit(pid); lx_cpu_reaped(cpu); }
	int sig = ws & 0x7f;  // Linux wait status: low 7 bits = terminating signal, else exit code in bits 8-15
	if (xsig == 17) lx_sigchld_note(pid, sig ? 2 : 1, sig ? sig : (ws >> 8) & 0xff);  // CLD_KILLED / CLD_EXITED
	if (xsig >= 1 && xsig <= 64) lx_signal_process(xsig);  // SIGCHLD, or what clone asked for
	return NULL;
}

// Refreshes children's pgids; RPCs run without holding cl.
static void refresh_pgids(void) {
	int pids[256], n = 0;
	pthread_mutex_lock(&cl);
	for (struct child *c = children; c && n < 256; c = c->next) pids[n++] = c->pid;
	pthread_mutex_unlock(&cl);
	long pgs[256];
	for (int i = 0; i < n; i++) pgs[i] = lk_getpgid(pids[i]);
	pthread_mutex_lock(&cl);
	for (struct child *c = children; c; c = c->next)
		for (int i = 0; i < n; i++) if (pids[i] == c->pid && pgs[i] > 0) c->pgid = (int)pgs[i];
	pthread_mutex_unlock(&cl);
}

// options: Linux's; exited children only count with WEXITED (4). Stops and continues are never reported.
// nowait (waitid WNOWAIT): report the child but leave it waitable
static long wait4_(int pid, int32_t *wstatus, int options, void *rusage, int nowait) {
	struct lx_thread *t = lx_self();
	int want_pg = pid < -1 ? -pid : 0;
	if (pid == 0) {
		long g = lk_getpgid(lx_getpid());
		if (g > 0) want_pg = (int)g;  // RPC failed: wait for any child rather than none
	}
	for (;;) {
		if (want_pg) refresh_pgids();
		pthread_mutex_lock(&cl);
		int any = 0;
		for (struct child **pp = &children; *pp; pp = &(*pp)->next) {
			struct child *c = *pp;
			if (pid > 0 && c->pid != pid) continue;
			if (want_pg && c->pgid != want_pg) continue;
			if (c->done && !(options & 4)) continue;  // a zombie is no child to wait for without WEXITED
			// __WCLONE: only children whose exit signal is not SIGCHLD, else only the others; __WALL: both
			if (!(options & 0x40000000) && (c->xsig != 17) != !!(options & 0x80000000)) continue;
			any = 1;
			if (!c->done) continue;
			int r = c->pid, ws = c->ws;
			uint64_t cpu[2] = {c->cpu[0], c->cpu[1]};
			if (!nowait) { *pp = c->next; free(c); }
			pthread_mutex_unlock(&cl);
			if (!nowait) { lk_exit(r); lx_cpu_reaped(cpu); }  // reaped: gone from /proc now (its connection may close later)
			if (wstatus) *wstatus = ws;
			lx_rusage_put(rusage, cpu, NULL);
			return r;
		}
		if (!any) { pthread_mutex_unlock(&cl); return -10; }  // ECHILD
		if (!(options & 1) && lx_signal_deliverable(t)) {  // EINTR, only once no child has anything to report
			pthread_mutex_unlock(&cl);
			return -4;
		}
		if (options & 1) {  // WNOHANG
			pthread_mutex_unlock(&cl);
			// The kernel server forgets a child (its pidfd becomes readable) just before its status reaches us:
			// a WNOHANG wait after that must find it, so wait out the gap.
			if (pid <= 0 || lk_getpgid(pid) != -3) return 0;
			pthread_mutex_lock(&cl);
		}
		struct timespec ts;
		clock_gettime(CLOCK_REALTIME, &ts);
		ts.tv_nsec += 20 * 1000000;
		if (ts.tv_nsec >= 1000000000) { ts.tv_sec++; ts.tv_nsec -= 1000000000; }
		pthread_cond_timedwait(&cc, &cl, &ts);
		pthread_mutex_unlock(&cl);
	}
}

// ---- fork / exec images (parent side) ----
static void add_child(int pid, int sfd, int done, int ws, int xsig) {
	struct child *c = calloc(1, sizeof *c);
	long pg = lk_getpgid(pid);
	c->pid = pid; c->pgid = pg > 0 ? (int)pg : (int)lk_getpgid(lx_getpid());
	c->sfd = sfd; c->done = done; c->ws = ws; c->xsig = xsig;
	pthread_mutex_lock(&cl);
	c->next = children;
	children = c;
	pthread_mutex_unlock(&cl);
	if (done) { lx_signal_process(17); return; }
	pthread_t th;
	pthread_attr_t at;
	pthread_attr_init(&at);
	pthread_attr_setdetachstate(&at, PTHREAD_CREATE_DETACHED);
	pthread_create(&th, &at, watch, c);
	pthread_attr_destroy(&at);
}

// Writes an image to a new unlinked file and starts a process from it. r: fork (memory + registers); else exec of
// path/argv/envp. Uses the current fd table (exec: without O_CLOEXEC fds), cwd, signal actions, mask. flags, ctid:
// fork's clone. Returns the child's pid or -errno.
static long spawn_image(struct lx_regs *r, const char *path, const char *execfn, char *const argv[], char *const envp[],
                        int gpid, uint64_t flags, uint64_t ctid) {
	const struct lxk_config *cfg = lxk_cfg;
	if (!cfg->spawn) return -38;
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
	h->ppid = r ? lx_getpid() : lx_pid;  // exec from a vfork child: its parent is this process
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
	h->strace = lx_strace;
	h->ss_sp = t->ss_sp; h->ss_size = t->ss_size; h->ss_flags = t->ss_flags;
	h->xsig = r ? (int32_t)(flags & 0xff) : 17;
	if (flags & 0x1000000) h->settid = ctid;    // CLONE_CHILD_SETTID
	if (flags & 0x200000) h->cleartid = ctid;   // CLONE_CHILD_CLEARTID
	if (r && t != lx_main_thread && !t->vfork) memcpy(h->comm, t->comm, sizeof h->comm);
	snprintf(h->execfn, sizeof h->execfn, "%s", execfn ? execfn : "");
	snprintf(h->cwd, sizeof h->cwd, "%s", lx_fs_cwd());
	extern char lx_exe_path[];
	snprintf(h->exe, sizeof h->exe, "%s", r ? lx_exe_path : path);
	lx_signal_save(h->acts);
	if (r) {
		// Child resumes at the svc stub's `ldp x16, x30, [sp], #push`: the stub's push is still below the guest sp.
		struct lx_regs *cr = (struct lx_regs *)h->regs;
		memcpy(h->regs, r, sizeof h->regs);
		cr->x[0] = 0;
		cr->sp = r->sp - lx_stub_push(r);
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
	if (r) h->neps = lx_epoll_save(h->eps, 512);
	h->nsfd = lx_signalfd_save(h->sfd, 64);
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
		                        .prot = m->prot, .kind = m->kind, .slot = v[i].slot, .shm = m->shm};
		if (m->path) {
			v[i].pathlen = (int32_t)strlen(m->path) + 1;
			e = write_all(img, m->path, (size_t)v[i].pathlen, (off_t)off);
			off += (uint64_t)v[i].pathlen;
		}
		if (m->kind == LX_VMA_ANON && (m->prot & PROT_READ)) {
			v[i].data = data;
			e = e || write_mem(img, m, data);
			data += m->end - m->start;
		}
	}
	if (r) e = e || ftruncate(img, (off_t)data);  // trailing holes: mapped by the child, so inside the file
	e = e || write_all(img, h, sizeof *h, 0) || (nv && write_all(img, v, sizeof *v * (size_t)nv, sizeof *h));
	int nfd = h->nfd, xsig = h->xsig;
	free(h);
	free(v);
	if (e) { close(img); return -28; }  // ENOSPC

	int sp[2];
	if (pipe(sp)) { int er = errno; close(img); return lx_err(er); }
	fcntl(sp[0], F_SETFD, FD_CLOEXEC);
	fcntl(sp[1], F_SETFD, FD_CLOEXEC);
	lk_pending(gpid);
	int kfd = lk_newconn();
	int hp = kfd < 0 ? -24 : cfg->spawn(cfg, img, hfd, nfd, sp[1], kfd);
	if (kfd >= 0) close(kfd);
	close(sp[1]);
	close(img);
	if (hp < 0) { close(sp[0]); return hp; }
	add_child(gpid, sp[0], 0, 0, xsig);
	return gpid;
toomany:
	LOG("[lxk] fork: too many shared mappings and fds");
	free(h);
	free(v);
	close(img);
	return -12;
}

long lx_fork(struct lx_regs *r, uint64_t flags, uint64_t ptid, uint64_t ctid) {
	int pid = lk_alloc_pid(0);
	if (pid < 0) return pid;
	if (lx_vm_has_shm()) lx_sysv_fork(pid);  // counted before fork returns, as on Linux
	long e = spawn_image(r, NULL, NULL, NULL, NULL, pid, flags, ctid);
	if (e < 0) { LOG("[lxk] fork failed: %ld", e); lk_exit(pid); }
	else if (flags & 0x100000) *(int32_t *)ptid = pid;  // CLONE_PARENT_SETTID: after the copy, the parent's only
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
	struct lx_cred cred;  // the child's set*id and setgroups are its own (Go sets credentials in a vfork child)
	int pid;  // the child's guest pid, from the start (ash puts it in the job's process group before exec)
	struct vsave *prev;
};

int lx_getpid(void) {
	struct lx_thread *t = lx_self();
	return t && t->vfork ? ((struct vsave *)t->vfork)->pid : lx_pid;
}

long lx_vfork(struct lx_regs *r, uint64_t newsp, uint64_t ptid) {
	struct lx_thread *t = lx_self();
	free(t->vfork_done);
	t->vfork_done = NULL;
	struct vsave *s = malloc(sizeof *s);
	if (!s) return -12;
	s->pid = lk_alloc_pid(0);  // caller = the parent (t->vfork not set yet)
	if (s->pid < 0) { long e = s->pid; free(s); return e; }
	memcpy(s->regs, r, sizeof s->regs);
	lx_fd_vfork_copy(s->v.files);  // from the caller's view (an outer vfork child's own, if nested)
	lx_signal_save(s->v.acts);
	snprintf(s->v.cwd, sizeof s->v.cwd, "%s", lx_fs_cwd());
	s->um = umask(0);
	umask(s->um);
	s->blocked = t->blocked;
	s->cred = lx_cred;  // shortcut: process-wide, the parent's other threads see the child's ids until it execs
	if (ptid) *(int32_t *)ptid = s->pid;
	s->prev = t->vfork;
	t->vfork = s;
	struct lx_regs *c = (struct lx_regs *)s->child;
	memcpy(s->child, r, sizeof s->child);
	c->x[0] = 0;
	uint64_t *top = (uint64_t *)((newsp ? newsp : r->sp) - lx_stub_push(r));  // the stub pops guest x16/x30 first
	top[0] = r->x[16];
	top[1] = r->x[30];
	c->sp = (uint64_t)top;
	t->in_sys = 0;
	lxk_resume_q(c);
}

static void vfork_finish(struct lx_thread *t, int pid) __attribute__((noreturn));
static void vfork_finish(struct lx_thread *t, int pid) {
	struct vsave *s = t->vfork;
	t->vfork = s->prev;
	lx_fd_vfork_drop(s->v.files);
	// shortcut: umask is the host's, process-wide: a child's umask() is seen by the parent's other threads until here
	umask(s->um);
	t->blocked = s->blocked;
	lx_cred = s->cred;
	struct lx_regs *p = (struct lx_regs *)s->regs;
	p->x[0] = (uint64_t)pid;
	uint64_t *top = (uint64_t *)(p->sp - lx_stub_push(p));  // the child ran on this stack: put the stub's push back
	top[0] = p->x[16];
	top[1] = p->x[30];
	p->sp = (uint64_t)top;
	t->vfork_done = s;  // freed at the next vfork: lxk_resume_q still reads it
	t->in_sys = 0;
	lxk_resume_q(p);
}

long lx_vfork_exec(struct lx_thread *t, const char *path, const char *execfn, char *const argv[], char *const envp[]) {
	// the child's own table and actions: handlers go; a failed exec leaves them (the child reports the error)
	uint8_t acts[LX_SIGACTS_SIZE];
	lx_signal_save(acts);
	lx_signal_exec();
	long pid = spawn_image(NULL, path, execfn, argv, envp, ((struct vsave *)t->vfork)->pid, 0, 0);
	if (pid < 0) { lx_signal_load(acts); return pid; }
	vfork_finish(t, (int)pid);
}

void lx_vfork_exit(struct lx_thread *t, int status) {
	int pid = ((struct vsave *)t->vfork)->pid;
	lk_exit(pid);
	add_child(pid, -1, 1, lx_wait_status(status), 17);
	vfork_finish(t, pid);
}

// ---- fork / exec images (child side) ----
static void common_restore(const struct img_hdr *h, const int *fds, int nfds, struct lx_thread *t) {
	static const int none[3] = {-1, -1, -1};
	lx_fd_init(none, 0);
	for (int i = 0; i < nfds && i < LX_MAXFD; i++)
		if (fds[i] >= 0) lx_fd_install(fds[i], 0, i, h->fdfl[i] & 1, (h->fdfl[i] - (h->fdfl[i] & 1)) / 2);
	lx_fs_set_cwd(h->cwd);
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
	lx_cred = h->cred;
	lx_xsig = h->xsig;
	lx_proc_forget();
	if (h->strace > lx_strace) lx_strace = h->strace;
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

int lxk_image_is_exec(int img) {
	struct img_hdr h;
	return !read_all(img, &h, sizeof h, 0) && h.magic == MAGIC && h.exec;
}

int lxk_image_fits(int img) {
	struct img_hdr *h = malloc(sizeof *h);
	if (!h || read_all(img, h, sizeof *h, 0) || h->magic != MAGIC) { free(h); return 0; }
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
	struct img_hdr *h = malloc(sizeof *h);
	if (!h || read_all(img, h, sizeof *h, 0) || h->magic != MAGIC) { free(h); LOG("[lxk] fork image: bad header"); return -1; }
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
			else ((struct lx_vma *)lx_vm_find((uint64_t)a))->shm = v[i].shm;  // the server counted it at fork
			break;
		default:
			if (v[i].data) a = lx_vm_map(v[i].start, len, v[i].prot, 0, img, (int64_t)v[i].data, 1, LX_VMA_ANON, NULL);
			else a = lx_vm_map(v[i].start, len, v[i].prot, 0, -1, 0, 1, LX_VMA_ANON, NULL);
			if (a < 0) e = -1;
			else if (v[i].data) ((struct lx_vma *)lx_vm_find((uint64_t)a))->sparse = LX_SPARSE_IMG;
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
		return wait4_((int)r->x[0], (int32_t *)r->x[1], (int)r->x[2] | 4, (void *)r->x[3], 0);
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
		long pid = wait4_(wp, &ws, opt | nb, (void *)r->x[4], (opt & 0x1000000) != 0);
		if (pid < 0) return pid;
		if (nb && !pid) return -11;  // EAGAIN: PIDFD_NONBLOCK
		if (si) {
			memset(si, 0, 128);
			if (pid > 0) {
				int killed = (ws & 0x7f) != 0;
				*(int32_t *)si = 17;                          // si_signo SIGCHLD
				*(int32_t *)(si + 8) = killed ? 2 : 1;        // si_code CLD_KILLED / CLD_EXITED
				*(int32_t *)(si + 16) = (int32_t)pid;         // si_pid
				*(int32_t *)(si + 24) = killed ? ws & 0x7f : (ws >> 8) & 0xff;  // si_status
			}
		}
		return 0;
	}
	case 173: {  // getppid: a vfork child's parent is the process (or outer vfork child) that called vfork
		struct vsave *s = lx_self()->vfork;
		return !s ? lx_ppid : s->prev ? s->prev->pid : lx_pid;
	}
	}
	*handled = 0;
	return 0;
}
