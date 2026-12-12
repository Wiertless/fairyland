// Processes: fork into a fresh host process (cfg->spawn: posix_spawn on macOS, an extension process on iOS),
// wait4, exit status. fork writes an image file: lxk state + mapping records + the contents of private readable
// memory; the child maps that data copy-on-write at the same addresses (no eager copy), maps code from the same
// signed wrappers, and resumes at the fork syscall's return with x0 = 0. Exit status comes back over a pipe.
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
#include <time.h>
#include <unistd.h>

#define PG 0x4000ull
#define MAGIC 0x31676d696b786cull  // "lxkimg1"

int lx_ppid = 1;

struct img_hdr {
	uint64_t magic, arena_lo, arena_hi;
	int32_t ppid, nvma, umask_, nfd, ss_flags, pad;
	uint64_t blocked, tp, x18, ss_sp, ss_size;
	char cwd[1024], exe[1024];
	uint8_t fdfl[LX_MAXFD];  // bit 0 cloexec, bit 1 tty
	uint8_t acts[LX_SIGACTS_SIZE];
	uint8_t regs[784];       // struct lx_regs + q0-q31, as at the fork syscall
};
struct img_vma { uint64_t start, end, off, sigoff, data; int32_t prot, kind, pathlen, pad; };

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

// ---- children and wait4 ----
struct child { int pid, sfd, done, ws; struct child *next; };
static struct child *children;
static pthread_mutex_t cl = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t cc = PTHREAD_COND_INITIALIZER;

static void *watch(void *p) {  // one per child: its status pipe gets 4 bytes at exit, or EOF if it died
	struct child *c = p;
	int ws;
	if (read(c->sfd, &ws, 4) != 4) ws = 9;  // host process gone without a status: SIGKILL
	close(c->sfd);
	pthread_mutex_lock(&cl);
	c->ws = ws;
	c->done = 1;
	pthread_cond_broadcast(&cc);
	pthread_mutex_unlock(&cl);
	lx_signal_process(17);  // SIGCHLD
	return NULL;
}

static long wait4_(int pid, int32_t *wstatus, int options, void *rusage) {
	struct lx_thread *t = lx_self();
	pthread_mutex_lock(&cl);
	for (;;) {
		int any = 0;
		for (struct child **pp = &children; *pp; pp = &(*pp)->next) {
			struct child *c = *pp;
			if (pid > 0 && c->pid != pid) continue;  // shortcut: pid 0 / < -1 (process groups) = any child
			any = 1;
			if (!c->done) continue;
			*pp = c->next;
			pthread_mutex_unlock(&cl);
			if (wstatus) *wstatus = c->ws;
			if (rusage) memset(rusage, 0, 144);
			int r = c->pid;
			free(c);
			return r;
		}
		if (!any) { pthread_mutex_unlock(&cl); return -10; }  // ECHILD
		if (options & 1) { pthread_mutex_unlock(&cl); return 0; }  // WNOHANG
		struct timespec ts;
		clock_gettime(CLOCK_REALTIME, &ts);
		ts.tv_nsec += 20 * 1000000;
		if (ts.tv_nsec >= 1000000000) { ts.tv_sec++; ts.tv_nsec -= 1000000000; }
		pthread_cond_timedwait(&cc, &cl, &ts);
		if (lx_signal_deliverable(t)) { pthread_mutex_unlock(&cl); return -4; }  // EINTR
	}
}

// ---- fork (parent side) ----
long lx_fork(struct lx_regs *r) {
	const struct lxk_config *cfg = lxk_cfg;
	if (!cfg->spawn) return -38;
	struct lx_thread *t = lx_self();
	static _Atomic int seq;
	char path[1200];
	snprintf(path, sizeof path, "%s/fork.%d.%d", cfg->cache, getpid(), atomic_fetch_add(&seq, 1));
	int img = open(path, O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
	if (img < 0) return lx_err(errno);
	unlink(path);

	struct img_hdr *h = calloc(1, sizeof *h);
	struct img_vma *v = calloc((size_t)lx_nvma + 1, sizeof *v);
	if (!h || !v) { free(h); free(v); close(img); return -12; }
	h->magic = MAGIC;
	h->arena_lo = lx_arena_lo;
	h->arena_hi = lx_arena_hi;
	h->ppid = getpid();
	h->nvma = lx_nvma;
	mode_t um = umask(0);
	umask(um);
	h->umask_ = (int32_t)um;
	h->blocked = t->blocked;
	h->tp = t->tp;
	h->x18 = t->x18;
	h->ss_sp = t->ss_sp; h->ss_size = t->ss_size; h->ss_flags = t->ss_flags;
	snprintf(h->cwd, sizeof h->cwd, "%s", lx_fs_cwd());
	extern char lx_exe_path[];
	snprintf(h->exe, sizeof h->exe, "%s", lx_exe_path);
	lx_signal_save(h->acts);
	// Child resumes at the svc stub's `ldp x16, x30, [sp], #16`: the stub's push is still just below the guest sp.
	struct lx_regs *cr = (struct lx_regs *)h->regs;
	memcpy(h->regs, r, sizeof h->regs);
	cr->x[0] = 0;
	cr->sp = r->sp - 16;
	int hfd[LX_MAXFD];
	for (int i = 0; i < LX_MAXFD; i++) {
		hfd[i] = lx_fd_host(i);
		if (hfd[i] >= 0) {
			h->nfd = i + 1;
			h->fdfl[i] = (uint8_t)((lx_files[i].cloexec ? 1 : 0) | (lx_files[i].tty ? 2 : 0));
		}
	}

	// layout: header, vma table, paths, then 16K-aligned data
	uint64_t off = sizeof *h + sizeof *v * (uint64_t)lx_nvma;
	for (int i = 0; i < lx_nvma; i++) if (lx_vmas[i].path) off += strlen(lx_vmas[i].path) + 1;
	uint64_t data = (off + PG - 1) & ~(PG - 1);
	off = sizeof *h + sizeof *v * (uint64_t)lx_nvma;
	int e = 0;
	for (int i = 0; i < lx_nvma && !e; i++) {
		const struct lx_vma *m = &lx_vmas[i];
		v[i] = (struct img_vma){.start = m->start, .end = m->end, .off = (uint64_t)m->off, .sigoff = m->sigoff,
		                        .prot = m->prot, .kind = m->kind};
		if (m->path) {
			v[i].pathlen = (int32_t)strlen(m->path) + 1;
			e = write_all(img, m->path, (size_t)v[i].pathlen, (off_t)off);
			off += (uint64_t)v[i].pathlen;
		}
		// shortcut: MAP_SHARED memory is copied, not shared, into the child (needs a shared backing file)
		if ((m->kind == LX_VMA_ANON || m->kind == LX_VMA_SHARED) && (m->prot & PROT_READ)) {
			v[i].kind = LX_VMA_ANON;
			v[i].data = data;
			e = e || write_all(img, (const void *)m->start, m->end - m->start, (off_t)data);
			data += m->end - m->start;
		}
	}
	e = e || write_all(img, h, sizeof *h, 0) || write_all(img, v, sizeof *v * (size_t)lx_nvma, sizeof *h);
	int nfd = h->nfd;
	free(h);
	free(v);
	if (e) { close(img); return -28; }  // ENOSPC

	int sp[2];
	if (pipe(sp)) { int er = errno; close(img); return lx_err(er); }
	fcntl(sp[0], F_SETFD, FD_CLOEXEC);
	fcntl(sp[1], F_SETFD, FD_CLOEXEC);
	struct child *c = calloc(1, sizeof *c);
	int pid = c ? cfg->spawn(cfg, img, hfd, nfd, sp[1]) : -12;
	close(sp[1]);
	close(img);
	if (pid < 0) { close(sp[0]); free(c); return pid; }
	c->pid = pid;
	c->sfd = sp[0];
	pthread_mutex_lock(&cl);
	c->next = children;
	children = c;
	pthread_mutex_unlock(&cl);
	pthread_t th;
	pthread_attr_t at;
	pthread_attr_init(&at);
	pthread_attr_setdetachstate(&at, PTHREAD_CREATE_DETACHED);
	pthread_create(&th, &at, watch, c);
	pthread_attr_destroy(&at);
	return pid;
}

// ---- fork (child side) ----
int lx_fork_restore(int img, const int *fds, int nfds, struct lx_thread *t, void *regs) {
	struct img_hdr *h = malloc(sizeof *h);
	if (!h || read_all(img, h, sizeof *h, 0) || h->magic != MAGIC) { free(h); LOG("[lxk] fork image: bad header"); return -1; }
	if (lx_vm_init(h->arena_lo, h->arena_hi - h->arena_lo)) {
		LOG("[lxk] fork child: arena %#llx not available", (unsigned long long)h->arena_lo);
		free(h);
		return -1;
	}
	lx_vm_reset(0, 0);
	struct img_vma *v = calloc((size_t)h->nvma + 1, sizeof *v);
	if (!v || read_all(img, v, sizeof *v * (size_t)h->nvma, sizeof *h)) { free(v); free(h); return -1; }
	uint64_t off = sizeof *h + sizeof *v * (uint64_t)h->nvma;
	int e = 0;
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
			int w = open(path, O_RDONLY | O_CLOEXEC);
			if (w < 0 || (w = lx_wrapper_register(w, path, v[i].sigoff)) < 0) { LOG("[lxk] fork child: %s", path); e = -1; break; }
			a = lx_vm_map(v[i].start, len, v[i].prot, 0, w, (int64_t)v[i].off, 1, LX_VMA_EXEC, path);
			if (a > 0) ((struct lx_vma *)lx_vm_find((uint64_t)a))->sigoff = v[i].sigoff;
			close(w);
			if (a < 0) e = -1;
			break;
		}
		case LX_VMA_DEAD: lx_vm_add_dead(v[i].start, v[i].end); break;
		default:
			if (v[i].data) a = lx_vm_map(v[i].start, len, v[i].prot, 0, img, (int64_t)v[i].data, 1, LX_VMA_ANON, NULL);
			else a = lx_vm_map(v[i].start, len, v[i].prot, 0, -1, 0, 1, LX_VMA_ANON, NULL);
			if (a < 0) e = -1;
		}
	}
	free(v);
	if (e) { free(h); LOG("[lxk] fork child: mapping failed"); return -1; }

	static const int none[3] = {-1, -1, -1};
	lx_fd_init(none, 0);
	for (int i = 0; i < nfds && i < LX_MAXFD; i++)
		if (fds[i] >= 0) lx_fd_install(fds[i], 0, i, h->fdfl[i] & 1, (h->fdfl[i] >> 1) & 1);
	lx_fs_set_cwd(h->cwd);
	umask((mode_t)h->umask_);
	lx_signal_load(h->acts);
	extern char lx_exe_path[];
	snprintf(lx_exe_path, 1024, "%s", h->exe);
	lx_ppid = h->ppid;
	t->tp = h->tp;
	t->x18 = h->x18;
	t->blocked = h->blocked;
	t->ss_sp = h->ss_sp; t->ss_size = h->ss_size; t->ss_flags = h->ss_flags;
	memcpy(regs, h->regs, sizeof h->regs);
	free(h);
	return 0;
}

long sys_process(long nr, struct lx_regs *r, int *handled) {
	*handled = 1;
	switch (nr) {
	case 260: return wait4_((int)r->x[0], (int32_t *)r->x[1], (int)r->x[2], (void *)r->x[3]);
	case 173: return lx_ppid;  // getppid
	}
	*handled = 0;
	return 0;
}
